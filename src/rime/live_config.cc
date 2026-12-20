//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <rime/live_config.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <thread>

#if defined(__APPLE__) || defined(__linux__)
#include <sys/stat.h>
#endif

#include <boost/algorithm/string/predicate.hpp>
#include <boost/crc.hpp>

#include <rime/config.h>
#include <rime/config/config_data.h>
#include <rime/config/config_source.h>
#include <rime/config/live_config_validation.h>
#include <rime/deployer.h>
#include <rime/filter.h>
#include <rime/live_index_store.h>
#include <rime/live_resource_store.h>
#include <rime/processor.h>
#include <rime/registry.h>
#include <rime/resource.h>
#include <rime/segmentor.h>
#include <rime/service.h>
#include <rime/switcher.h>
#include <rime/translator.h>

namespace rime {
namespace {

constexpr char kPageSize[] = "menu/page_size";
constexpr char kDefault[] = "default";
constexpr char kSchemaSuffix[] = ".schema";
// 自带完整配置树的条目不依赖显式部署基线。
constexpr char kSource[] = "source";
using Checksums = map<string, string>;
using ConfigCache = map<string, pair<string, string>>;

// 同时覆盖清单和每个配置的内容，避免合法 YAML 的部分损坏造成跨版本拼接。
string CacheChecksum(const ConfigCache& entries,
                     const an<ConfigMap>& indexes,
                     const an<ConfigMap>& resources) {
  boost::crc_32_type crc(0);
  auto append = [&](const string& data) {
    const auto size = std::to_string(data.size()) + ":";
    crc.process_bytes(size.data(), size.size());
    crc.process_bytes(data.data(), data.size());
  };
  for (const auto& [id, entry] : entries) {
    append(id);
    append(entry.first);
    append(entry.second);
  }
  for (const auto& part : {indexes, resources}) {
    if (!part)
      continue;
    if (part == resources)
      append("resources");
    Config data;
    data.SetItem("/", part);
    std::ostringstream stream;
    if (!data.SaveToStream(stream))
      throw std::runtime_error("资源清单无法序列化");
    append(stream.str());
  }
  return std::to_string(crc.checksum());
}

// YAML 块标量在文件末尾和中间可能有不同的终止换行。
string CacheValue(string text) {
  while (!text.empty() && text.back() == '\n')
    text.pop_back();
  return text;
}

// 发布后不再修改配置节点。保留去除元数据和页长的语义内容，用于跨版本比较。
struct Image {
  an<ConfigItem> tree;
  string settings;
  string baseline_spelling;
  int size = 5;
  bool general_override = false;
};

struct Root {
  Checksums inputs;
  string baseline;
  bool has_source = false;
  bool standalone = false;
  an<const Image> image;
  string serialized_override;
  string error;
};

struct FileStamp {
  std::filesystem::file_time_type time;
  uintmax_t size = 0;
  string checksum;
#if defined(__APPLE__) || defined(__linux__)
  ino_t inode = 0;
  timespec change = {};
#endif

  bool Unchanged(const path& file, const FileStamp* previous) {
    std::error_code ec;
    time = std::filesystem::last_write_time(file, ec);
    if (ec)
      return false;
    size = std::filesystem::file_size(file, ec);
    if (ec)
      return false;
#if defined(__APPLE__) || defined(__linux__)
    // 编辑器原子替换或刻意保留 mtime 时，仍能尽快识别大词典的更新。
    struct stat info;
    if (stat(file.c_str(), &info))
      return false;
    inode = info.st_ino;
#ifdef __APPLE__
    change = info.st_ctimespec;
#else
    change = info.st_ctim;
#endif
    if (!previous || inode != previous->inode ||
        change.tv_sec != previous->change.tv_sec ||
        change.tv_nsec != previous->change.tv_nsec)
      return false;
#endif
    return previous && time == previous->time && size == previous->size;
  }
};

// ConfigItemRef::operator[] 可以绕过 ConfigData 的写时复制直接改子节点。
// 每个外部句柄及引擎使用私有树，后台只持有不可变的原件。
an<ConfigItem> Clone(const an<ConfigItem>& node) {
  if (auto value = As<ConfigValue>(node))
    return New<ConfigValue>(value->str());
  if (auto list = As<ConfigList>(node)) {
    auto copy = New<ConfigList>();
    for (const auto& item : *list)
      copy->Append(Clone(item));
    return copy;
  }
  if (auto map = As<ConfigMap>(node)) {
    auto copy = New<ConfigMap>();
    for (const auto& [key, item] : *map)
      copy->Set(key, Clone(item));
    return copy;
  }
  return nullptr;
}

bool ValidSchemaId(const string& id) {
  return !id.empty() && id.front() != '.' && id.find("..") == string::npos &&
         id.find('\\') == string::npos && id.find(':') == string::npos &&
         !path(id).has_root_path();
}

bool ValidConfigId(const string& id) {
  return id == kDefault ||
         (boost::ends_with(id, kSchemaSuffix) &&
          ValidSchemaId(id.substr(0, id.size() - (sizeof(kSchemaSuffix) - 1))));
}

bool MaskedConfig(Config& config, string* out) {
  Config copy;
  std::ostringstream stream;
  if (!copy.SetItem("/", config.GetItem("/")) ||
      !copy.SetString("__build_info", "") || !copy.SetInt(kPageSize, 5) ||
      !copy.SaveToStream(stream))
    return false;
  *out = stream.str();
  return true;
}

int PageSize(Config& config) {
  auto item = config.GetItem(kPageSize);
  if (!item)
    return 5;
  auto value = As<ConfigValue>(item);
  int size = 0;
  if (!value || !value->GetInt(&size) || std::to_string(size) != value->str() ||
      size <= 0)
    return 0;
  return size;
}

bool CanSelect(Config& config, int size) {
  string keys;
  config.GetString("menu/alternative_select_keys", &keys);
  const auto labels = config.GetListSize("menu/alternative_select_labels");
  return size > 0 &&
         static_cast<size_t>(size) <= (keys.empty() ? 10 : keys.size()) &&
         (!labels || static_cast<size_t>(size) <= labels);
}

}  // namespace

struct LiveConfigSnapshot {
  bool startup = false;
  an<const Image> full_default;
  map<string, an<const Image>> configs;
  vector<string> schemas;
  IndexVersion indexes;
  ResourceVersion resources;

