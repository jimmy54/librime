//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-11-27 GONG Chen <chen.sst@gmail.com>
//
#include <algorithm>
#include <cmath>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <utility>

#include <utf8.h>
#include <boost/algorithm/string.hpp>
#include <boost/unordered/unordered_flat_set.hpp>

#include <rime/algo/strings.h>
#include <rime/dict/dict_settings.h>
#include <rime/dict/entry_collector.h>
#include <rime/dict/preset_vocabulary.h>
#include <rime/resource.h>

namespace rime {

namespace {

struct DictRow {
  std::string_view text;
  std::string_view code;
  std::string_view weight;
  std::string_view stem;
  int num_columns = 0;
};

// Splits a tab-separated row into the columns we are interested in without
// copying the whole line. The returned views are valid until the input line is
// modified or destroyed.
DictRow ParseDictRow(std::string_view line,
                     int text_column,
                     int code_column,
                     int weight_column,
                     int stem_column) {
  DictRow row;
  int column = 0;
  size_t start = 0;
  while (true) {
    size_t end = line.find('\t', start);
    std::string_view field = line.substr(start, end == std::string_view::npos
                                                    ? std::string_view::npos
                                                    : end - start);
    if (column == text_column)
      row.text = field;
    if (column == code_column)
      row.code = field;
    if (column == weight_column)
      row.weight = field;
    if (column == stem_column)
      row.stem = field;
    ++column;
    if (end == std::string_view::npos)
      break;
    start = end + 1;
  }
  row.num_columns = column;
  return row;
}

struct EntryKey {
  const RawDictEntry* entry;

  bool operator==(const EntryKey& other) const {
    return entry->text == other.entry->text && entry->code == other.entry->code;
  }

