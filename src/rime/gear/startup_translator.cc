//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#include <rime/algo/calculus.h>
#include <rime/context.h>
#include <rime/dict/dict_settings.h>
#include <rime/engine.h>
#include <rime/gear/charset_filter.h>
#include <rime/gear/translator_commons.h>
#include <rime/live_config.h>
#include <rime/live_resource_path.h>
#include <rime/resource.h>
#include <rime/schema.h>
#include <rime/segmentation.h>
#include <rime/service.h>
#include <rime/translator.h>
#include <utf8.h>

namespace rime {
namespace {

using View = std::string_view;

// 只在读取首轮候选时查小词典。源文件可被编辑器截断，不能直接映射。
bool ReadSource(const string& name, size_t limit, string* data) {
  if (!ValidLiveResourceName(name))
    return false;
  the<ResourceResolver> resolver(
      Service::instance().CreateResourceResolver({"source", "", ""}));
  const auto file = resolver->ResolvePath(name);
  if (!std::filesystem::is_regular_file(file))
    return false;
  const auto size = std::filesystem::file_size(file);
  if (!size || size > limit)
    return false;
  std::ifstream in(file.c_str(), std::ios::binary);
  data->resize(size);
  return in.read(data->data(), size) &&
         in.peek() == std::char_traits<char>::eof();
}

View Take(View& row, char separator) {
  const auto pos = row.find(separator);
  auto value = row.substr(0, pos);
  row.remove_prefix(pos == View::npos ? row.size() : pos + 1);
  if (!value.empty() && value.back() == '\r')
    value.remove_suffix(1);
  return value;
}

View Column(View row, int index) {
  if (index < 0)
    return {};
  for (int i = 0; i < index && !row.empty(); ++i)
    Take(row, '\t');
  return Take(row, '\t');
}

double Weight(View value) {
  size_t used = 0;
  double weight = std::stod(string(value), &used);
  if (used != value.size() || !std::isfinite(weight))
    throw std::invalid_argument("词条权重无效");
  return weight;
}

struct Match {
  View text;
  double weight = 0;
  double scale = 1;
};

// 与 EntryCollector 一样，缺省和百分比权重来自预设词频。
// 只查本次命中的词，不加载整份预设词汇库或运行造词规则。
bool ApplyPreset(const string& vocabulary, vector<Match>* matches) {
  std::unordered_map<View, Match*> wanted;
  size_t longest = 0;
  for (auto& entry : *matches) {
    if (entry.scale) {
      wanted.emplace(entry.text, &entry);
      longest = std::max(longest, entry.text.size());
    }
  }
  if (wanted.empty())
    return true;
  string data;
  if (!ReadSource(vocabulary + ".txt", 4 * 1024 * 1024, &data))
    return false;
  View rows(data);
  while (!rows.empty() && !wanted.empty()) {
    auto row = Take(rows, '\n');
    auto text = Take(row, '\t');
    if (text.size() > longest)
      continue;
    auto it = wanted.find(text);
    if (it != wanted.end()) {
      auto& entry = *it->second;
      entry.weight = Weight(Take(row, '\t')) * entry.scale;
      wanted.erase(it);
    }
  }
  return true;
}

// 只沿原拼写的替换、删除规则前进，不展开简拼、模糊音等派生路径。
// 没有替换时只需要检查一次输入。小词典做替换时，每种编码只算一次。
class ExactSpelling {
 public:
  bool Load(const an<ConfigList>& rules, const string& input) {
    if (!rules)
      return true;
    Calculus calculus;
    for (const auto& item : *rules) {
      auto value = As<ConfigValue>(item);
      the<Calculation> rule(value ? calculus.Parse(value->str()) : nullptr);
      if (!rule)
        return false;
      if (!rule->deletion())
        continue;
      rewrite_ |= rule->addition();
      rules_.push_back(std::move(rule));
      if (rules_.size() > 16)
        return false;
    }
    return rewrite_ || Matches(input, input);
  }

  bool Accept(View code, const string& input) {
    if (!rewrite_)
      return code == input;
    if (code.empty() || code.size() > 64 || code.find(' ') != View::npos)
      return false;
    auto [it, inserted] = accepted_.emplace(code, false);
    if (inserted) {
      if (accepted_.size() > 512)
        throw std::length_error("首轮拼写转换超出限制");
      it->second = Matches(code, input);
    }
    return it->second;
  }

 private:
  bool Matches(View code, const string& input) {
    Spelling spelling{string(code)};
    for (const auto& rule : rules_) {
      const auto& s = spelling.str;
      if (s.empty() || s.size() > 64 || !utf8::is_valid(s.begin(), s.end()))
        return false;
      if (rule->Apply(&spelling) && !rule->addition())
        return false;
    }
    return spelling.str == input;
  }