  bool HasEngine(const string& schema) const {
    auto it = configs.find(schema + kSchemaSuffix);
    if (it == configs.end())
      return false;
    Config config;
    config.SetItem("/", it->second->tree);
    return config.GetListSize("engine/processors") > 0;
  }

  IndexSchemas IndexDefinitions() const {
    IndexSchemas definitions;
    for (const auto& [id, image] : configs)
      if (id != kDefault)
        definitions[id] = {image->tree, image->baseline_spelling};
    return definitions;
  }
};

namespace {

thread_local const LiveConfigSnapshot* pinned_version = nullptr;
thread_local unsigned workspace_depth = 0;

struct Publication {
  uint64_t revision = 0;
  ConfigVersion version = LiveConfig::Baseline();
  ConfigVersion input;
  bool ready = false;
  bool preparing = false;
  string error;
};

bool ReadSchemaList(const Image& image, vector<string>* schemas) {
  Config defaults;
  defaults.SetItem("/", image.tree);
  auto list = defaults.GetList("schema_list");
  if (!list || list->empty())
    return false;
  for (const auto& item : *list) {
    auto row = As<ConfigMap>(item);
    auto schema = row ? row->GetValue("schema") : nullptr;
    if (!schema || !ValidSchemaId(schema->str()))
      return false;
    if (auto conditions = row->Get("case")) {
      auto list = As<ConfigList>(conditions);
      if (!list)
        return false;
      for (const auto& condition : *list) {
        auto key = As<ConfigValue>(condition);
        if (!key || key->empty())
          return false;
      }
    }
  }
  // 和实际方案菜单采用相同的 case 条件与顺序。
  Switcher::ForEachSchemaListEntry(&defaults, [&](const string& id) {
    schemas->push_back(id);
    return true;
  });
  return !schemas->empty();
}

// 在初始化线程复制注册表的名称和类型，工作线程不触碰组件工厂。
class AvailableComponents {
 public:
  AvailableComponents() {
    for (auto& [name, factory] : Registry::instance().components()) {
      if (dynamic_cast<Processor::Component*>(factory))
        names_["processors"].insert(name);
      if (dynamic_cast<Segmentor::Component*>(factory))
        names_["segmentors"].insert(name);
      if (dynamic_cast<Translator::Component*>(factory))
        names_["translators"].insert(name);
      if (dynamic_cast<Filter::Component*>(factory))
        names_["filters"].insert(name);
    }
  }

  string Check(Config& config) const {
    for (const string key :
         {"processors", "segmentors", "translators", "filters"}) {
      auto list = config.GetList("engine/" + key);
      if (!list)
        continue;
      auto found = names_.find(key);
      for (const auto& item : *list) {
        string spec;
        if (!ParseLiveComponentSpec(item, &spec) || found == names_.end() ||
            !found->second.count(spec.substr(0, spec.find('@'))))
          return "engine/" + key + " 包含无效或未注册组件 " + spec;
      }
    }
    return {};
  }

 private:
  map<string, set<string>> names_;
};

}  // namespace

bool LiveConfig::HasDeployedSchema(const Deployer& deployer) try {
  FallbackResourceResolver deployed({"compiled_config", "", ".yaml"});
  deployed.set_root_path(deployer.staging_dir);
  deployed.set_fallback_root_path(deployer.prebuilt_data_dir);
  Config config;
  auto file = deployed.ResolvePath(kDefault);
  if (!std::filesystem::is_regular_file(file) || !config.LoadFromFile(file))
    return false;
  FallbackResourceResolver binary({"binary", "", ""});
  binary.set_root_path(deployer.staging_dir);
  binary.set_fallback_root_path(deployer.prebuilt_data_dir);
  bool available = false;
  // 部署不完整时，不能仅据首项宣布就绪。切换器还可能选中上次使用的方案。
  Switcher::ForEachSchemaListEntry(&config, [&](const string& id) {
    available = false;
    Config schema;
    string checked;
    if (!ValidSchemaId(id) ||
        !schema.LoadFromFile(deployed.ResolvePath(id + kSchemaSuffix)) ||
        !schema.GetString("schema/schema_id", &checked) || checked != id ||
        !schema.GetListSize("engine/processors"))
      return false;
    auto indexes = RequiredLiveIndexes(schema);
    for (const auto& binding : LiveDictionaryBindings(schema))
      for (const auto& pack : binding.packs)
        indexes.insert(pack + ".table.bin");
    for (const auto& name : indexes) {
      std::error_code ec;
      auto path = binary.ResolvePath(name);
      if (!std::filesystem::is_regular_file(path, ec) ||
          !std::filesystem::file_size(path, ec) || ec)
        return false;
    }
    available = true;
    return true;
  });
  return available;
} catch (const std::exception& ex) {
  LOG(WARNING) << "无法读取已部署的方案 " << ex.what();
  return false;
}

struct LiveConfig::Worker {
  explicit Worker(Deployer& deployer)
      : source({"config", "", ".yaml"}),
        deployed({"compiled_config", "", ".yaml"}),
        index_store(deployer),
        resource_store(deployer),
        cache(deployer.staging_dir / ".live-config") {
    source.set_root_path(deployer.user_data_dir);
    source.set_fallback_root_path(deployer.shared_data_dir);
    deployed.set_root_path(deployer.staging_dir);
    deployed.set_fallback_root_path(deployer.prebuilt_data_dir);
    published = New<Publication>();
    has_baseline = HasDeployedSchema(deployer);
    if (!deployer.InitializeInstallation()) {
      published->ready = has_baseline;
      published->revision = 1;
      published->error =
          "无法初始化安装信息，请检查用户目录及 installation.yaml";
      return;
    }
    Config user;
    const auto preferences = deployer.user_data_dir / "user.yaml";
    if (std::filesystem::is_regular_file(preferences) &&
        user.LoadFromFile(preferences))
      user.GetString("var/previously_selected_schema", &previous_schema);
    for (const auto& file : {cache, PreviousCache()}) {
      try {
        Restore(file);
        if (manifest)
          break;
      } catch (const std::exception& ex) {
        LOG(WARNING) << "忽略损坏的动态配置缓存 " << file << " " << ex.what();
      }
    }
    published->ready = has_baseline || !published->version->schemas.empty();
    published->preparing = !published->ready;
#ifndef RIME_NO_THREADING
    // 纯源启动只链接输入配置。首键和状态查询不参与后台任务的同步。
    // 通过 roots 复用已校验的树，后台独立生成资源、索引和持久化清单。
    if (published->preparing) {
      try {
        published->input = PrepareInput();
      } catch (const std::exception& ex) {
        roots.clear();
        LOG(WARNING) << "无法预读首选方案 " << ex.what();
      }
    }
    thread = std::thread([this] { Run(); });
#endif
  }

