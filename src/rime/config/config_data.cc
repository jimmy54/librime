//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include <boost/algorithm/string.hpp>
#include <boost/crc.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <filesystem>

#include <yaml-cpp/yaml.h>

#include <rime/config/config_compiler.h>
#include <rime/config/config_cow_ref.h>
#include <rime/config/config_data.h>
#include <rime/config/config_source.h>
#include <rime/config/config_types.h>

namespace rime {

an<ConfigItem> ConvertFromYaml(const YAML::Node& yaml_node,
                               ConfigCompiler* compiler);

void EmitYaml(an<ConfigItem> node, YAML::Emitter* emitter, int depth);

ConfigData::~ConfigData() {
  if (auto_save_)
    Save();
}

bool ConfigData::Save() {
  return modified_ && !file_path_.empty() && SaveToFile(file_path_);
}

bool ConfigData::LoadFromStream(std::istream& stream) {
  if (!stream.good()) {
    LOG(ERROR) << "failed to load config from stream.";
    return false;
  }
  try {
    YAML::Node doc = YAML::Load(stream);
    root = ConvertFromYaml(doc, nullptr);
  } catch (YAML::Exception& e) {
    LOG(ERROR) << "Error parsing YAML: " << e.what();
    return false;
  }
  return true;
}

bool ConfigData::SaveToStream(std::ostream& stream) const {
  if (!stream.good()) {
    LOG(ERROR) << "failed to save config to stream.";
    return false;
  }
  try {
    YAML::Emitter emitter(stream);
    EmitYaml(root, &emitter, 0);
    if (!emitter.good() || !stream.good())
      return false;
  } catch (YAML::Exception& e) {
    LOG(ERROR) << "Error emitting YAML: " << e.what();
    return false;
  }
  return true;
}

// 摘要与 YAML 解析必须使用同一批字节，防止编辑器在两次打开之间替换文件。
static string ReadConfigSource(const path& file_path, string* bytes) {
  std::error_code ec;
  const auto status = std::filesystem::status(file_path, ec);
  if (status.type() == std::filesystem::file_type::not_found ||
      ec == std::errc::no_such_file_or_directory)
    return "missing";
  if (ec || !std::filesystem::is_regular_file(status))
    return {};
  std::ifstream in(file_path.c_str(), std::ios::binary);
  if (!in)
    return {};
  boost::crc_32_type crc(0);
  std::array<char, 16384> buffer;
  while (in) {
    in.read(buffer.data(), buffer.size());
    const auto count = static_cast<size_t>(in.gcount());
    crc.process_bytes(buffer.data(), count);
    if (bytes)
      bytes->append(buffer.data(), count);
  }
  return in.eof() && !in.bad() ? std::to_string(crc.checksum()) : string();
}

string ConfigSourceChecksum(const path& file_path) {
  return ReadConfigSource(file_path, nullptr);
}

bool ConfigData::LoadFromFile(const path& file_path, ConfigCompiler* compiler) {
  return LoadFromFile(file_path, compiler, nullptr);
}

bool ConfigData::LoadFromFile(const path& file_path,
                              ConfigCompiler* compiler,
                              string* checksum) {
  // update status
  file_path_ = file_path;
  modified_ = false;
  root.reset();
  string bytes;
  if (checksum) {
    *checksum = ReadConfigSource(file_path, &bytes);
    if (*checksum == "missing")
      return false;
    if (checksum->empty()) {
      if (compiler)
        compiler->ReportError("无法读取配置 " + file_path.to_utf8_string());
      return false;
    }
  } else if (!std::filesystem::exists(file_path)) {
    if (!boost::ends_with(file_path.to_utf8_string(), ".custom.yaml"))
      LOG(WARNING) << "nonexistent config file '" << file_path << "'.";
    return false;
  }
  LOG(INFO) << "loading config file '" << file_path << "'.";
  try {
    YAML::Node doc =
        checksum ? YAML::Load(bytes) : YAML::LoadFile(file_path.string());
    root = ConvertFromYaml(doc, compiler);
  } catch (YAML::Exception& e) {
    LOG(ERROR) << "Error parsing YAML \"" << file_path << "\" : " << e.what();
    if (compiler)
      compiler->ReportError("解析 YAML 失败 " + file_path.to_utf8_string() +
                            " " + e.what());
    return false;
  }
  return true;
}

static bool WriteConfigFile(const ConfigData& data, const path& file_path) {
  if (file_path.empty())
    return false;
  LOG(INFO) << "saving config file '" << file_path << "'.";
  std::ofstream out(file_path.c_str());
  if (!data.SaveToStream(out))
    return false;
  out.close();
  return out.good();
}

bool ConfigData::SaveToFile(const path& file_path) {
  file_path_ = file_path;
  modified_ = false;
  return WriteConfigFile(*this, file_path);
}

bool SyncLivePath(const path& file, bool directory) {
#ifdef _WIN32
  if (directory) {
    // Windows CRT 无法打开目录执行 _commit。
    std::error_code ec;
    return std::filesystem::is_directory(file, ec);
  }
  const int fd = _wopen(file.c_str(), _O_WRONLY | _O_BINARY | _O_NOINHERIT);
  if (fd < 0)
    return false;
  const bool synced = _commit(fd) == 0;
  return _close(fd) == 0 && synced;
#else
  int flags = O_RDONLY;
#ifdef O_CLOEXEC
  flags |= O_CLOEXEC;
#endif
#ifdef O_DIRECTORY
  if (directory)
    flags |= O_DIRECTORY;
#endif
  int fd;
  do {
    fd = ::open(file.c_str(), flags);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0)
    return false;
  int result;
  do {
    result = ::fsync(fd);
  } while (result < 0 && errno == EINTR);
  const bool synced =
      result == 0 || (directory && (errno == EINVAL || errno == ENOTSUP));
  return ::close(fd) == 0 && synced;
#endif
}

bool ConfigData::SaveToFileAtomic(const path& file_path, bool durable) {
  if (file_path.empty())
    return false;
  // 同目录替换成功后才更新状态，避免失败时丢失旧产物或保存到临时路径。
  const path parent = file_path.parent_path();
  const path temporary =
      parent /
      (boost::uuids::to_string(boost::uuids::random_generator()()) + ".tmp");
  std::error_code ec;
  if (WriteConfigFile(*this, temporary) &&
      (!durable || SyncLivePath(temporary))) {
    std::filesystem::rename(temporary, file_path, ec);
    if (!ec) {
      file_path_ = file_path;
      modified_ = false;
      // 替换已生效。此时返回失败会导致内存版本和可见的清单不一致。
      if (durable && !SyncLivePath(parent.empty() ? path(".") : parent, true))
        LOG(WARNING) << "无法同步配置所在目录 " << file_path;
      return true;
    }
  }
  std::filesystem::remove(temporary, ec);
  return false;
}

bool ConfigData::IsListItemReference(const string& key) {
  return key.length() > 1 && key[0] == '@' && std::isalnum(key[1]);
}

string ConfigData::FormatListIndex(size_t index) {
  std::ostringstream formatted;
  formatted << "@" << index;
  return formatted.str();
}

static const string kAfter("after");
static const string kBefore("before");
static const string kLast("last");
static const string kNext("next");

size_t ConfigData::ResolveListIndex(an<ConfigItem> item,
                                    const string& key,
                                    bool read_only) {
  if (!IsListItemReference(key)) {
    return 0;
  }
  an<ConfigList> list = As<ConfigList>(item);
  if (!list) {
    return 0;
  }
  size_t cursor = 1;
  unsigned int index = 0;
  bool will_insert = false;
  if (key.compare(cursor, kNext.length(), kNext) == 0) {
    cursor += kNext.length();
    index = list->size();
  } else if (key.compare(cursor, kBefore.length(), kBefore) == 0) {
    cursor += kBefore.length();
    will_insert = true;
  } else if (key.compare(cursor, kAfter.length(), kAfter) == 0) {
    cursor += kAfter.length();
    index += 1;  // after i == before i+1
    will_insert = true;
  }
  if (cursor < key.length() && key[cursor] == ' ') {
    ++cursor;
  }
  if (key.compare(cursor, kLast.length(), kLast) == 0) {
    index += list->size();
    if (index != 0) {  // when list is empty, (before|after) last == 0
      --index;
    }
  } else {
    index += std::strtoul(key.c_str() + cursor, nullptr, 10);
  }
  if (will_insert && !read_only) {
    list->Insert(index, nullptr);
  }
  return index;
}

class ConfigDataRootRef : public ConfigItemRef {
 public:
  ConfigDataRootRef(ConfigData* data) : ConfigItemRef(nullptr), data_(data) {}
  an<ConfigItem> GetItem() const override { return data_->root; }
  void SetItem(an<ConfigItem> item) override { data_->root = item; }

