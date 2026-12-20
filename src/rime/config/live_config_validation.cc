//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <rime/config/live_config_validation.h>

#include <boost/regex.hpp>

#include <rime/config.h>
#include <rime/key_event.h>
#include <rime/language.h>

namespace rime {
namespace {

using Item = an<ConfigItem>;

// 基线来自已部署 YAML，候选来自链接器。映射里的空值在写出时会被省略。
bool Equal(const Item& a, const Item& b) {
  if (a == b)
    return true;
  if (!a || !b || a->type() != b->type())
    return false;
  if (auto value = As<ConfigValue>(a))
    return value->str() == As<ConfigValue>(b)->str();
  if (auto list = As<ConfigList>(a)) {
    auto other = As<ConfigList>(b);
    if (list->size() != other->size())
      return false;
    for (size_t i = 0; i < list->size(); ++i)
      if (!Equal(list->GetAt(i), other->GetAt(i)))
        return false;
  } else if (auto map = As<ConfigMap>(a)) {
    auto other = As<ConfigMap>(b);
    for (const auto& [key, item] : *map)
      if (!Equal(item, other->Get(key)))
        return false;
    for (const auto& [key, item] : *other)
      if (item && !map->HasKey(key))
        return false;
  }
  return true;
}

bool ValidKeyBinding(const Item& item) {
  auto row = As<ConfigMap>(item);
  if (!row)
    return false;
  static const set<string> conditions = {"always", "composing", "has_menu",
                                         "paging", "predicting"};
  auto when = row->GetValue("when");
  auto accept = row->GetValue("accept");
  if (!when || !conditions.count(when->str()) || !accept ||
      !KeyEvent().Parse(accept->str()))
    return false;
  // 和 KeyBindings::LoadBindings 保持同一优先级。
  if (auto key = row->GetValue("send"))
    return KeyEvent().Parse(key->str());
  if (auto sequence = row->GetValue("send_sequence"))
    return KeySequence().Parse(sequence->str());
  for (auto action : {"toggle", "set_option", "unset_option", "select"})
    if (auto value = row->GetValue(action))
      return !value->empty();
  return false;
}

bool ValidHotkey(const Item& item) {
  auto value = As<ConfigValue>(item);
  return value && KeyEvent().Parse(value->str());
}

bool ValidAsciiSwitch(const string& name, const Item& item) {
  static const set<string> actions = {
      "inline_ascii",   "commit_text",      "commit_code", "clear",
      "set_ascii_mode", "unset_ascii_mode", "noop"};
  auto action = As<ConfigValue>(item);
  KeyEvent key;
  return action && actions.count(action->str()) && key.Parse(name) &&
         key.modifier() == 0;
}

bool ScalarList(const Item& item, bool allow_empty_values = false) {
  auto list = As<ConfigList>(item);
  if (!list || list->empty())
    return false;
  for (size_t i = 0; i < list->size(); ++i) {
    auto value = list->GetValueAt(i);
    if (!value || (!allow_empty_values && value->empty()))
      return false;
  }
  return true;
}

bool ValidSwitch(const Item& item) {
  auto row = As<ConfigMap>(item);
  if (!row)
    return false;
  auto name = row->GetValue("name");
  auto options = row->Get("options");
  if (options ? !ScalarList(options) : (!name || name->empty()))
    return false;
  // 未提供 states 的开关可以隐藏。提供时必须能安全地逐项取字符串。
  for (auto key : {"states", "abbrev"})
    if (auto labels = row->Get(key); labels && !ScalarList(labels, true))
      return false;
  return true;
}

bool ValidPunct(const Item& item) {
  if (auto value = As<ConfigValue>(item))
    return !value->empty();
  if (auto definition = As<ConfigMap>(item)) {
    if (auto commit = definition->GetValue("commit"))
      return !commit->empty();
    auto pair = As<ConfigList>(definition->Get("pair"));
    return pair && pair->size() == 2 && ScalarList(pair);
  }
  return ScalarList(item);
}

bool ValidPattern(const Item& item) {
  auto value = As<ConfigValue>(item);
  if (!value)
    return false;
  try {
    return boost::regex(value->str()).status() == 0;
  } catch (const boost::regex_error&) {
    return false;
  }
}

// 即使所有字典字段都没变，替换组件的 @命名空间 也可能换用另一套静态资源。
// 用实际绑定集合比较，允许调整组件顺序和条件，保留引擎的默认命名空间语义。
struct Bindings {
  set<pair<string, string>> resources;
  set<string> recognizers = {"recognizer"};
  set<string> table_translators;
  bool has_script_translator = false;