  void Stop() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopping = true;
    }
    wake.notify_all();
    if (thread.joinable())
      thread.join();
  }

  path PreviousCache() const {
    return cache.parent_path() / ".live-config.previous";
  }

  bool PrepareImage(const string& id,
                    Config* base,
                    Config& candidate,
                    Root& root) {
    auto image = New<Image>();
    image->tree = candidate.GetItem("/");
    image->size = PageSize(candidate);
    const int original = base ? PageSize(*base) : 0;
    if (!image->size ||
        (!CanSelect(candidate, image->size) &&
         (!base || image->size != original || CanSelect(*base, original)))) {
      root.error = id + " 的 menu/page_size 无效或与选字键、标签不兼容";
      return false;
    }
    string old_settings;
    if (!MaskedConfig(candidate, &image->settings) ||
        (base && base != &candidate && !MaskedConfig(*base, &old_settings))) {
      root.error = id + " 配置无法序列化";
      return false;
    }
    root.standalone = !base;
    image->general_override =
        !base || (base != &candidate && image->settings != old_settings);
    if (!base && !ValidateSourceConfig(id, candidate, &root.error))
      return false;
    if (base && image->general_override &&
        !ValidateLiveConfig(id, *base, candidate, &root.error,
                            index_store.enabled()))
      return false;
    if (id != kDefault) {
      string schema_id;
      if (!candidate.GetString("schema/schema_id", &schema_id) ||
          schema_id + kSchemaSuffix != id ||
          (!candidate.GetMap("engine") &&
           !candidate.GetValue("translator/dictionary"))) {
        root.error = id + " 的方案标识或引擎配置无效";
        return false;
      }
      auto reason = components.Check(candidate);
      if (!reason.empty()) {
        root.error = id + " " + reason;
        return false;
      }
      if (base)
        image->baseline_spelling = LiveSpellingKey(*base);
      if (!base && !index_store.enabled() &&
          !LiveDictionaryBindings(candidate).empty()) {
        root.error = id + " 未加载词典编译模块";
        return false;
      }
    }
    if (image->general_override || image->size != original) {
      std::ostringstream out;
      if (!candidate.SaveToStream(out)) {
        root.error = id + " 配置无法写入缓存";
        return false;
      }
      root.serialized_override = CacheValue(out.str());
    }
    root.image = std::move(image);
    return true;
  }

  // 缓存只保存变化的配置树，清单固定其余配置的部署基线。任一项失效就整批丢弃。
  void Restore(const path& from) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(from, ec))
      return;
    auto data = New<ConfigData>();
    Config saved(data);
    if (!saved.LoadFromFile(from))
      return;
    auto baselines = saved.GetMap("baselines");
    auto configs = saved.GetMap("configs");
    auto legacy = saved.GetMap("pages");
    if (baselines ? !configs : !legacy)
      return;
    if (baselines)
      for (const auto& [id, item] : *configs)
        if (!baselines->HasKey(id) || !Is<ConfigValue>(item))
          return;
    auto version = New<LiveConfigSnapshot>();
    ConfigCache restored;
    for (const auto& [id, item] : *(baselines ? baselines : legacy)) {
      if (!ValidConfigId(id))
        return;
      auto row = As<ConfigMap>(item);
      auto digest = baselines ? As<ConfigValue>(item)
                    : row     ? row->GetValue("baseline")
                              : nullptr;
      auto file = deployed.ResolvePath(id);
      Config base;
      if (!digest || digest->empty())
        return;
      const bool standalone = baselines && digest->str() == kSource;
      if (!standalone && (ConfigSourceChecksum(file) != digest->str() ||
                          !base.LoadFromFile(file)))
        return;
      Config candidate;
      Config* current = &base;
      if (!baselines) {
        // 兼容前一阶段的页长缓存。
        auto value = row->GetValue("size");
        int size = 0;
        if (!value || !value->GetInt(&size) ||
            std::to_string(size) != value->str() ||
            !candidate.SetItem("/", base.GetItem("/")) ||
            !candidate.SetInt(kPageSize, size))
          return;
        current = &candidate;
      } else if (auto value = configs->GetValue(id)) {
        std::istringstream in(value->str());
        if (!candidate.LoadFromStream(in))
          return;
        current = &candidate;
      } else if (standalone) {
        return;
      }
      Root root;
      if (!PrepareImage(id, standalone ? nullptr : &base, *current, root))
        return;
      version->configs[id] = root.image;
      auto value = baselines ? configs->GetValue(id) : nullptr;
      restored[id] = {digest->str(), value ? CacheValue(value->str())
                                           : root.serialized_override};
    }
    if (baselines) {
      string checksum;
      auto indexes = saved.GetMap("indexes");
      auto resources = saved.GetMap("resources");
      if (!saved.GetString("checksum", &checksum) ||
          checksum != CacheChecksum(restored, indexes, resources))
        return;
      auto defaults = version->configs.find(kDefault);
      if (defaults == version->configs.end() ||
          !ReadSchemaList(*defaults->second, &version->schemas))
        return;
      for (const auto& schema : version->schemas)
        if (!version->HasEngine(schema))
          return;
      if (indexes)
        version->indexes =
            index_store.Restore(version->IndexDefinitions(), indexes);
      else if (index_store.enabled() && version->configs.size() > 1) {
        // 旧清单没有索引，不能用它恢复需要新词典的配置。
        for (const auto& [id, image] : version->configs) {
          Config base, candidate;
          candidate.SetItem("/", image->tree);
          if (!base.LoadFromFile(deployed.ResolvePath(id)) ||
              !ValidateLiveConfig(id, base, candidate, nullptr))
            return;
        }
      }
      if (resources)
        version->resources =
            resource_store.Restore(version->IndexDefinitions(), resources);
      if (from == cache)
        persisted_checksum = checksum;
    }
    manifest = std::move(data);
    persisted = std::move(restored);
    published->version = std::move(version);
  }

  bool Persist(const LiveConfigSnapshot& version) {
    const auto& indexes = version.indexes;
    ConfigCache changes;
    bool overridden = false;
    for (const auto& [id, image] : version.configs) {
      const auto& root = roots.at(id);
      auto& entry = changes[id];
      entry = {root.standalone ? kSource : root.baseline,
               root.serialized_override};
      if (image != root.image) {
        // 首个方案提前就绪时，缓存中只可列出已发布的方案。
        Config filtered;
        filtered.SetItem("/", image->tree);
        std::ostringstream out;
        if (!filtered.SaveToStream(out))
          return false;
        entry.second = CacheValue(out.str());
      }
      overridden |= !entry.second.empty();
    }
    auto resource_map =
        version.resources ? version.resources->Manifest() : nullptr;
    if (!overridden && !indexes && !resource_map)
      changes.clear();
    auto index_map = indexes ? indexes->Manifest() : nullptr;
    const auto checksum = CacheChecksum(changes, index_map, resource_map);
    if (!index_store.has_pending() && checksum == persisted_checksum)
      return true;
    auto data = New<ConfigData>();
    Config saved(data);
    auto baselines = New<ConfigMap>();
    auto configs = New<ConfigMap>();
    for (const auto& [id, entry] : changes) {
      baselines->Set(id, New<ConfigValue>(entry.first));
      if (!entry.second.empty())
        configs->Set(id, New<ConfigValue>(entry.second));
    }
    saved.SetItem("baselines", baselines);
    saved.SetItem("configs", configs);
    if (index_map)
      saved.SetItem("indexes", index_map);
    if (resource_map)
      saved.SetItem("resources", resource_map);
    saved.SetString("checksum", checksum);
    std::error_code ec;
    std::filesystem::create_directories(cache.parent_path(), ec);
    // 只备份在内存中已经校验过的清单。当前文件已损坏时也不能覆盖最后的有效版本。
    if (ec ||
        (manifest && !manifest->SaveToFileAtomic(PreviousCache(), true)) ||
        !data->SaveToFileAtomic(cache, true))
      return false;
    auto previous = std::atomic_load(&published)->version;
    index_store.Collect(indexes, previous->indexes);
    resource_store.Collect(previous->resources);
    manifest = std::move(data);
    persisted_checksum = checksum;
    persisted = std::move(changes);
    return true;
  }

  void Publish(ConfigVersion version, string error, bool preparing = false) {
    auto next = New<Publication>();
    auto current = std::atomic_load(&published);
    next->revision = current->revision + 1;
    next->version = error.empty() ? std::move(version) : current->version;
    next->ready = current->ready || has_baseline || error.empty();
    next->preparing = preparing;
    next->error = std::move(error);
    if (!next->error.empty())
      LOG(WARNING) << "动态配置未应用 " << next->error;
    // 与等待谓词使用同一把锁，避免检查状态和进入等待之间遗漏首批发布。
    // 首选方案可用时立即唤醒，不能等整个工作区的构建锁释放。
    {
      std::lock_guard<std::mutex> lock(mutex);
      std::atomic_store(&published, std::move(next));
    }
    if (current->preparing)
      wake.notify_all();
  }

  bool Reuse(const string& id, Config& base, Root& root) {
    auto inputs = base.GetMap("__build_info/checksums");
    if (!inputs || !inputs->HasKey(id))
      return false;
    for (const auto& [name, item] : *inputs) {
      auto expected = As<ConfigValue>(item);
      if (!expected || expected->empty() ||
          ConfigSourceChecksum(source.ResolvePath(name)) != expected->str())
        return false;
      root.inputs[name] = expected->str();
    }
    return true;
  }

  void Compile(const string& id, Root& root) {
    bool had_source = root.has_source;
    root = Root{};
    auto file = deployed.ResolvePath(id);
    Config base;
    root.baseline = ConfigSourceChecksum(file);
    const bool deployed_ok =
        !root.baseline.empty() && root.baseline != "missing" &&
        base.LoadFromFile(file) && base.GetMap("/") &&
        (id == kDefault ? bool(base.GetList("schema_list"))
                        : bool(base.GetValue("schema/schema_id")));
    root.has_source = true;
    if (deployed_ok && Reuse(id, base, root)) {
      PrepareImage(id, &base, base, root);
      return;
    }
    auto result = BuildConfigInMemory(&source, id);
    root.inputs = std::move(result.checksums);
    if (!result.data) {
      auto previous = persisted.find(id);
      if (deployed_ok && !had_source && root.inputs[id] == "missing" &&
          (previous == persisted.end() || previous->second.second.empty())) {
        root.has_source = false;
        PrepareImage(id, &base, base, root);
      } else {
        root.error = result.error;
      }
      return;
    }
    Config candidate(result.data);
    // 纯源版本发布后也要遵守运行中资源绑定的限制，不能借首次校验绕过。
    if (!deployed_ok) {
      auto active = std::atomic_load(&published)->version;
      if (auto it = active->configs.find(id); it != active->configs.end()) {
        Config previous;
        previous.SetItem("/", it->second->tree);
        if (!ValidateLiveConfig(id, previous, candidate, &root.error,
                                index_store.enabled()))
          return;
      }
    }
    PrepareImage(id, deployed_ok ? &base : nullptr, candidate, root);
  }

  // 先链接 default，按新列表重算依赖闭包。失效根只编译一次，
  // 失败的根仍然跟踪缺失的引用，以便后续保存时恢复。
  an<LiveConfigSnapshot> Prepare(const vector<string>& changed, string* error) {
    auto version = New<LiveConfigSnapshot>();
    set<string> dirty(changed.begin(), changed.end());
    set<string> needed;
    auto require = [&](const string& id) -> an<const Image> {
      if (!needed.insert(id).second)
        return roots.at(id).image;
      auto [it, inserted] = roots.try_emplace(id);
      auto& root = it->second;
      if (inserted || dirty.count(id))
        Compile(id, root);
      if (root.image)
        version->configs[id] = root.image;
      else if (error->empty())
        *error = root.error.empty() ? id + " 构建失败" : root.error;
      return root.image;
    };
    if (auto defaults = require(kDefault)) {
      if (!ReadSchemaList(*defaults, &version->schemas))
        *error = "default 的 schema_list 没有有效方案";
      vector<string> queue = version->schemas;
      set<string> scheduled(queue.begin(), queue.end());
      for (size_t i = 0; i < queue.size(); ++i) {
        if (Wait(0))
          return nullptr;
        auto image = require(queue[i] + kSchemaSuffix);
        if (!image)
          continue;
        if (i < version->schemas.size() && !version->HasEngine(queue[i])) {
          *error = queue[i] + " 缺少引擎配置";
          continue;
        }
        Config config;
        config.SetItem("/", image->tree);
        if (auto deps = config.GetList("schema/dependencies")) {
          for (const auto& item : *deps) {
            auto name = As<ConfigValue>(item);
            if (!name || !ValidSchemaId(name->str())) {
              *error = queue[i] + " 的 schema/dependencies 无效";
              continue;
            }
            if (scheduled.insert(name->str()).second)
              queue.push_back(name->str());
          }
        }
      }
    }
    for (auto it = roots.begin(); it != roots.end();) {
      if (!needed.count(it->first))
        it = roots.erase(it);
      else
        ++it;
    }
    return version;
  }

  // 首次启动可提前发布一个能输入的方案。除声明的依赖，还须纳入次翻译器
  // 引用的 Prism 定义者，避免在其规则尚未载入时编译出错误的直拼索引。
  an<LiveConfigSnapshot> FirstSchema(const LiveConfigSnapshot& all,
                                     const string& schema) {
    if (!all.HasEngine(schema))
      return nullptr;
    using Binding = pair<string, string>;
    map<Binding, string> owners;
    map<string, vector<string>> dependencies;
    map<string, vector<Binding>> references;
    for (const auto& [id, image] : all.configs) {
      if (id == kDefault)
        continue;
      Config config;
      config.SetItem("/", image->tree);
      if (auto list = config.GetList("schema/dependencies"))
        for (const auto& item : *list) {
          auto name = As<ConfigValue>(item);
          if (name)
            dependencies[id].push_back(name->str() + kSchemaSuffix);
        }
      for (const auto& binding : LiveDictionaryBindings(config, true)) {
        Binding key{binding.dictionary, binding.prism};
        if (binding.primary)
          owners.emplace(key, id);
        else if (!binding.prism.empty())
          references[id].push_back(key);
      }
    }
    auto first = SingleSchema(all, schema);
    if (!first)
      return nullptr;
    vector<string> queue{schema + kSchemaSuffix};
    while (!queue.empty()) {
      auto id = queue.back();
      queue.pop_back();
      auto entry = all.configs.find(id);
      if (entry == all.configs.end())
        return nullptr;
      if (!first->configs.insert(*entry).second)
        continue;
      for (const auto& dep : dependencies[id])
        queue.push_back(dep);
      for (const auto& key : references[id])
        if (auto it = owners.find(key); it != owners.end())
          queue.push_back(it->second);
    }
    return first;
  }

  an<LiveConfigSnapshot> SingleSchema(const LiveConfigSnapshot& all,
                                      const string& schema) {
    auto first = New<LiveConfigSnapshot>();
    first->full_default = all.configs.at(kDefault);
    auto defaults = New<Image>(*first->full_default);
    Config config;
    config.SetItem("/", defaults->tree);
    auto list = New<ConfigList>();
    auto row = New<ConfigMap>();
    row->Set("schema", New<ConfigValue>(schema));
    list->Append(row);
    if (!config.SetItem("schema_list", list) ||
        !MaskedConfig(config, &defaults->settings))
      return nullptr;
    defaults->tree = config.GetItem("/");
    defaults->general_override = true;
    first->configs[kDefault] = defaults;
    first->schemas.push_back(schema);
    return first;
  }

  bool BuildResources(LiveConfigSnapshot& version, string* error) {
    try {
      auto active = std::atomic_load(&published)->version;
      auto schemas = version.IndexDefinitions();
      version.resources = resource_store.Prepare(schemas, active->resources);
      version.indexes = index_store.Prepare(
          schemas, active->indexes, !has_baseline, [this] { return Wait(0); });
      return true;
    } catch (const std::exception& ex) {
      if (!version.resources)
        index_store.Invalidate();
      resource_store.DiscardPending();
      index_store.DiscardPending();
      *error = ex.what();
      return false;
    }
  }

  // 每轮对共享依赖只取一次摘要，按已知依赖检查，不遍历用户目录。
  vector<string> Changed(bool verify, bool publishing = false) {
    map<path, FileStamp> current;
    bool checking_indexes = false;
    size_t large_files = 0;
    auto checksum = [&](const path& file) -> const string& {
      auto [it, added] = current.try_emplace(file);
      auto& stamp = it->second;
      if (added) {
        auto prev = stamps.find(file);
        const bool same = stamp.Unchanged(
            file, prev == stamps.end() ? nullptr : &prev->second);
        // 空闲时分批校验大文件，避免反复读取整个词库。发布前核对全部输入。
        bool recheck = verify;
        if (checking_indexes && stamp.size > 256 * 1024 && !publishing)
          recheck = verify && large_files++ == next_large_file;
        if (same && !recheck)
          stamp.checksum = prev->second.checksum;
        else
          stamp.checksum = ConfigSourceChecksum(file);
      }
      return stamp.checksum;
    };
    Checksums seen;
    vector<string> changed;
    for (const auto& [id, root] : roots) {
      bool dirty = (root.baseline.empty() && root.error.empty()) ||
                   root.baseline != checksum(deployed.ResolvePath(id));
      for (const auto& [name, digest] : root.inputs) {
        auto [it, added] = seen.try_emplace(name);
        if (added)
          it->second = checksum(source.ResolvePath(name));
        if (it->second != digest)
          dirty = true;
      }
      if (dirty)
        changed.push_back(id);
    }
    checking_indexes = true;
    if (resource_store.Changed(checksum))
      changed.push_back("#resources");
    if (index_store.Changed(checksum))
      changed.push_back("#indexes");
    else if (verify && !publishing)
      next_large_file =
          next_large_file + 1 < large_files ? next_large_file + 1 : 0;
    stamps = std::move(current);
    return changed;
  }

  bool Wait(int ms) {
    std::unique_lock<std::mutex> lock(mutex);
    if (!ms)
      return stopping;
    return wake.wait_for(lock, std::chrono::milliseconds(ms),
                         [this] { return stopping; });
  }

  vector<string> StartupOrder(const LiveConfigSnapshot& version) {
    auto candidates = version.schemas;
    Config defaults;
    defaults.SetItem("/", version.configs.at(kDefault)->tree);
    bool fixed = false;
    defaults.GetBool("switcher/fix_schema_list_order", &fixed);
    auto previous =
        std::find(candidates.begin(), candidates.end(), previous_schema);
    if (!fixed && previous != candidates.end())
      std::rotate(candidates.begin(), previous, previous + 1);
    return candidates;
  }

  ConfigVersion PrepareInput() {
    LiveConfigSnapshot config;
    auto& defaults = roots[kDefault];
    Compile(kDefault, defaults);
    if (!defaults.image || !ReadSchemaList(*defaults.image, &config.schemas))
      return nullptr;
    config.configs[kDefault] = defaults.image;
    for (const auto& id : StartupOrder(config)) {
      const auto name = id + kSchemaSuffix;
      auto& root = roots[name];
      Compile(name, root);
      if (!root.image)
        continue;
      config.configs[name] = root.image;
      if (!config.HasEngine(id))
        continue;
      // 预备引擎只需要本方案。其他方案及其词典依赖留给后台。
      auto input = SingleSchema(config, id);
      if (input) {
        input->configs[name] = root.image;
        input->startup = true;
      }
      return input;
    }
    return nullptr;
  }

  // 优先准备上次使用的方案。若其依赖已经覆盖完整列表，只尝试一次全量
  // 构建。即使该次失败，也继续尝试可以独立使用的其他方案。
  bool Bootstrap(LiveConfigSnapshot& version,
                 string* error,
                 Checksums& attempted,
                 map<path, string>& attempted_resources) {
    // 缺失或损坏的配置本身不会进入 configs，不能仅按已链接的数量判定完整。
    const bool complete = error->empty();
    bool tried_all = false;
    for (const auto& id : StartupOrder(version)) {
      if (Wait(0))
        return false;
      auto first = FirstSchema(version, id);
      if (!first)
        continue;
      const bool full =
          complete && first->configs.size() == version.configs.size();
      if (full && tried_all)
        continue;
      string reason;
      bool built = BuildResources(full ? version : *first, &reason);
      const auto& inputs = index_store.observed();
      attempted.insert(inputs.begin(), inputs.end());
      const auto& files = resource_store.observed();
      attempted_resources.insert(files.begin(), files.end());
      if (full) {
        tried_all = true;
        if (built)
          return true;
        *error = std::move(reason);
      }
      if (!built)
        continue;
      if (Wait(0) || !Changed(true, true).empty())
        return false;
      if (!Persist(*first)) {
        *error = "无法原子写入 " + cache.to_utf8_string();
        return true;
      }
      Publish(first, {}, true);
      break;
    }
    if (error->empty())
      BuildResources(version, error);
    return true;
  }

  // 两种入口都持有 workspace。显式部署无需等待防抖，也不再走另一套发布逻辑。
  void Check(const vector<string>& changed) {
    string error;
    auto version = Prepare(changed, &error);
    if (!version || Wait(0))
      return;
    struct PendingGuard {
      LiveIndexStore& store;
      LiveResourceStore& resources;
      ~PendingGuard() {
        store.DiscardPending();
        resources.DiscardPending();
      }
    } guard{index_store, resource_store};
    Checksums attempted;
    map<path, string> attempted_resources;
    pending = false;
    if (!std::atomic_load(&published)->ready && version->schemas.size() > 1) {
      if (!Bootstrap(*version, &error, attempted, attempted_resources)) {
        pending = true;
        return;
      }
    } else if (error.empty()) {
      BuildResources(*version, &error);
    } else {
      // 配置尚未通过时，旧依赖不能阻止错误发布。配置修复后重算所有绑定。
      index_store.Invalidate();
      resource_store.Invalidate();
    }
    if (!error.empty()) {
      index_store.WatchAdditional(attempted);
      resource_store.WatchAdditional(attempted_resources);
    }
    if (Wait(0))
      return;
    pending = !Changed(true, true).empty();
    if (pending)
      return;
    if (error.empty() && !Persist(*version))
      error = "无法原子写入 " + cache.to_utf8_string();
    if (!error.empty())
      index_store.DiscardPending();
    Publish(std::move(version), std::move(error));
  }

  void RefreshAfterDeployment(Deployer& deployer) {
    try {
      // 初次启动因安装信息损坏而停止时，旧版维护接口仍可修复并启动监听。
      if (!thread.joinable() && !deployer.InitializeInstallation())
        return;
      has_baseline = HasDeployedSchema(deployer);
      auto changed = Changed(true, true);
      if (roots.empty() || !changed.empty() || pending ||
          std::atomic_load(&published)->preparing ||
          !std::atomic_load(&published)->error.empty())
        Check(changed);
#ifndef RIME_NO_THREADING
      if (!thread.joinable())
        thread = std::thread([this] { Run(); });
#endif
    } catch (const std::exception& ex) {
      Publish({}, ex.what());
    }
  }

  void Run() {
    unsigned tick = 0;
    do {
      std::unique_lock<Workspace> lock(workspace, std::try_to_lock);
      if (!lock)
        continue;
      try {
        const bool initial = tick == 0 || roots.empty();
        auto changed = Changed(tick++ % 5 == 0);
        if (!initial && changed.empty() && !pending)
          continue;
        if (!initial) {
          auto before = std::atomic_load(&published);
          lock.unlock();
          if (Wait(200))
            return;
          // 让出工作区期间可能已经由显式任务完成了本次发布。
          if (!lock.try_lock() || before != std::atomic_load(&published))
            continue;
        }
        Check(changed);
      } catch (const std::exception& ex) {
        if (std::atomic_load(&published)->error != ex.what())
          Publish({}, ex.what());
      }
    } while (!Wait(300));
  }

  FallbackResourceResolver source;
  FallbackResourceResolver deployed;
  LiveIndexStore index_store;
  LiveResourceStore resource_store;
  an<ConfigData> manifest;
  string persisted_checksum;
  path cache;
  AvailableComponents components;
  ConfigCache persisted;
  map<path, FileStamp> stamps;
  size_t next_large_file = 0;
  map<string, Root> roots;
  an<Publication> published;
  std::thread thread;
  std::condition_variable wake;
  Workspace workspace;
  std::mutex mutex;
  bool stopping = false;
  bool pending = false;
  std::atomic<bool> has_baseline{false};
  string previous_schema;
};

