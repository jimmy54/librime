//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <rime/live_resource_store.h>

#include <algorithm>
#include <stdexcept>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <rime/config.h>
#include <rime/config/config_source.h>
#include <rime/config/live_config_validation.h>
#include <rime/deployer.h>
#include <rime/dict/db.h>
#include <rime/gear/grammar.h>
#include <rime/live_resource_path.h>

namespace rime {
namespace {

namespace fs = std::filesystem;

void Require(bool value, const string& message) {
  if (!value)
    throw std::runtime_error(message);
}

string MainFile(const string& key) {
  if (boost::starts_with(key, "opencc/"))
    return "config.json";
  return boost::starts_with(key, "grammar/") ? "model.gram" : "table.txt";
}

void RemoveGeneration(const path& dir) {
  std::error_code ec;
  fs::remove_all(dir, ec);
}

}  // namespace

LiveResourceStore::LiveResourceStore(const Deployer& deployer)
    : user_(fs::absolute(deployer.user_data_dir)),
      shared_(fs::absolute(deployer.shared_data_dir)),
      directory_(fs::absolute(deployer.staging_dir / ".live-resources")),
      compiler_(dynamic_cast<LiveIndexCompiler*>(
          Registry::instance().Find("live_index_compiler"))),
      opencc_(dynamic_cast<LiveOpenccLoader*>(
          Registry::instance().Find("live_opencc_loader"))),
      grammar_(Grammar::Require("grammar")
                   ? dynamic_cast<LiveGrammarValidator*>(
                         Registry::instance().Find("live_grammar_validator"))
                   : nullptr) {
  // 仅初始化线程访问注册表。后台不会打开可写数据库或调用 Grammar 工厂。
  for (const auto& [name, component] : Registry::instance().components())
    if (dynamic_cast<Db::Component*>(component))
      backends_.insert(name);
}

void LiveResourceStore::Plan(const IndexSchemas& schemas,
                             LiveResourceSet& result) {
  for (const auto& [id, schema] : schemas) {
    Config config;
    config.SetItem("/", schema.tree);
    auto bindings = ReadLiveResources(config);
    auto& dependencies = result.dependencies[id];
    auto bind = [&](const string& key) {
      dependencies.insert(key);
      result.entries.try_emplace(key);
    };
    for (const auto& name : bindings.opencc) {
      Require(opencc_ && name.find('\0') == string::npos &&
                  (path(name).is_absolute() || ValidLiveResourceName(name)),
              id + " 的 OpenCC 配置名无效 " + name);
      bind("opencc/" + name);
    }
    if (!bindings.grammar.empty() && grammar_) {
      Require(ValidLiveResourceName(bindings.grammar),
              id + " 的语言模型名无效 " + bindings.grammar);
      bind("grammar/" + bindings.grammar);
    }
    for (const auto& [backend, name] : bindings.databases) {
      Require(ValidLiveResourceName(name), id + " 的用户词库名无效 " + name);
      if (backend.empty())
        continue;
      Require(backends_.count(backend), id + " 的数据库类型未注册 " + backend);
      if (backend == "stabledb") {
        bind("stabledb/" + name);
        continue;
      }
      // 可写库只检查文件类型。不要把学习写入当成资源变更。
      const bool level = backend == "userdb" || backend == "leveldb";
      if (!level && backend != "plain_userdb" && backend != "tabledb")
        continue;
      const string file = name + (level                       ? ".userdb"
                                  : backend == "plain_userdb" ? ".userdb.txt"
                                                              : ".txt");
      const auto local = user_ / file;
      const auto target = fs::exists(local) ? local : shared_ / file;
      if (fs::exists(target) &&
          !(level ? fs::is_directory(target) : fs::is_regular_file(target))) {
        // 共享库异常时，用户目录出现同名库也会改变解析结果。
        // 只在故障期间检查路径是否存在及其类型，不读取可写库的内容。
        if (target != local)
          observed_[local] = "absent-db";
        observed_[target] = level ? "not-directory" : "not-file";
        throw std::runtime_error(id + " 用户词库路径类型错误 " + file);
      }
    }
  }
}

bool LiveResourceStore::Changed(const function<string(const path&)>& checksum) {
  // 后台持有每版的最后一份引用。即使没有新发布，也在轮询时释放已无读者的
  // 只读表和转换器，避免会话切换的首键同步销毁整张短语表。
  versions_.erase(
      std::remove_if(versions_.begin(), versions_.end(),
                     [](const auto& v) { return v.use_count() == 1; }),
      versions_.end());
  for (const auto& [file, digest] : observed_) {
    if (digest == "absent-db") {
      if (fs::exists(file))
        return true;
    } else if (digest == "not-directory" || digest == "not-file") {
      if (!fs::exists(file) ||
          (digest == "not-directory" ? fs::is_directory(file)
                                     : fs::is_regular_file(file)))
        return true;
    } else if (checksum(file) != digest) {
      return true;
    }
  }
  return false;
}

void LiveResourceStore::Load(LiveResource& resource, const string& key) {
  if (boost::starts_with(key, "opencc/")) {
    // 某些平台只提供 OpenCC 的内置搜索路径，没有可枚举的系统目录。
    resource.converter = opencc_->Load(
        resource.file.empty() ? path(key.substr(7)) : resource.file);
    Require(bool(resource.converter), "无法加载 OpenCC 配置 " + key);
  } else if (boost::starts_with(key, "grammar/")) {
    Require(grammar_->Validate(resource.file),
            "语言模型损坏或格式不支持 " + key);
  } else {
    if (compiler_)
      resource.table = compiler_->LoadStableTable(resource.file, key.substr(9));
    Require(bool(resource.table), "只读词库格式错误 " + key);
  }
}

an<const LiveResource> LiveResourceStore::PrepareOne(
    const string& key,
    an<const LiveResource> old) {
  auto resource = New<LiveResource>();
  auto track = [&](const path& file) -> const string& {
    auto [it, added] = observed_.try_emplace(file);
    if (added)
      it->second = ConfigSourceChecksum(file);
    resource->inputs.emplace(file, it->second);
    Require(!it->second.empty(), "无法读取 " + file.to_utf8_string());
    return it->second;
  };
  const bool conversion = boost::starts_with(key, "opencc/");
  const string name = key.substr(key.find('/') + 1);
  path relative =
      conversion ? path("opencc") / name
                 : path(name + (boost::starts_with(key, "grammar/") ? ".gram"
                                                                    : ".txt"));
  path source = user_ / relative;
  if (track(source) == "missing" && !relative.is_absolute())
    source = shared_ / relative;
#ifdef RIME_OPENCC_DICT_DIR
  if (conversion && track(source) == "missing" && !relative.is_absolute())
    source = path(RIME_OPENCC_DICT_DIR) / name;
#endif
  const auto& digest = track(source);
  if (digest == "missing") {
    Require(conversion && !relative.is_absolute(), "缺少资源 " + key);
    if (old && old->file.empty())
      return old;
    Load(*resource, key);
    return resource;
  }
  const auto main = MainFile(key);
  if (old && !old->file.empty()) {
    if (!conversion && old->files.at(main) == digest) {
      return old;
    }
    // 只有主配置、遮蔽关系及每一份词典输入都相同时才复用转换器。
    if (conversion && old->inputs.count(source) &&
        old->inputs.at(source) == digest) {
      // 旧词典可能已被遮蔽或废弃。仅在复用时登记旧依赖，否则以新 JSON
      // 实际解析到的路径为准，不让已不可读的旧词典阻止新版本发布。
      bool same = true;
      for (const auto& [file, previous] : old->inputs) {
        auto it = observed_.find(file);
        if ((it == observed_.end() ? ConfigSourceChecksum(file) : it->second) !=
            previous) {
          same = false;
          break;
        }
      }
      if (same) {
        observed_.insert(old->inputs.begin(), old->inputs.end());
        return old;
      }
    }
  }

  // 未写入清单的目录不可见。异常、过期或取消时删除整批未发布的目录。
  const path dir =
      directory_ / boost::uuids::to_string(boost::uuids::random_generator()());
  Require(fs::create_directories(dir), "无法创建只读资源目录");
  pending_.push_back(dir);
  resource->file = dir / main;
  map<path, path> captured;
  auto capture = [&](const path& input) -> path {
    const auto& expected = track(input);
    if (expected == "missing")
      return {};
    if (auto it = captured.find(input); it != captured.end())
      return it->second;
    const string filename = conversion ? std::to_string(captured.size()) +
                                             input.extension().to_utf8_string()
                                       : main;
    const path copy = dir / filename;
    fs::copy_file(input, copy);
    Require(ConfigSourceChecksum(copy) == expected,
            "复制期间资源发生变化 " + key);
    resource->files[filename] = expected;
    captured.emplace(input, copy);
    return copy;
  };
  if (conversion) {
    resource->converter = opencc_->Prepare(source, resource->file, capture);
    Require(bool(resource->converter), "无法加载 OpenCC 配置 " + name);
    resource->files[main] = ConfigSourceChecksum(resource->file);
  } else {
    capture(source);
    Load(*resource, key);
  }
  // 重启后的第一轮重新发现 JSON 引用。内容相同则继续引用清单中的目录。
  if (old && old->files == resource->files) {
    resource->file = old->file;
    resource->converter = old->converter;
    RemoveGeneration(dir);
    pending_.pop_back();
    return resource;
  }
  for (const auto& [file, sum] : resource->files)
    Require(!sum.empty() && sum != "missing" && SyncLivePath(dir / file),
            "无法刷新资源 " + key);
  Require(SyncLivePath(dir, true) && SyncLivePath(directory_, true),
          "无法封存资源目录 " + key);
  return resource;
}

ResourceVersion LiveResourceStore::Prepare(const IndexSchemas& schemas,
                                           const ResourceVersion& previous) {
  observed_.clear();
  auto result = New<LiveResourceSet>();
  Plan(schemas, *result);
  for (auto& [key, resource] : result->entries) {
    auto old = previous && previous->entries.count(key)
                   ? previous->entries.at(key)
                   : nullptr;
    try {
      resource = PrepareOne(key, old);
    } catch (const std::exception& ex) {
      throw std::runtime_error(key + " " + ex.what());
    }
  }
  versions_.push_back(result);
  return result;
}

bool LiveResourceSet::ChangedFor(const LiveResourceSet* previous,
                                 const string& schema) const {
  auto it = dependencies.find(schema);
  if (it == dependencies.end())
    return false;
  for (const auto& key : it->second)
    if (!previous || !previous->entries.count(key) ||
        previous->entries.at(key)->file != entries.at(key)->file)
      return true;
  return false;
}

an<ConfigMap> LiveResourceSet::Manifest() const {
  if (entries.empty())
    return nullptr;
  auto resources = New<ConfigMap>();
  for (const auto& [key, resource] : entries) {
    auto row = New<ConfigMap>();
    auto location =
        resource->file.empty()
            ? "library"
            : path(resource->file.parent_path()).filename().to_utf8_string();
    row->Set("generation", New<ConfigValue>(location));
    auto files = New<ConfigMap>();
    for (const auto& [name, digest] : resource->files)
      files->Set(name, New<ConfigValue>(digest));
    row->Set("files", files);
    resources->Set(key, row);
  }
  return resources;
}

ResourceVersion LiveResourceStore::Restore(const IndexSchemas& schemas,
                                           const an<ConfigMap>& manifest) {
  auto result = New<LiveResourceSet>();
  Plan(schemas, *result);
  Require(manifest && result->entries.size() ==
                          static_cast<size_t>(std::distance(manifest->begin(),
                                                            manifest->end())),
          "资源清单与当前组件不匹配");
  for (auto& [key, entry] : result->entries) {
    auto row = As<ConfigMap>(manifest->Get(key));
    auto generation = row ? row->GetValue("generation") : nullptr;
    auto files = row ? As<ConfigMap>(row->Get("files")) : nullptr;
    Require(generation && files, "资源清单不完整 " + key);
    auto resource = New<LiveResource>();
    if (generation->str() == "library") {
      Require(boost::starts_with(key, "opencc/") &&
                  ValidLiveResourceName(key.substr(7)) && files->empty(),
              "系统资源引用无效 " + key);
    } else {
      Require(IsLiveGeneration(generation->str()), "非法资源版本路径");
      const path dir = directory_ / generation->str();
      for (const auto& [name, value] : *files) {
        auto digest = As<ConfigValue>(value);
        Require(ValidLiveResourceName(name) && !path(name).has_parent_path() &&
                    digest && !digest->empty() && digest->str() != "missing" &&
                    ConfigSourceChecksum(dir / name) == digest->str(),
                "资源副本损坏 " + key + "/" + name);
        resource->files.emplace(name, digest->str());
      }
      const auto main = MainFile(key);
      Require(resource->files.count(main), "缺少资源主文件 " + key);
      resource->file = dir / main;
    }
    Load(*resource, key);
    entry = std::move(resource);
  }
  versions_.push_back(result);
  return result;
}

void LiveResourceStore::DiscardPending() {
  for (const auto& dir : pending_)
    RemoveGeneration(dir);
  pending_.clear();
}

void LiveResourceStore::Collect(const ResourceVersion& previous) {
  pending_.clear();
  set<path> kept;
  auto keep = [&](const ResourceVersion& version) {
    if (version)
      for (const auto& [key, resource] : version->entries)
        if (!resource->file.empty())
          kept.insert(resource->file.parent_path());
  };
  keep(previous);
  for (const auto& version : versions_)
    keep(version);
  std::error_code ec;
  for (fs::directory_iterator it(directory_, ec), end; !ec && it != end;
       it.increment(ec)) {
    const path dir = it->path();
    if (!kept.count(dir) && IsLiveGeneration(dir.filename().to_utf8_string()) &&
        fs::is_directory(it->symlink_status(ec)) && !ec)
      RemoveGeneration(dir);
  }
}

}  // namespace rime