  void Read(const an<ConfigList>& list) {
    if (!list)
      return;
    string spec;
    for (const auto& item : *list)
      if (ParseLiveComponentSpec(item, &spec))
        Add(spec);
  }

  void Add(const string& spec) {
    auto split = spec.find('@');
    string klass = spec.substr(0, split);
    string ns = split == string::npos ? "" : spec.substr(split + 1);
    if (klass == "recognizer" || klass == "matcher") {
      if (!ns.empty())
        recognizers.insert(ns);
      return;
    }
    if (klass == "table_translator" || klass == "script_translator" ||
        klass == "r10n_translator") {
      if (ns.empty())
        ns = "translator";
      if (klass == "table_translator")
        table_translators.insert(ns);
      else
        has_script_translator = true;
      klass = "dictionary";
    } else if (klass == "reverse_lookup_filter" ||
               klass == "reverse_lookup_translator") {
      if (ns.empty() ||
          ns == (klass == "reverse_lookup_filter" ? "filter" : "translator"))
        ns = "reverse_lookup";
    } else if (klass == "simplifier") {
      if (ns.empty() || ns == "filter")
        ns = "simplifier";
    } else {
      return;
    }
    resources.emplace(klass, ns);
  }

  // 与 ScriptTranslator 和 TableTranslator 构造 Poet 的条件及默认值一致。
  bool UsesGrammar(Config& config) const {
    if (has_script_translator)
      return true;
    for (const auto& ns : table_translators) {
      bool sentence = true;
      bool over_completion = false;
      bool contextual = false;
      config.GetBool(ns + "/enable_sentence", &sentence);
      config.GetBool(ns + "/sentence_over_completion", &over_completion);
      config.GetBool(ns + "/contextual_suggestions", &contextual);
      if (sentence || over_completion || contextual)
        return true;
    }
    return false;
  }
};

string RequiresDeployment(const string& key) {
  return key + " 变更需要显式部署";
}

string CheckComponents(Config& base,
                       Config& candidate,
                       Bindings& before,
                       Bindings& after,
                       bool allow_resources) {
  for (const string key : {"engine/processors", "engine/segmentors",
                           "engine/translators", "engine/filters"}) {
    auto old_list = base.GetList(key);
    auto list = candidate.GetList(key);
    if ((!list && !candidate.IsNull(key)) ||
        (key != "engine/filters" && old_list && !old_list->empty() &&
         (!list || list->empty())))
      return key + " 组件列表无效";
    before.Read(old_list);
    if (!list)
      continue;
    string spec;
    for (size_t i = 0; i < list->size(); ++i) {
      if (!ParseLiveComponentSpec(list->GetAt(i), &spec) || spec.empty() ||
          spec.front() == '@' || spec.back() == '@')
        return key + "/@" + std::to_string(i) + " 组件或启用条件无效";
      after.Add(spec);
    }
  }
  for (const auto& binding : after.resources)
    if (!allow_resources && !before.resources.count(binding))
      return RequiresDeployment(binding.first + "@" + binding.second);
  return {};
}

// 返回第一个有问题的配置路径，避免对未变更的运行时配置施加额外限制。
string Check(Config& base,
             Config& candidate,
             bool compile_indexes,
             bool initial = false) {
  auto changed = [&](const string& key) {
    return !Equal(base.GetItem(key), candidate.GetItem(key));
  };
  if (!initial && changed("schema/schema_id"))
    return "schema/schema_id 必须与文件名一致";
  for (auto key : {"schema/dependencies", "grammar/language"})
    if (!compile_indexes && changed(key))
      return RequiresDeployment(key);
  if (!candidate.IsNull("grammar/language") &&
      !candidate.GetValue("grammar/language"))
    return "grammar/language 应为模型名称";
  if (changed("schema/dependencies") &&
      !candidate.IsNull("schema/dependencies")) {
    auto list = candidate.GetList("schema/dependencies");
    if (!list || (!list->empty() && !ScalarList(list)))
      return "schema/dependencies 应为方案列表";
  }
  for (const string key : {"speller/alphabet", "speller/algebra"}) {
    if (!changed(key))
      continue;
    if (!compile_indexes)
      return RequiresDeployment(key);
    if (candidate.IsNull(key))
      continue;
    if (key == "speller/alphabet") {
      auto value = candidate.GetValue(key);
      if (!value || value->empty())
        return key + " 应为非空字符串";
    } else {
      auto list = candidate.GetList(key);
      if (!list || (!list->empty() && !ScalarList(list)))
        return key + " 应为拼写规则列表";
    }
  }
  for (auto key :
       {"schema", "engine", "grammar", "menu", "switcher", "key_binder",
        "punctuator", "speller", "ascii_composer", "recognizer"})
    if (!candidate.IsNull(key) && !candidate.IsMap(key) && changed(key))
      return string(key) + " 应为映射";

  Bindings before, after;
  if (auto error =
          CheckComponents(base, candidate, before, after, compile_indexes);
      !error.empty())
    return error;
  // 包含次翻译器、惰性反查、OpenCC 以及非默认的嵌套命名空间。
  set<string> namespaces;
  set<string> reverse_lookups = {"reverse_lookup"};
  for (const auto* bindings : {&before, &after})
    for (const auto& [klass, ns] : bindings->resources) {
      namespaces.insert(ns);
      if (klass == "reverse_lookup_translator")
        reverse_lookups.insert(ns);
    }
  for (const auto& ns : reverse_lookups) {
    const string field = ns + "/target";
    if (!compile_indexes && changed(field))
      return RequiresDeployment(field);
    if (!candidate.IsNull(field) && !candidate.GetValue(field))
      return field + " 应为目标命名空间";
    for (Config* config : {&base, &candidate}) {
      string target;
      if (config->GetString(field, &target) && !target.empty())
        namespaces.insert(target);
    }
  }
  for (Config* config : {&base, &candidate})
    if (auto root = config->GetMap("/"))
      for (const auto& [ns, item] : *root)
        if (ns != "__build_info" && Is<ConfigMap>(item))
          namespaces.insert(ns);
  for (const auto& ns : namespaces) {
    auto old_section = base.GetMap(ns);
    auto section = candidate.GetMap(ns);
    for (const string key : {"dictionary", "prism", "packs", "user_dict",
                             "db_class", "opencc_config"}) {
      auto value = section ? section->Get(key) : nullptr;
      if (Equal(old_section ? old_section->Get(key) : nullptr, value))
        continue;
      const string field = ns + "/" + key;
      if (!compile_indexes)
        return RequiresDeployment(field);
      if (!value)
        continue;
      if (key == "packs") {
        auto list = As<ConfigList>(value);
        if (!list || (!list->empty() && !ScalarList(value)))
          return field + " 应为词典包列表";
      } else {
        auto name = As<ConfigValue>(value);
        if (!name ||
            (name->empty() && key != "dictionary" && key != "opencc_config"))
          return field + " 资源名无效";
      }
    }
    string path = ns + "/disable_user_dict_for_patterns";
    if (!candidate.IsNull(path) && changed(path)) {
      auto patterns = candidate.GetList(path);
      if (!patterns)
        return path + " 应为列表";
      for (const auto& item : *patterns)
        if (!ValidPattern(item))
          return path + " 正则表达式无效";
    }
  }

  static const struct {
    const char* path;
    bool (*valid)(const Item&);
  } rules[] = {{"key_binder/bindings", ValidKeyBinding},
               {"switcher/hotkeys", ValidHotkey},
               {"switches", ValidSwitch}};
  for (const auto& rule : rules) {
    const string key(rule.path);
    if (candidate.IsNull(key) || !changed(key))
      continue;
    auto list = candidate.GetList(key);
    if (!list)
      return key + " 应为列表";
    for (size_t i = 0; i < list->size(); ++i) {
      if (!rule.valid(list->GetAt(i)))
        return key + "/@" + std::to_string(i) + " 无效";
    }
  }
  const string ascii_keys = "ascii_composer/switch_key";
  if (!candidate.IsNull(ascii_keys) && changed(ascii_keys)) {
    auto bindings = candidate.GetMap(ascii_keys);
    if (!bindings)
      return ascii_keys + " 应为映射";
    for (const auto& [key, action] : *bindings)
      if (action && !ValidAsciiSwitch(key, action))
        return ascii_keys + "/" + key + " 中西文切换键无效";
  }
  for (const string key : {"punctuator/half_shape", "punctuator/full_shape",
                           "punctuator/symbols"}) {
    if (candidate.IsNull(key) || !changed(key))
      continue;
    auto definitions = candidate.GetMap(key);
    if (!definitions)
      return key + " 应为映射";
    for (const auto& [symbol, item] : *definitions)
      if (item && !ValidPunct(item))
        return key + "/" + symbol + " 标点定义无效";
  }
  for (const auto& ns : after.recognizers) {
    auto key = ns + "/patterns";
    if (candidate.IsNull(key) ||
        (before.recognizers.count(ns) && !changed(key)))
      continue;
    auto patterns = candidate.GetMap(key);
    if (!patterns)
      return key + " 应为映射";
    for (const auto& [tag, item] : *patterns)
      if (item && !ValidPattern(item))
        return key + "/" + tag + " 正则表达式无效";
  }
  const string pattern = "speller/auto_select_pattern";
  if (!candidate.IsNull(pattern) && changed(pattern) &&
      !ValidPattern(candidate.GetItem(pattern)))
    return pattern + " 正则表达式无效";
  return {};
}

}  // namespace

LiveResourceBindings ReadLiveResources(Config& config) {
  Bindings bindings;
  bindings.Read(config.GetList("engine/translators"));
  bindings.Read(config.GetList("engine/filters"));
  LiveResourceBindings result;
  if (bindings.UsesGrammar(config))
    config.GetString("grammar/language", &result.grammar);
  for (const auto& [kind, ns] : bindings.resources) {
    if (kind == "simplifier") {
      string name;
      config.GetString(ns + "/opencc_config", &name);
      result.opencc.insert(name.empty() ? "t2s.json" : name);
    } else if (kind == "dictionary") {
      string backend = "userdb";
      config.GetString(ns + "/db_class", &backend);
      string name;
      const bool explicit_name = config.GetString(ns + "/user_dict", &name);
      if (!explicit_name && config.GetString(ns + "/dictionary", &name))
        name = Language::get_language_component(name);
      bool enabled = true;
      config.GetBool(ns + "/enable_user_dict", &enabled);
      // 禁用的词库也校验显式配置的名称，但不要求其文件存在。
      if (enabled && !name.empty())
        result.databases.emplace(backend, name);
      else if (explicit_name)
        result.databases.emplace("", name);
    }
  }
  return result;
}

vector<LiveDictionaryBinding> LiveDictionaryBindings(Config& config,
                                                     bool compiling) {
  Bindings bindings;
  bindings.Read(config.GetList("engine/translators"));
  bindings.Read(config.GetList("engine/filters"));
  // 与 CreateDictionaryCompileUnit 一致。仅供其他方案引用的依赖方案
  // 也能定义自己的拼写规则，不要求在本方案中构造翻译器。
  if (compiling)
    bindings.resources.emplace("dictionary", "translator");
  vector<LiveDictionaryBinding> result;
  auto reverse_only = [&](const string& ns, const string& dict) {
    result.push_back({ns, dict, {}, {}, false});
  };
  for (const auto& [kind, ns] : bindings.resources) {
    if (kind == "simplifier")
      continue;
    string dict;
    if (!config.GetString(ns + "/dictionary", &dict) || dict.empty())
      continue;
    if (kind == "reverse_lookup_filter") {
      reverse_only(ns, dict);
      continue;
    }
    string prism = dict;
    config.GetString(ns + "/prism", &prism);
    LiveDictionaryBinding binding{
        ns, dict, prism, {}, kind == "dictionary" && ns == "translator"};
    if (auto packs = config.GetList(ns + "/packs"))
      for (const auto& pack : *packs)
        if (auto name = As<ConfigValue>(pack))
          binding.packs.push_back(name->str());
    result.push_back(std::move(binding));
    if (kind == "reverse_lookup_translator") {
      // 正向查询用本组件的码表，反查用 target 所指命名空间中的词典。
      string target = "translator";
      config.GetString(ns + "/target", &target);
      string reverse;
      if (config.GetString(target + "/dictionary", &reverse) &&
          !reverse.empty())
        reverse_only(target, reverse);
    } else if (bindings.table_translators.count(ns)) {
      // UnityTableEncoder 仅在码表翻译器启用造词和用户词库时加载反查库。
      bool encoder = false;
      bool user_dict = true;
      config.GetBool(ns + "/enable_encoder", &encoder);
      config.GetBool(ns + "/enable_user_dict", &user_dict);
      if (encoder && user_dict)
        reverse_only(ns, dict);
    }
  }
  return result;
}

set<string> RequiredLiveIndexes(Config& config) {
  set<string> indexes;
  for (const auto& binding : LiveDictionaryBindings(config)) {
    if (binding.prism.empty()) {
      indexes.insert(binding.dictionary + ".reverse.bin");
    } else {
      indexes.insert(binding.dictionary + ".table.bin");
      indexes.insert(binding.prism + ".prism.bin");
    }
  }
  return indexes;
}

bool ValidateSourceConfig(const string& id, Config& candidate, string* error) {
  Config empty;
  auto reason = Check(empty, candidate, true, true);
  if (!reason.empty())
    *error = id + " " + reason;
  return reason.empty();
}

bool ValidateLiveConfig(const string& id,
                        Config& base,
                        Config& candidate,
                        string* error,
                        bool compile_indexes) {
  auto reason = Check(base, candidate, compile_indexes);
  if (error)
    *error = reason.empty() ? string() : id + " " + reason;
  return reason.empty();
}

}  // namespace rime