LiveConfigScope::LiveConfigScope(ConfigVersion version)
    : version_(std::move(version)), previous_(pinned_version) {
  pinned_version = version_.get();
}

LiveConfigScope::~LiveConfigScope() {
  pinned_version = previous_;
}

bool LiveConfigScope::Active() {
  return pinned_version != nullptr;
}

bool LiveConfigScope::IsStartup() {
  return pinned_version && pinned_version->startup;
}

bool LiveConfigScope::HasPartialSchemaList() {
  return pinned_version && pinned_version->full_default;
}

static const LiveResource* PinnedResource(const string& key) {
  if (!pinned_version || !pinned_version->resources)
    return nullptr;
  const auto& entries = pinned_version->resources->entries;
  auto it = entries.find(key);
  return it == entries.end() ? nullptr : it->second.get();
}

an<Opencc> ResolveLiveOpencc(const string& name) {
  const auto* resource = PinnedResource("opencc/" + name);
  return resource ? resource->converter : nullptr;
}

path ResolveLiveGrammar(const string& language) {
  const auto* resource = PinnedResource("grammar/" + language);
  return resource ? resource->file : path();
}

an<Db> ResolveLiveStableDb(const string& name) {
  const auto* resource = PinnedResource("stabledb/" + name);
  return resource ? resource->table : nullptr;
}