  bool rewrite_ = false;
  vector<the<Calculation>> rules_;
  std::unordered_map<View, bool> accepted_;
};

// 只显示主翻译器精确匹配。依赖模型、转换器或其他
// 词库时交回正式引擎，避免展示尚未校验的转换结果。
struct PreviewOptions {
  ExactSpelling spelling;
  bool table = false;
  bool single_char_first = false;
  bool filter_charset = false;
};

bool CanPreview(Engine* engine,
                Config* config,
                const string& input,
                const Segment& segment,
                PreviewOptions* options) {
  if (config->GetValue("grammar/language") ||
      config->GetValue("translator/user_dict") ||
      config->GetValue("translator/db_class") ||
      config->GetListSize("translator/packs"))
    return false;
  auto translators = config->GetList("engine/translators");
  bool primary = false;
  if (translators) {
    for (const auto& item : *translators) {
      auto name = As<ConfigValue>(item);
      if (!name || name->str() == "startup_translator")
        return false;
      Ticket ticket(engine, "translator", name->str());
      if (ticket.klass == "punct_translator" ||
          ticket.klass == "reverse_lookup_translator")
        continue;
      if (ticket.klass != "table_translator" &&
          ticket.klass != "script_translator" &&
          ticket.klass != "r10n_translator")
        return false;
      if (ticket.name_space == "translator") {
        if (primary)
          return false;
        options->table = ticket.klass == "table_translator";
        primary = true;
      } else if (segment.HasAnyTagIn(TranslatorOptions(ticket).tags())) {
        return false;
      }
    }
  }
  if (!primary)
    return false;
  if (options->table)
    config->GetBool("translator/enable_charset_filter",
                    &options->filter_charset);
  if (auto filters = config->GetList("engine/filters")) {
    for (const auto& item : *filters) {
      auto name = As<ConfigValue>(item);
      if (!name)
        return false;
      Ticket ticket(engine, "filter", name->str());
      if (ticket.klass == "uniquifier")
        continue;
      if (ticket.klass == "single_char_filter") {
        options->single_char_first = options->table;
        continue;
      }
      if (ticket.klass == "reverse_lookup_filter") {
        auto tags = config->GetList(ticket.name_space + "/tags");
        if (!tags || tags->empty())
          return false;
        for (const auto& tag : *tags) {
          auto value = As<ConfigValue>(tag);
          if (!value || segment.HasTag(value->str()))
            return false;
        }
        continue;
      }
      if (ticket.klass != "simplifier")
        return false;
      if (ticket.name_space == "filter")
        ticket.name_space = "simplifier";
      string option = "simplification";
      config->GetString(ticket.name_space + "/option_name", &option);
      if (engine->context()->get_option(option))
        return false;
    }
  }
  if (engine->context()->get_option("extended_charset"))
    options->filter_charset = false;
  return options->spelling.Load(config->GetList("speller/algebra"), input);
}

class StartupTranslator : public Translator {
 public:
  using Translator::Translator;

  an<Translation> Query(const string& input, const Segment& segment) override
      try {
    if (!LiveConfigScope::IsStartup() || !engine_ || !engine_->schema() ||
        input.empty() || input.size() > 64 ||
        !utf8::is_valid(input.begin(), input.end()))
      return nullptr;
    auto* config = engine_->schema()->config();
    string name;
    PreviewOptions preview;
    if (!config || !config->GetString("translator/dictionary", &name) ||
        !CanPreview(engine_, config, input, segment, &preview))
      return nullptr;
    TranslatorOptions options(Ticket(engine_, "translator"));
    if (!segment.HasAnyTagIn(options.tags()))
      return nullptr;

    string data;
    if (!ReadSource(name + ".dict.yaml", 1024 * 1024, &data))
      return nullptr;
    std::istringstream header(data.substr(0, 16384));
    DictSettings settings;
    if (!settings.LoadDictHeader(header) || header.tellg() < 0 ||
        settings.dict_name() != name || !settings.IsNull("import_tables") ||
        (!settings.IsNull("columns") && !settings.GetList("columns")))
      return nullptr;
    int text = settings.GetColumnIndex("text");
    int code = settings.GetColumnIndex("code");
    int weight = settings.GetColumnIndex("weight");
    if (text < 0 || code < 0)
      return nullptr;
    vector<Match> matches;
    set<View> seen;
    View rows(data);
    rows.remove_prefix(header.tellg());
    bool comments = true;
    while (!rows.empty()) {
      auto row = Take(rows, '\n');
      if (row.empty())
        continue;
      if (comments && row.front() == '#') {
        comments = row != "# no comment";
        continue;
      }
      if (!preview.spelling.Accept(Column(row, code), input))
        continue;
      auto word = Column(row, text);
      if (word.empty() || word.size() > 256 || word.find('\0') != View::npos ||
          !utf8::is_valid(word.begin(), word.end()))
        return nullptr;
      if (!seen.insert(word).second ||
          options.blacklist().count(string(word)) ||
          (preview.filter_charset && !CharsetFilter::FilterText(string(word))))
        continue;
      if (matches.size() >= 512)
        return nullptr;
      Match entry{word};
      auto value = Column(row, weight);
      if (!value.empty()) {
        if (value.back() == '%') {
          entry.scale = Weight(value.substr(0, value.size() - 1)) / 100;
        } else {
          entry.weight = Weight(value);
          entry.scale = 0;
        }
      }
      matches.push_back(entry);
    }
    if (matches.empty())
      return nullptr;
    if (settings.sort_order() != "original") {
      if (settings.use_preset_vocabulary() &&
          !ApplyPreset(settings.vocabulary(), &matches))
        return nullptr;
      std::stable_sort(
          matches.begin(), matches.end(),
          [](const Match& a, const Match& b) { return a.weight > b.weight; });
    }
    if (preview.single_char_first)
      std::stable_partition(
          matches.begin(), matches.end(), [](const Match& entry) {
            return utf8::distance(entry.text.begin(), entry.text.end()) == 1;
          });
    string preedit = input;
    options.preedit_formatter().Apply(&preedit);
    auto result = New<FifoTranslation>();
    for (const auto& match : matches)
      result->Append(New<SimpleCandidate>("startup", segment.start, segment.end,
                                          string(match.text), "", preedit));
    return result;
  } catch (const std::exception&) {
    // 源文件不可读或尚未写完。错误由后台构建统一报告。
    return nullptr;
  }
};

}  // namespace

Translator::Component* CreateStartupTranslator() {
  return new Component<StartupTranslator>;
}

}  // namespace rime
