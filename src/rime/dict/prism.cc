//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-05-16 Zou Xu <zouivex@gmail.com>
// 2012-01-26 GONG Chen <chen.sst@gmail.com>  spelling algebra support
//
#include <algorithm>
#include <array>
#include <cfloat>
#include <cstring>
#include <queue>

#include <rime/algo/algebra.h>
#include <rime/dict/prism.h>

namespace rime {

namespace {

struct node_t {
  node_t(size_t node_pos, size_t key_length)
      : node_pos(node_pos), key_length(key_length) {}

  size_t node_pos;
  size_t key_length;
};

// 在 SpellingDescriptor::type 的高位記錄 is_correction, 避開符號位
const int32_t kTypeIsCorrectionMask = 1 << 30;
const int32_t kSpellingTypeMask = ~kTypeIsCorrectionMask;

}  // namespace

const char kPrismFormat[] = "Rime::Prism/5.0";
const double kPrismFormatVersion = 5.0;

const char kPrismFormatPrefix[] = "Rime::Prism/";

const char kDefaultAlphabet[] = "abcdefghijklmnopqrstuvwxyz";

SpellingAccessor::SpellingAccessor(prism::SpellingMap* spelling_map,
                                   SyllableId spelling_id)
    : spelling_id_(spelling_id), iter_(nullptr), end_(nullptr) {
  if (spelling_map && spelling_id >= 0 &&
      spelling_id < static_cast<SyllableId>(spelling_map->size)) {
    iter_ = spelling_map->at[spelling_id].begin();
    end_ = spelling_map->at[spelling_id].end();
  }
}

bool SpellingAccessor::Next() {
  if (exhausted())
    return false;
  if (!iter_) {
    spelling_id_ = -1;
  } else {
    ++iter_;
    if (iter_ >= end_)
      spelling_id_ = -1;
  }
  return exhausted();
}

bool SpellingAccessor::exhausted() const {
  return spelling_id_ == -1;
}

SyllableId SpellingAccessor::syllable_id() const {
  if (iter_ && iter_ < end_)
    return iter_->syllable_id;
  else
    return spelling_id_;
}

SpellingProperties SpellingAccessor::properties() const {
  SpellingProperties props;
  if (iter_ && iter_ < end_) {
    int32_t packed_type = iter_->type;
    props.type = static_cast<SpellingType>(packed_type & kSpellingTypeMask);
    props.is_correction = (packed_type & kTypeIsCorrectionMask) != 0;
    props.credibility = iter_->credibility;
    if (!iter_->tips.empty())
      props.tips = iter_->tips.c_str();
  }
  return props;
}

Prism::Prism(const path& file_path)
    : MappedFile(file_path), trie_(new Darts::DoubleArray) {}

bool Prism::Load() {
  LOG(INFO) << "loading prism file: " << file_path();

  trie_->clear();
  metadata_ = nullptr;
  spelling_map_ = nullptr;
  Close();
  if (!OpenReadOnly())
    return false;
  auto* meta = Find<prism::Metadata>(0);
  format_ =
      meta ? ReadFormat(meta->format, sizeof(meta->format), kPrismFormatPrefix)
           : 0;
  if (!meta || format_ < kPrismFormatVersion - DBL_EPSILON ||
      !meta->num_syllables || !meta->num_spellings ||
      meta->num_spellings > meta->double_array_size ||
      meta->double_array_size % 256 ||
      meta->double_array_size > file_size() / trie_->unit_size() ||
      !Contains(meta->double_array,
                meta->double_array_size * trie_->unit_size()) ||
      reinterpret_cast<uintptr_t>(meta->double_array.get()) %
          alignof(Darts::Details::DoubleArrayUnit) ||
      !std::memchr(meta->alphabet, 0, sizeof(meta->alphabet)) ||
      (meta->spelling_map
           ? !CheckedArray<prism::SpellingMapItem>(meta->spelling_map) ||
                 meta->spelling_map->size != meta->num_spellings
           : meta->num_syllables != meta->num_spellings)) {
    LOG(ERROR) << "拼写索引格式或数组范围无效 " << file_path();
    Close();
    return false;
  }
  metadata_ = meta;
  trie_->set_array(meta->double_array.get(), meta->double_array_size);
  spelling_map_ = meta->spelling_map.get();
  return true;
}

bool Prism::Validate() const {
  if (!IsOpen() || !metadata_ || !trie_->array())
    return false;
  // Darts 以 256 个单元为一块，查询时将基址与单个输入字节异或。
  // set_array 自身不检查地址。基址在块内才能保证所有字节的跳转有效。
  const auto* units =
      static_cast<const Darts::Details::DoubleArrayUnit*>(trie_->array());
  if (units[0].label() != 0)
    return false;
  std::array<bool, 256> alphabet{};
  for (const unsigned char c : metadata_->alphabet) {
    if (!c)
      break;
    if (alphabet[c])
      return false;
    alphabet[c] = true;
  }
  // 子节点的下标与标签异或即得父节点的基址。反向建立临时子链，
  // 每个单元只处理一次，不必为每个节点遍历整个字母表。
  struct Links {
    uint8_t first = 0;
    uint8_t next = 0;
    bool visited = false;
  };
  vector<Links> links(trie_->size());
  size_t leaves = 0;
  for (size_t i = 0; i < trie_->size(); ++i) {
    const auto& unit = units[i];
    if (unit.label() > 255) {
      if (static_cast<uint32_t>(unit.value()) >= metadata_->num_spellings)
        return false;
      ++leaves;
      continue;
    }
    const auto base = i ^ unit.offset();
    if (base >= trie_->size() ||
        (unit.has_leaf() && units[base].label() <= 255))
      return false;
    if (const auto label = unit.label()) {
      auto& first = links[i ^ label].first;
      links[i].next = first;
      first = static_cast<uint8_t>(label);
    }
  }
  if (leaves != metadata_->num_spellings)
    return false;
  // Prism 按键集构造，每个拼写有独立编号。重复访问同一基址会形成环
  // 或让不同前缀共用一组编号。填充单元没有可达的父节点，不参与遍历。
  vector<bool> seen(leaves);
  vector<node_t> pending;
  pending.emplace_back(0, 0);
  size_t max_length = 0;
  while (!pending.empty()) {
    const auto node = pending.back();
    pending.pop_back();
    const auto& unit = units[node.node_pos];
    const auto base = node.node_pos ^ unit.offset();
    if (links[base].visited)
      return false;
    links[base].visited = true;
    if (unit.has_leaf()) {
      const auto value = units[base].value();
      if (!node.key_length || seen[value])
        return false;
      seen[value] = true;
      --leaves;
      max_length = (std::max)(max_length, node.key_length);
    } else if (!links[base].first) {
      return false;
    }
    for (auto c = links[base].first; c; c = links[base ^ c].next) {
      if (!alphabet[c])
        return false;
      pending.emplace_back(base ^ c, node.key_length + 1);
    }
  }
  if (leaves || max_length != metadata_->max_key_length)
    return false;
  if (spelling_map_) {
    for (const auto& list : *spelling_map_) {
      if (!list.size || !Contains(list.at, list.size))
        return false;
      for (const auto& item : list)
        if (item.syllable_id < 0 ||
            static_cast<uint32_t>(item.syllable_id) >= num_syllables() ||
            !ContainsString(item.tips))
          return false;
    }
  }
  return true;
}

uint32_t Prism::num_syllables() const {
  return IsOpen() && metadata_ ? metadata_->num_syllables : 0;
}

bool Prism::Save() {
  LOG(INFO) << "saving prism file: " << file_path();
  if (!trie_->total_size()) {
    LOG(ERROR) << "the trie has not been constructed!";
    return false;
  }
  return ShrinkToFit();
}
bool Prism::Build(const Syllabary& syllabary,
                  const Script* script,
                  uint32_t dict_file_checksum,
                  uint32_t schema_file_checksum) {
  // building double-array trie
  size_t num_syllables = syllabary.size();
  size_t num_spellings = script ? script->size() : syllabary.size();
  vector<const char*> keys(num_spellings);
  size_t key_id = 0;
  size_t map_size = 0;
  size_t tips_size = 0;
  size_t max_key_length = 0;
  if (script) {
    for (auto it = script->begin(); it != script->end(); ++it, ++key_id) {
      keys[key_id] = it->first.c_str();
      max_key_length = (std::max)(max_key_length, it->first.length());
      map_size += it->second.size();
      for (const auto& spelling : it->second)
        if (!spelling.properties.tips.empty())
          tips_size += spelling.properties.tips.size() + 1;
    }
  } else {
    for (auto it = syllabary.begin(); it != syllabary.end(); ++it, ++key_id) {
      keys[key_id] = it->c_str();
      max_key_length = (std::max)(max_key_length, it->length());
    }
  }
  if (0 != trie_->build(num_spellings, keys.data())) {
    LOG(ERROR) << "Error building double-array trie.";
    return false;
  }
  // creating prism file
  size_t array_size = trie_->size();
  size_t image_size = trie_->total_size();
  // 每项描述符列表最多补齐三个字节。提示字符串可以很长，必须预留其实际
  // 大小，否则追加字符串时可能扩容并使正在写入的描述符地址失效。
  size_t estimated_map_size =
      num_spellings * (sizeof(prism::SpellingMapItem) + 3) +
      map_size * sizeof(prism::SpellingDescriptor) + tips_size;
  const size_t kReservedSize = 1024;
  if (!Create(image_size + estimated_map_size + kReservedSize)) {
    LOG(ERROR) << "Error creating prism file '" << file_path() << "'.";
    return false;
  }
  // creating metadata
  auto* metadata = Allocate<prism::Metadata>();
  if (!metadata) {
    LOG(ERROR) << "Error creating metadata in file '" << file_path() << "'.";
    return false;
  }
  metadata->dict_file_checksum = dict_file_checksum;
  metadata->schema_file_checksum = schema_file_checksum;
  metadata->num_syllables = num_syllables;
  metadata->num_spellings = num_spellings;
  metadata->max_key_length = max_key_length;
  metadata_ = metadata;
  spelling_map_ = nullptr;
  // alphabet
  {
    set<char> alphabet;
    for (size_t i = 0; i < num_spellings; ++i)
      for (const char* p = keys[i]; *p; ++p)
        alphabet.insert(*p);
    char* p = metadata->alphabet;
    set<char>::const_iterator c = alphabet.begin();
    for (; c != alphabet.end(); ++p, ++c)
      *p = *c;
    *p = '\0';
  }
  // saving double-array image
  char* array = Allocate<char>(image_size);
  if (!array) {
    LOG(ERROR) << "Error creating double-array image.";
    return false;
  }
  std::memcpy(array, trie_->array(), image_size);
  metadata->double_array = array;
  metadata->double_array_size = array_size;
  // building spelling map
  if (script) {
    map<string, SyllableId> syllable_to_id;
    SyllableId syll_id = 0;
    for (const auto& it : syllabary) {
      syllable_to_id[it] = syll_id++;
    }
    auto* spelling_map = CreateArray<prism::SpellingMapItem>(num_spellings);
    if (!spelling_map) {
      LOG(ERROR) << "Error creating spelling map.";
      return false;
    }
    auto i = script->begin();
    auto* item = spelling_map->begin();
    for (; i != script->end(); ++i, ++item) {
      size_t list_size = i->second.size();
      item->size = list_size;
      item->at = Allocate<prism::SpellingDescriptor>(list_size);
      if (!item->at) {
        LOG(ERROR) << "Error creating spelling descriptors.";
        return false;
      }
      auto j = i->second.begin();
      auto* desc = item->begin();
      for (; j != i->second.end(); ++j, ++desc) {
        desc->syllable_id = syllable_to_id[j->str];
        // 打包寫入 type + is_correction
        int32_t packed_type = static_cast<int32_t>(j->properties.type);
        if (j->properties.is_correction) {
          packed_type |= kTypeIsCorrectionMask;
        }
        desc->type = packed_type;
        desc->credibility = j->properties.credibility;
        if (!j->properties.tips.empty() &&
            !CopyString(j->properties.tips, &desc->tips)) {
          LOG(ERROR) << "Error creating spelling properties.";
          return false;
        }
      }
    }
    metadata->spelling_map = spelling_map;
    spelling_map_ = spelling_map;
  }
  // at last, complete the metadata
  std::strncpy(metadata->format, kPrismFormat,
               prism::Metadata::kFormatMaxLength);
  return true;
}

bool Prism::HasKey(std::string_view key) {
  if (key.empty())  // Darts reads a zero length as NUL-terminated; see GetValue
    return false;
  int value = trie_->exactMatchSearch<int>(key.data(), key.length());
  return value != -1;
}

bool Prism::GetValue(std::string_view key, int* value) const {
  // Darts reads a zero length as "NUL-terminated", which would run off a
  // default-constructed view and would resolve "zhong" for a zero-length view
  // of it. An empty key matches nothing.
  if (!value || key.empty())
    return false;
  int result = trie_->exactMatchSearch<int>(key.data(), key.length());
  if (result == -1) {
    return false;
  }
  *value = result;
  return true;
}

// Given a key, search all the keys in the tree that share
// a common prefix with that key.
void Prism::CommonPrefixSearch(std::string_view key, vector<Match>* result) {
  if (!result || key.empty())
    return;
  result->resize(key.length());
  size_t num_results = trie_->commonPrefixSearch(key.data(), &result->front(),
                                                 key.length(), key.length());
  result->resize(num_results);
}

void Prism::ExpandSearch(std::string_view key,
                         vector<Match>* result,
                         size_t limit) {
  if (!result)
    return;
  result->clear();
  size_t count = 0;
  size_t node_pos = 0;
  size_t key_pos = 0;
  const char* search_key = key.empty() ? "" : key.data();
  int ret = trie_->traverse(search_key, node_pos, key_pos, key.length());
  // key is not a valid path
  if (ret == -2)
    return;
  if (ret != -1) {
    result->push_back(Match{ret, key_pos});
    if (limit && ++count >= limit)
      return;
  }
  const char* alphabet =
      (format_ > 1.0 - DBL_EPSILON) ? metadata_->alphabet : kDefaultAlphabet;
  std::queue<node_t> q;
  q.emplace(node_pos, key_pos);
  while (!q.empty()) {
    const node_t node = q.front();
    q.pop();
    for (const char* c = alphabet; *c; ++c) {
      size_t next_node_pos = node.node_pos;
      size_t next_key_pos = 0;
      ret = trie_->traverse(c, next_node_pos, next_key_pos, 1);
      if (ret <= -2)
        continue;
      const size_t matched_length = node.key_length + next_key_pos;
      q.emplace(next_node_pos, matched_length);
      if (ret >= 0) {
        result->push_back(Match{ret, matched_length});
        if (limit && ++count >= limit)
          return;
      }
    }
  }
}

SpellingAccessor Prism::QuerySpelling(SyllableId spelling_id) {
  return SpellingAccessor(spelling_map_, spelling_id);
}

size_t Prism::array_size() const {
  return trie_->size();
}

size_t Prism::max_key_length() const {
  return IsOpen() && metadata_ ? metadata_->max_key_length : 0;
}

uint32_t Prism::dict_file_checksum() const {
  return IsOpen() && metadata_ ? metadata_->dict_file_checksum : 0;
}

uint32_t Prism::schema_file_checksum() const {
  return IsOpen() && metadata_ ? metadata_->schema_file_checksum : 0;
}

}  // namespace rime