bool HasLiveIndexes() {
  return pinned_version && pinned_version->indexes &&
         !pinned_version->indexes->files.empty();
}

path ResolveLiveIndex(const string& filename, const path& fallback) {
  if (HasLiveIndexes()) {
    const auto& files = pinned_version->indexes->files;
    auto file = files.find(filename);
    if (file != files.end())
      return file->second.file;
  }
  return fallback;
}

bool LiveConfigScope::HasOverrides() {
  if (HasLiveIndexes())
    return true;
  if (pinned_version)
    for (const auto& [id, image] : pinned_version->configs)
      if (image->general_override)
        return true;
  return false;
}

ConfigVersion LiveConfig::Baseline() {
  static const ConfigVersion baseline = New<LiveConfigSnapshot>();
  return baseline;
}

LiveConfig::LiveConfig(Deployer& deployer) : worker_(New<Worker>(deployer)) {}

LiveConfig::~LiveConfig() {
  worker_->Stop();
}

void LiveConfig::Workspace::lock() {
  mutex_.lock();
  ++workspace_depth;
}

bool LiveConfig::Workspace::try_lock() {
  if (!mutex_.try_lock())
    return false;
  ++workspace_depth;
  return true;
}

void LiveConfig::Workspace::unlock() {
  --workspace_depth;
  mutex_.unlock();
}