 private:
  ConfigData* data_;
};

an<ConfigItemRef> TypeCheckedCopyOnWrite(an<ConfigItemRef> parent,
                                         const string& key) {
  // special case to allow editing current node by __append: __merge: /+: /=:
  if (key.empty()) {
    return parent;
  }
  bool is_list = ConfigData::IsListItemReference(key);
  auto expected_node_type = is_list ? ConfigItem::kList : ConfigItem::kMap;
  an<ConfigItem> existing_node = *parent;
  if (existing_node && existing_node->type() != expected_node_type) {
    LOG(ERROR) << "copy on write failed; incompatible node type: " << key;
    return nullptr;
  }
  return Cow(parent, key);
}

an<ConfigItemRef> TraverseCopyOnWrite(an<ConfigItemRef> head,
                                      const string& node_path) {
  DLOG(INFO) << "TraverseCopyOnWrite(" << node_path << ")";
  if (node_path.empty() || node_path == "/") {
    return head;
  }
  vector<string> keys = ConfigData::SplitPath(node_path);
  size_t n = keys.size();
  for (size_t i = 0; i < n; ++i) {
    const auto& key = keys[i];
    if (auto child = TypeCheckedCopyOnWrite(head, key)) {
      head = child;
    } else {
      LOG(ERROR) << "while writing to " << node_path;
      return nullptr;
    }
  }
  return head;
}

bool ConfigData::TraverseWrite(const string& node_path, an<ConfigItem> item) {
  LOG(INFO) << "write: " << node_path;
  auto root = New<ConfigDataRootRef>(this);
  if (auto target = TraverseCopyOnWrite(root, node_path)) {
    *target = item;
    set_modified();
    return true;
  } else {
    return false;
  }
}

vector<string> ConfigData::SplitPath(const string& node_path) {
  vector<string> keys;
  auto is_separator = boost::is_any_of("/");
  auto trimmed_path = boost::trim_left_copy_if(node_path, is_separator);
  boost::split(keys, trimmed_path, is_separator);
  return keys;
}

string ConfigData::JoinPath(const vector<string>& keys) {
  return boost::join(keys, "/");
}

an<ConfigItem> ConfigData::Traverse(const string& node_path) const {
  DLOG(INFO) << "traverse: " << node_path;
  if (node_path.empty() || node_path == "/") {
    return root;
  }
  vector<string> keys = SplitPath(node_path);
  // find the YAML::Node, and wrap it!
  an<ConfigItem> p = root;
  for (auto& key : keys) {
    ConfigItem::ValueType node_type = ConfigItem::kMap;
    size_t list_index = 0;
    if (IsListItemReference(key)) {
      node_type = ConfigItem::kList;
      list_index = ResolveListIndex(p, key, true);
    }
    if (!p || p->type() != node_type) {
      return nullptr;
    }
    if (node_type == ConfigItem::kList) {
      p = As<ConfigList>(p)->GetAt(list_index);
    } else {
      p = As<ConfigMap>(p)->Get(key);
    }
  }
  return p;
}

namespace {

struct YamlAncestor {
  const YAML::Node& node;
  const YamlAncestor* parent;
};

an<ConfigItem> ConvertYamlNode(const YAML::Node& node,
                               ConfigCompiler* compiler,
                               const YamlAncestor* parent) {
  if (YAML::NodeType::Null == node.Type()) {
    return nullptr;
  }
  if (YAML::NodeType::Scalar == node.Type()) {
    return New<ConfigValue>(node.as<string>());
  }
  // YAML 别名允许共享子树。仅回到当前祖先节点时才形成递归，不能展开为配置树。
  for (auto ancestor = parent; ancestor; ancestor = ancestor->parent) {
    if (node.is(ancestor->node))
      throw YAML::RepresentationException(node.Mark(), "YAML 别名循环引用");
  }
  const YamlAncestor current{node, parent};
  if (YAML::NodeType::Sequence == node.Type()) {
    auto config_list = New<ConfigList>();
    for (auto&& it : node) {
      if (compiler) {
        compiler->Push(config_list, config_list->size());
      }
      config_list->Append(ConvertYamlNode(it, compiler, &current));
      if (compiler) {
        compiler->Pop();
      }
    }
    return config_list;
  } else if (YAML::NodeType::Map == node.Type()) {
    auto config_map = New<ConfigMap>();
    for (auto it = node.begin(), end = node.end(); it != end; ++it) {
      string key = it->first.as<string>();
      if (compiler) {
        compiler->Push(config_map, key);
      }
      auto value = ConvertYamlNode(it->second, compiler, &current);
      if (compiler) {
        compiler->Pop();
      }
      if (!compiler || !compiler->Parse(key, value)) {
        config_map->Set(key, value);
      }
    }
    return config_map;
  }
  return nullptr;
}

}  // namespace

an<ConfigItem> ConvertFromYaml(const YAML::Node& node,
                               ConfigCompiler* compiler) {
  return ConvertYamlNode(node, compiler, nullptr);
}

void EmitScalar(const string& str_value, YAML::Emitter* emitter) {
  if (str_value.find_first_of("\r\n") != string::npos) {
    *emitter << YAML::Literal;
  } else if (!std::all_of(str_value.cbegin(), str_value.cend(), [](auto ch) {
               return std::isalnum(ch) || ch == '_' || ch == '.';
             })) {
    *emitter << YAML::DoubleQuoted;
  }
  *emitter << str_value;
}

void EmitYaml(an<ConfigItem> node, YAML::Emitter* emitter, int depth) {
  if (!node || !emitter)
    return;
  if (node->type() == ConfigItem::kScalar) {
    auto value = As<ConfigValue>(node);
    EmitScalar(value->str(), emitter);
  } else if (node->type() == ConfigItem::kList) {
    if (depth >= 3) {
      *emitter << YAML::Flow;
    }
    *emitter << YAML::BeginSeq;
    auto list = As<ConfigList>(node);
    for (auto& it : *list) {
      EmitYaml(it, emitter, depth + 1);
    }
    *emitter << YAML::EndSeq;
  } else if (node->type() == ConfigItem::kMap) {
    if (depth >= 3) {
      *emitter << YAML::Flow;
    }
    *emitter << YAML::BeginMap;
    auto map = As<ConfigMap>(node);
    for (auto& it : *map) {
      if (!it.second || it.second->type() == ConfigItem::kNull)
        continue;
      *emitter << YAML::Key;
      EmitScalar(it.first, emitter);
      *emitter << YAML::Value;
      EmitYaml(it.second, emitter, depth + 1);
    }
    *emitter << YAML::EndMap;
  }
}

}  // namespace rime