  friend size_t hash_value(const EntryKey& key) {
    return boost::hash_value(std::tie(key.entry->text, key.entry->code));
  }
};

using SeenSyllableSet = boost::unordered_flat_set<EntryKey>;

}  // namespace

static bool has_significant_weight(double weight, double total_weight) {
  constexpr double kMinSignificantWeightRatio = 0.05;  // 5%
  // Keep the original comparison semantics, including for NaN values.
  return !(weight < total_weight * kMinSignificantWeightRatio);
}

EntryCollector::EntryCollector() = default;

EntryCollector::EntryCollector(Syllabary&& fixed_syllabary)
    : syllabary(std::move(fixed_syllabary)), build_syllabary(false) {}

EntryCollector::~EntryCollector() = default;

void EntryCollector::CheckCancelled() const {
  if (cancelled_ && cancelled_())
    throw std::runtime_error("动态词典编译已取消");
}

void EntryCollector::ConfigureIsolated(DictSettings* settings,
                                       ResourceResolver* source,
                                       const function<bool()>& cancelled) {
  source_ = source;
  cancelled_ = cancelled;
  CheckCancelled();
  Configure(settings);
}

void EntryCollector::Configure(DictSettings* settings) {
  if (settings->use_preset_vocabulary()) {
    LoadPresetVocabulary(settings);
  }

  if (settings->use_rule_based_encoder()) {
    encoder = std::make_unique<TableEncoder>(this);
  } else {
    encoder = std::make_unique<ScriptEncoder>(this);
  }
  if (!encoder->LoadSettings(settings) && source_ &&
      settings->use_rule_based_encoder())
    throw std::runtime_error("词典造词规则无效 " + settings->dict_name());
}

void EntryCollector::Collect(const vector<path>& dict_files) {
  for (const path& dict_file : dict_files) {
    Collect(dict_file);
  }
  Finish();
}

void EntryCollector::LoadPresetVocabulary(DictSettings* settings) {
  auto vocabulary = settings->vocabulary();
  LOG(INFO) << "loading preset vocabulary: " << vocabulary;
  if (source_) {
    const auto file = source_->ResolvePath(vocabulary + ".txt");
    preset_vocabulary = std::make_unique<PresetVocabulary>(vocabulary, file);
    if (!preset_vocabulary->loaded())
      throw std::runtime_error("无法读取预设词汇 " + file.to_utf8_string());
  } else {
    preset_vocabulary = std::make_unique<PresetVocabulary>(vocabulary);
  }
  if (preset_vocabulary) {
    if (settings->max_phrase_length() > 0)
      preset_vocabulary->set_max_phrase_length(settings->max_phrase_length());
    if (settings->min_phrase_weight() > 0)
      preset_vocabulary->set_min_phrase_weight(settings->min_phrase_weight());
  }
}

void EntryCollector::Collect(const path& dict_file) {
  LOG(INFO) << "collecting entries from " << dict_file;
  current_dict_file = dict_file.to_utf8_string();
  line_number = 0;
  // read table
  std::ifstream fin(dict_file.c_str());
  DictSettings settings;
  if (!settings.LoadDictHeader(fin)) {
    if (source_)
      throw std::runtime_error("词典头部无效 " + current_dict_file);
    LOG(ERROR) << "missing dict settings.";
    return;
  }
  // column definitions
  int text_column = settings.GetColumnIndex("text");
  int code_column = settings.GetColumnIndex("code");
  int weight_column = settings.GetColumnIndex("weight");
  int stem_column = settings.GetColumnIndex("stem");
  if (text_column == -1) {
    if (source_)
      throw std::runtime_error("词典缺少 text 列 " + current_dict_file);
    LOG(ERROR) << "missing text column definition in file: " << dict_file
               << ".";
    return;
  }
  bool enable_comment = true;
  string line;
  while (getline(fin, line)) {
    boost::algorithm::trim_right(line);
    line_number++;
    if (line_number % 4096 == 0)
      CheckCancelled();
    // skip empty lines and comments
    if (line.empty())
      continue;
    if (enable_comment && line[0] == '#') {
      if (line == "# no comment") {
        // a "# no comment" line disables further comments
        enable_comment = false;
      }
      continue;
    }
    // read a dict entry
    if (source_ && (line.find('\0') != string::npos ||
                    !utf8::is_valid(line.begin(), line.end())))
      throw std::runtime_error("词典编码无效 " + current_dict_file);
    DictRow row = ParseDictRow(line, text_column, code_column, weight_column,
                               stem_column);
    if (row.num_columns <= text_column || row.text.empty()) {
      if (source_)
        throw std::runtime_error("缺少词条文本 " + current_dict_file);
      LOG(WARNING) << "Missing entry text at #" << num_entries
                   << ", line: " << line_number
                   << " of file: " << current_dict_file << ".";
      continue;
    }
    // collect entry
    if (preset_vocabulary)
      collection.emplace(row.text);
    if (!row.code.empty()) {
      CreateEntryImpl(row.text, row.code, row.weight);
    } else {
      encode_queue.emplace(row.text, row.weight);
    }
    if (!row.stem.empty() && !row.code.empty()) {
      DLOG(INFO) << "add stem '" << row.text << "': "
                 << "[" << row.code << "] = [" << row.stem << "]";
      stems[string(row.text)].insert(string(row.stem));
    }
  }
  if (source_ && (fin.bad() || !fin.eof()))
    throw std::runtime_error("读取词典失败 " + current_dict_file);
  fin.close();
  LOG(INFO) << "Pass 1: total " << num_entries << " entries collected.";
  LOG(INFO) << "num unique syllables: " << syllabary.size();
  LOG(INFO) << "num of entries to encode: " << encode_queue.size();
}

void EntryCollector::Finish() {
  DeduplicateEntries();
  while (!encode_queue.empty()) {
    if (encode_queue.size() % 4096 == 0)
      CheckCancelled();
    const auto& phrase(encode_queue.front().first);
    const auto& weight_str(encode_queue.front().second);
    if (!encoder->EncodePhrase(phrase, weight_str)) {
      if (source_)
        throw std::runtime_error("词条无法编码 " + phrase);
      LOG(ERROR) << "Encode failure: '" << phrase << "'.";
    }
    encode_queue.pop();
  }
  LOG(INFO) << "Pass 2: total " << num_entries << " entries collected.";
  if (preset_vocabulary) {
    preset_vocabulary->Reset();
    string phrase;
    string weight_str;
    size_t count = 0;
    while (preset_vocabulary->GetNextEntry(&phrase, &weight_str)) {
      if (++count % 4096 == 0)
        CheckCancelled();
      if (collection.find(phrase) != collection.end())
        continue;
      if (!encoder->EncodePhrase(phrase, weight_str)) {
        LOG(WARNING) << "Encode failure: '" << phrase << "'.";
      }
    }
    // Finish collection before releasing preset weights used by CreateEntry().
    preset_vocabulary.reset();
  }
  // Encoding may add entries. Normally duplicates are caught through the word
  // map, but re-run deduplication as a safety net for collectors that never
  // called TranslateWord().
  DeduplicateEntries();
  decltype(collection)().swap(collection);
  decltype(words)().swap(words);
  LOG(INFO) << "Pass 3: total " << num_entries << " entries collected.";
}

void EntryCollector::CreateEntry(std::string_view word,
                                 std::string_view code_str,
                                 std::string_view weight_str) {
  CreateEntryImpl(word, code_str, weight_str);
}

void EntryCollector::CreateEntryImpl(std::string_view word,
                                     std::string_view code_str,
                                     std::string_view weight_str) {
  RawDictEntry e;
  e.text.assign(word);
  e.code.assign(code_str);
  e.weight = 0.0;
  bool scaled = !weight_str.empty() && weight_str.back() == '%';
  if ((weight_str.empty() || scaled) && preset_vocabulary) {
    preset_vocabulary->GetWeightForEntry(e.text, &e.weight);
  }
  if (scaled) {
    double percentage = 100.0;
    try {
      size_t used = 0;
      percentage = std::stod(
          string(weight_str.substr(0, weight_str.length() - 1)), &used);
      if (source_ &&
          (used + 1 != weight_str.size() || !std::isfinite(percentage)))
        throw std::invalid_argument("percentage");
    } catch (...) {
      if (source_)
        throw std::runtime_error("词条权重无效 " + current_dict_file);
      LOG(WARNING) << "invalid entry definition at #" << num_entries
                   << ", line: " << line_number
                   << " of file: " << current_dict_file << ".";
      percentage = 100.0;
    }
    e.weight *= percentage / 100.0;
  } else if (!weight_str.empty()) {  // absolute weight
    try {
      size_t used = 0;
      e.weight = std::stod(string(weight_str), &used);
      if (source_ && (used != weight_str.size() || !std::isfinite(e.weight)))
        throw std::invalid_argument("weight");
    } catch (...) {
      if (source_)
        throw std::runtime_error("词条权重无效 " + current_dict_file);
      LOG(WARNING) << "invalid entry definition at #" << num_entries
                   << ", line: " << line_number
                   << " of file: " << current_dict_file << ".";
      e.weight = 0.0;
    }
  }
  // learn new syllables, or check if syllables are in the fixed syllabary.
  size_t num_syllables = 0;
  std::string_view s;
  string syllable;
  for (SyllableIterator it(code_str); it.Next(&s);) {
    ++num_syllables;
    // Reuse one buffer so the short syllables stay in its SSO storage.
    syllable.assign(s);
    if (syllabary.find(syllable) == syllabary.end()) {
      if (build_syllabary) {
        syllabary.insert(syllable);
      } else {
        if (source_)
          throw std::runtime_error("扩展词典引用了不存在的音节 " + syllable);
        LOG(ERROR) << "dropping entry '" << e.text
                   << "' with invalid syllable: " << s;
        return;
      }
    }
  }
  if (source_ && num_syllables == 0)
    throw std::runtime_error("词条编码为空 " + current_dict_file);
  // Keep an already-built word map up to date; entries added while encoding
  // preset phrases must remain visible to subsequent TranslateWord() calls.
  if (words_built_ && num_syllables == 1 &&
      !AddWordEncoding(&words[e.text], e.code, e.weight)) {
    LOG(WARNING) << "duplicate word definition '" << e.text << "': [" << e.code
                 << "].";
    return;
  }
  total_text_bytes += e.text.size();
  entries.emplace_back(std::move(e));
  ++num_entries;
  deduplicated_ = false;
}

void EntryCollector::DeduplicateEntries() {
  if (deduplicated_)
    return;
  deduplicated_ = true;

  SeenSyllableSet seen;
  std::vector<char> is_duplicate(entries.size(), 0);
  size_t num_duplicates = 0;

  for (size_t i = 0; i < entries.size(); ++i) {
    const auto& entry = entries[i];
    if (!IsSingleSyllableCode(entry.code)) {
      continue;
    }
    if (!seen.insert(EntryKey{&entry}).second) {
      is_duplicate[i] = 1;
      ++num_duplicates;
      LOG(WARNING) << "duplicate word definition '" << entry.text << "': ["
                   << entry.code << "].";
    }
  }

  if (num_duplicates > 0) {
    auto write = entries.begin();
    auto read = entries.begin();
    for (size_t i = 0; i < entries.size(); ++i, ++read) {
      if (!is_duplicate[i]) {
        if (write != read) {
          *write = std::move(*read);
        }
        ++write;
      }
    }
    entries.erase(write, entries.end());
  }

  num_entries = entries.size();
}

void EntryCollector::EnsureWords() {
  if (words_built_)
    return;
  DeduplicateEntries();
  BuildWords();
  words_built_ = true;
}

bool EntryCollector::AddWordEncoding(WordEntries* word,
                                     const string& code,
                                     double weight) {
  if (!word->has_encoding) {
    word->has_encoding = true;
    word->code = code;
    word->weight = weight;
    return true;
  }
  const bool duplicate =
      code == word->code ||
      std::any_of(word->alternative_encodings.begin(),
                  word->alternative_encodings.end(),
                  [&](const auto& p) { return p.first == code; });
  if (duplicate)
    return false;
  word->alternative_encodings.emplace_back(code, weight);
  return true;
}

void EntryCollector::BuildWords() {
  words.reserve(entries.size());
  for (const auto& e : entries) {
    if (!IsSingleSyllableCode(e.code))
      continue;
    AddWordEncoding(&words[e.text], e.code, e.weight);
  }
}

bool EntryCollector::TranslateWord(std::string_view word,
                                   vector<string>* result) {
  const auto& s = stems.find(word);
  if (s != stems.end()) {
    for (const string& stem : s->second) {
      result->push_back(stem);
    }
    return true;
  }
  EnsureWords();
  const auto& w = words.find(word);
  if (w != words.end()) {
    const auto& word_entries = w->second;
    if (word_entries.alternative_encodings.empty()) {
      if (has_significant_weight(word_entries.weight, word_entries.weight))
        result->push_back(word_entries.code);
      return true;
    }
    struct Encoding {
      std::string_view code;
      double weight;
    };
    vector<Encoding> encodings;
    encodings.reserve(1 + word_entries.alternative_encodings.size());
    encodings.push_back({word_entries.code, word_entries.weight});
    double total_weight = word_entries.weight;
    for (const auto& extra : word_entries.alternative_encodings) {
      encodings.push_back({extra.first, extra.second});
      total_weight += extra.second;
    }
    std::sort(encodings.begin(), encodings.end(),
              [](const auto& a, const auto& b) { return a.code < b.code; });
    for (const auto& v : encodings) {
      if (!has_significant_weight(v.weight, total_weight))
        continue;
      result->push_back(string(v.code));
    }
    return true;
  }
  return false;
}

void EntryCollector::Dump(const path& file_path) const {
  std::ofstream out(file_path.c_str());
  out << "# syllabary:" << std::endl;
  for (const string& syllable : syllabary) {
    out << "# - " << syllable << std::endl;
  }
  out << std::endl;
  for (const auto& e : entries) {
    RawCode raw_code;
    raw_code.FromStringView(e.code);
    out << e.text << '\t' << raw_code.ToString() << '\t' << e.weight
        << std::endl;
  }
  out.close();
}

}  // namespace rime