std::unique_lock<LiveConfig::Workspace> LiveConfig::LockWorkspace() {
  return std::unique_lock<Workspace>(worker_->workspace);
}

void LiveConfig::RefreshAfterDeployment(Deployer& deployer) {
  auto lock = LockWorkspace();
  worker_->RefreshAfterDeployment(deployer);
}

ConfigVersion LiveConfig::Latest() {
  auto* live = Service::instance().live_config();
  return live ? live->Current() : nullptr;
}

ConfigVersion LiveConfig::Current() const {
  return std::atomic_load(&worker_->published)->version;
}

ConfigVersion LiveConfig::InputVersion() const {
  const auto state = std::atomic_load(&worker_->published);
  return state->ready ? state->version : state->input;
}

bool LiveConfig::IsStartup(const ConfigVersion& version) {
  return version && version->startup;
}

bool LiveConfig::SameInputConfig(const ConfigVersion& before,
                                 const ConfigVersion& after,
                                 const string& schema) {
  auto defaults = after->configs.find(kDefault);
  if (defaults == after->configs.end() ||
      before->full_default !=
          (after->full_default ? after->full_default : defaults->second))
    return false;
  const auto key = schema + kSchemaSuffix;
  auto it = after->configs.find(key);
  return it != after->configs.end() && before->configs.count(key) &&
         before->configs.at(key) == it->second;
}

LiveConfig::Startup LiveConfig::startup() const {
  auto current = std::atomic_load(&worker_->published);
  if (current->ready)
    return Startup::kReady;
  return current->preparing ? Startup::kPreparing : Startup::kUnavailable;
}

bool LiveConfig::AwaitStartup(const string& config_id) const {
  // 独立配置文件与初次方案构建无关，仍由原配置组件直接读取。
  if (!config_id.empty() && config_id != kDefault &&
      !boost::ends_with(config_id, kSchemaSuffix))
    return true;
  // 保留等待对象直到调用退出，服务停止、校验失败也必须唤醒调用方。
  auto worker = worker_;
  auto current = std::atomic_load(&worker->published);
  auto complete = [&] {
    return !current->preparing ||
           (current->ready &&
            (config_id.empty() || current->version->configs.count(config_id)));
  };
  if (complete() || workspace_depth || LiveConfigScope::Active())
    return current->ready;
  std::unique_lock<std::mutex> lock(worker->mutex);
  worker->wake.wait(lock, [&] {
    current = std::atomic_load(&worker->published);
    return worker->stopping || complete();
  });
  return !worker->stopping && current->ready;
}

bool LiveConfig::HasBaseline() const {
  return worker_->has_baseline;
}

bool LiveConfig::CanSelectSchema(const string& id) const {
  return HasBaseline() || (pinned_version && pinned_version->HasEngine(id));
}

LiveConfigUpdate LiveConfig::Plan(const ConfigVersion& previous,
                                  const ConfigVersion& next,
                                  const string& schema_id) const {
  LiveConfigUpdate plan;
  plan.schema_id = schema_id;
  auto contains = [&](const ConfigVersion& version) {
    const auto& ids = version->schemas;
    return std::find(ids.begin(), ids.end(), schema_id) != ids.end();
  };
  if (!next->schemas.empty() && !contains(next) &&
      (!previous || previous->schemas.empty() || contains(previous))) {
    plan.schema_id = next->schemas.front();
    plan.rebuild = true;
  }
  auto compare = [&](const string& id, int* page_size) {
    auto item = next->configs.find(id);
    if (item == next->configs.end())
      return;
    const auto& image = item->second;
    *page_size = image->size;
    if (!previous || !previous->configs.count(id)) {
      plan.rebuild |= image->general_override;
      return;
    }
    auto& old = previous->configs.at(id);
    if (old != image && old->settings != image->settings)
      plan.rebuild = true;
  };
  if (next->resources && next->resources->ChangedFor(
                             previous ? previous->resources.get() : nullptr,
                             plan.schema_id + kSchemaSuffix))
    plan.rebuild = true;
  if (next->indexes &&
      next->indexes->ChangedFor(previous ? previous->indexes.get() : nullptr,
                                plan.schema_id + kSchemaSuffix))
    plan.rebuild = true;
  compare(kDefault, &plan.default_page_size);
  compare(plan.schema_id + kSchemaSuffix, &plan.page_size);
  return plan;
}

the<Config> LiveConfig::CreateView(const string& id) const {
  const auto latest = pinned_version ? nullptr : Current();
  const auto* version = pinned_version ? pinned_version : latest.get();
  auto entry = version->configs.find(id);
  if (entry == version->configs.end())
    return nullptr;
  auto data = New<ConfigData>();
  data->root = Clone(entry->second->tree);
  return std::make_unique<Config>(data);
}

void LiveConfig::GetStatus(RimeLiveConfigStatus* status) const {
  auto publication = std::atomic_load(&worker_->published);
  status->revision = publication->revision;
  std::strncpy(status->error, publication->error.c_str(),
               sizeof(status->error) - 1);
  status->error[sizeof(status->error) - 1] = '\0';
  if (status->data_size >= static_cast<int>(sizeof(*status) - sizeof(int))) {
    status->ready = publication->ready;
    status->preparing = publication->preparing;
  }
}

}  // namespace rime
