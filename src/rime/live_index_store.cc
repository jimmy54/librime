//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <rime/live_index_store.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>

#include <boost/algorithm/string.hpp>
#include <boost/crc.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <rime/config.h>
#include <rime/config/config_source.h>
#include <rime/config/live_config_validation.h>
#include <rime/deployer.h>
#include <rime/live_resource_path.h>

namespace rime {
namespace {

namespace fs = std::filesystem;
using Digests = map<string, string>;
using Checksum = boost::crc_32_type;

void Require(bool valid, const string& reason) {
  if (!valid)
    throw std::runtime_error(reason);
}

string Digest(const string& text) {
  Checksum crc(0);
  crc.process_bytes(text.data(), text.size());
  return std::to_string(crc.checksum());
}

void Append(string* text, const string& part) {
  *text += std::to_string(part.size()) + ":" + part;
}

string Value(ConfigMap& map, const string& key) {
  auto value = map.GetValue(key);
  Require(value && !value->empty(), "清单缺少 " + key);
  return value->str();
}

struct Spelling {
  string owner;
  string key;
  bool matches_deployed = true;
  an<ConfigItem> schema;
};

struct Group {
  set<string> packs;
  map<string, Spelling> prisms;
};

using Groups = map<string, Group>;

// 只把主翻译器所属方案视为拼写规则的定义者。次翻译器和反查可以
// 引用相同的 Prism，但不能把引用方的拼写规则套到被引用的词典上。
Groups Plan(const IndexSchemas& schemas, LiveIndexSet* result) {
  Groups groups;
  map<string, string> owners;
  string recipe;
  auto claim = [&](const string& file, const string& owner) {
    auto [it, added] = owners.emplace(file, owner);
    Require(added || it->second == owner,
            file + " 的词典绑定冲突 " + it->second + " / " + owner);
  };
  for (const auto& [id, item] : schemas) {
    Config config;
    config.SetItem("/", item.tree);
    auto spelling = LiveSpellingKey(config);
    Append(&recipe, id);
    Append(&recipe, spelling);
    Append(&recipe, item.baseline_spelling);
    for (const auto& binding : LiveDictionaryBindings(config, true)) {
      const auto& name = binding.dictionary;
      Require(ValidLiveResourceName(name), id + " 词典名无效 " + name);
      Append(&recipe, binding.name_space);
      Append(&recipe, name);
      Append(&recipe, binding.prism);
      auto& group = groups[name];
      auto& files = result->dependencies[id];
      claim(name + ".table.bin", name);
      files.insert(name + ".reverse.bin");
      if (binding.prism.empty())
        continue;
      const auto& prism = binding.prism;
      Require(ValidLiveResourceName(prism), id + " 拼写索引名无效 " + prism);
      claim(prism + ".prism.bin", name);
      files.insert(name + ".table.bin");
      files.insert(prism + ".prism.bin");
      auto& rules = group.prisms[prism];
      if (binding.primary) {
        Require(rules.owner.empty() || rules.key == spelling,
                prism + ".prism.bin 拼写规则冲突 " + rules.owner + " / " + id);
        rules.owner = id;
        rules.key = spelling;
        rules.schema = item.tree;
        rules.matches_deployed &= spelling == item.baseline_spelling;
      }
      for (const auto& pack : binding.packs) {
        Require(ValidLiveResourceName(pack), id + " 词典包名无效 " + pack);
        claim(pack + ".table.bin", "pack:" + name);
        Append(&recipe, pack);
        group.packs.insert(pack);
        files.insert(pack + ".table.bin");
      }
    }
  }
  result->recipe = std::move(recipe);
  return groups;
}

struct Workspace {
  explicit Workspace(const path& parent)
      : id(boost::uuids::to_string(boost::uuids::random_generator()())),
        temp(parent / ("tmp-" + id)),
        output(temp / "out"),
        source(temp / "src"),
        final(parent / id) {}
  ~Workspace() {
    std::error_code ec;
    if (created)
      fs::remove_all(temp, ec);
  }
  void Start() {
    if (created)
      return;
    Require(fs::create_directories(temp), "无法创建索引临时目录");
    created = true;
    fs::create_directory(output);
    fs::create_directory(source);
  }
  string id;
  path temp, output, source, final;
  bool created = false;
};

struct Sources {
  vector<string> files;
  uint32_t checksum = 0;
};

// 从实际词典文件头收集有序输入。CRC 的顺序和初值与 DictCompiler 一致。
class Inputs {
 public:
  Inputs(ResourceResolver& source,
         ResourceResolver& binary,
         Digests& observed,
         const Digests& previous)
      : source_(source),
        binary_(binary),
        observed_(observed),
        previous_(previous) {}

  string Track(const string& name, bool binary = false) {
    string key = (binary ? "b/" : "s/") + name;
    auto [it, added] = observed_.try_emplace(key);
    if (added)
      it->second =
          ConfigSourceChecksum((binary ? binary_ : source_).ResolvePath(name));
    Require(!it->second.empty(), "无法读取 " + name);
    return it->second;
  }

  Sources Read(const string& name, uint32_t initial = 0) {
    Sources result;
    string main = name + ".dict.yaml";
    const auto digest = Track(main);
    if (digest == "missing") {
      auto old = previous_.find("s/" + main);
      Require(old == previous_.end() || old->second == "missing",
              "已使用的词典源文件丢失 " + main);
      return result;
    }
    std::ifstream in(source_.ResolvePath(main).c_str());
    std::stringstream header;
    string line;
    while (std::getline(in, line)) {
      boost::trim_right(line);
      header << line << '\n';
      if (line == "...")
        break;
    }
    Config settings;
    string declared;
    Require(line == "..." && settings.LoadFromStream(header) &&
                settings.GetString("name", &declared) && declared == name &&
                settings.GetValue("version"),
            "无效词典头 " + main);
    result.files.push_back(main);
    if (!settings.IsNull("import_tables")) {
      auto tables = settings.GetList("import_tables");
      Require(bool(tables), main + " 的 import_tables 应为列表");
      for (const auto& item : *tables) {
        auto table = As<ConfigValue>(item);
        Require(table && ValidLiveResourceName(table->str()) &&
                    table->str() != name,
                main + " 的 import_tables 无效");
        result.files.push_back(table->str() + ".dict.yaml");
      }
    }
    bool preset = false;
    settings.GetBool("use_preset_vocabulary", &preset);
    string vocabulary;
    if (settings.GetString("vocabulary", &vocabulary) || preset) {
      if (vocabulary.empty())
        vocabulary = "essay";
      Require(ValidLiveResourceName(vocabulary), main + " 的预设词汇名称无效");
      result.files.push_back(vocabulary + ".txt");
    }
    Checksum crc(initial);
    for (const auto& file : result.files) {
      Require(Track(file) != "missing", "缺少词典输入 " + file);
      std::ifstream bytes(source_.ResolvePath(file).c_str(), std::ios::binary);
      std::array<char, 65536> buf;
      while (bytes) {
        bytes.read(buf.data(), buf.size());
        crc.process_bytes(buf.data(), static_cast<size_t>(bytes.gcount()));
      }
      Require(bytes.eof() && !bytes.bad(), "读取词典失败 " + file);
    }
    result.checksum = crc.checksum();
    return result;
  }

  void Snapshot(const Sources& sources, const path& dir) {
    for (const auto& file : sources.files) {
      const path copy = dir / file;
      if (!fs::exists(copy)) {
        fs::create_directories(copy.parent_path());
        fs::copy_file(source_.ResolvePath(file), copy);
      }
      Require(ConfigSourceChecksum(copy) == Track(file),
              "编译期间词典输入发生变化 " + file);
    }
  }

 private:
  ResourceResolver& source_;
  ResourceResolver& binary_;
  Digests& observed_;
  const Digests& previous_;
};

bool Inspect(LiveIndexCompiler& compiler, IndexFile* file) {
  return compiler.Inspect(file->file, &file->dict_checksum, &file->syllables);
}

void Verify(const Groups& groups,
            const LiveIndexSet& version,
            LiveIndexCompiler& compiler) {
  for (const auto& [dict, group] : groups) {
    const auto& table = version.files.at(dict + ".table.bin");
    const auto& reverse = version.files.at(dict + ".reverse.bin");
    Require(table.syllables && table.dict_checksum == reverse.dict_checksum,
            dict + " 反查库与主词典不一致");
    for (const auto& [prism, rules] : group.prisms) {
      const auto& spelling = version.files.at(prism + ".prism.bin");
      Require(table.dict_checksum == spelling.dict_checksum &&
                  table.syllables == spelling.syllables,
              prism + ".prism.bin 与词典不匹配 " + dict);
    }
    for (const auto& pack : group.packs) {
      const auto& extra = version.files.at(pack + ".table.bin");
      Require(table.syllables == extra.syllables &&
                  compiler.SameSyllabary(table.file, extra.file),
              pack + " 与主词典的音节编号不一致");
    }
  }
}

}  // namespace

string LiveSpellingKey(Config& config) {
  string key = "prism-1";
  string dictionary;
  config.GetString("translator/dictionary", &dictionary);
  string prism = dictionary;
  config.GetString("translator/prism", &prism);
  Append(&key, dictionary);
  Append(&key, prism);
  if (auto list = config.GetList("speller/algebra")) {
    for (const auto& item : *list) {
      auto rule = As<ConfigValue>(item);
      Require(bool(rule), "speller/algebra 规则无效");
      Append(&key, rule->str());
    }
  }
  return Digest(key);
}

bool LiveIndexSet::ChangedFor(const LiveIndexSet* previous,
                              const string& schema) const {
  auto deps = dependencies.find(schema);
  if (deps == dependencies.end())
    return false;
  for (const auto& name : deps->second) {
    if (!previous || !previous->files.count(name) ||
        previous->files.at(name).digest != files.at(name).digest)
      return true;
  }
  return false;
}

LiveIndexStore::LiveIndexStore(const Deployer& deployer)
    : directory_(deployer.staging_dir / ".live-index"),
      source_({"index_source", "", ""}),
      binary_({"binary", "", ""}),
      compiler_(dynamic_cast<LiveIndexCompiler*>(
          Registry::instance().Find("live_index_compiler"))) {
  source_.set_root_path(deployer.user_data_dir);
  source_.set_fallback_root_path(deployer.shared_data_dir);
  binary_.set_root_path(deployer.staging_dir);
  binary_.set_fallback_root_path(deployer.prebuilt_data_dir);
  // 同一 staging 目录只有持锁进程能恢复、发布和回收动态版本。
  fs::create_directories(directory_);
  const path lock = directory_ / ".writer";
  Require(bool(std::ofstream(lock.c_str(), std::ios::app)),
          "无法创建动态工作区锁");
  writer_ = boost::interprocess::file_lock(lock.c_str());
  Require(writer_.try_lock(), "已有进程正在使用动态工作区");
}

void LiveIndexStore::Invalidate() {
  observed_.clear();
  prepared_.reset();
}

void LiveIndexStore::DiscardPending() {
  if (!pending_.empty()) {
    std::error_code ec;
    fs::remove_all(pending_, ec);
    pending_.clear();
  }
}

bool LiveIndexStore::Changed(const function<string(const path&)>& checksum) {
  for (const auto& [key, expected] : observed_) {
    auto& resolver = key.front() == 'b' ? binary_ : source_;
    if (checksum(resolver.ResolvePath(key.substr(2))) != expected) {
      prepared_.reset();
      return true;
    }
  }
  return false;
}

IndexVersion LiveIndexStore::Prepare(const IndexSchemas& schemas,
                                     const IndexVersion& previous,
                                     bool without_baseline,
                                     const function<bool()>& cancelled) {
  if (!compiler_)
    return nullptr;
  auto result = New<LiveIndexSet>();
  Groups groups;
  try {
    groups = Plan(schemas, result.get());
  } catch (...) {
    Invalidate();
    throw;
  }
  if (previous && previous == prepared_.lock() &&
      previous->recipe == result->recipe)
    return previous;
  prepared_.reset();
  const Digests empty;
  // 离线移除所有词典源后允许仅用预编译文件重新启动。在线丢失源文件则等待修复。
  const bool first = first_check_;
  first_check_ = false;
  observed_.clear();
  Inputs inputs(source_, binary_, observed_,
                previous && !first ? previous->inputs : empty);
  Workspace work(directory_);
  auto& files = result->files;
  for (const auto& [name, group] : groups) {
    Require(!cancelled(), "动态索引编译取消");
    const auto source = inputs.Read(name);
    const bool prebuilt = source.files.empty();
    const string table = name + ".table.bin";
    const string reverse = name + ".reverse.bin";
    const string table_key =
        "table-1:" + name + ":" +
        (prebuilt ? "prebuilt" : std::to_string(source.checksum));
    LiveIndexJob job;
    job.dictionary = name;
    job.source_dir = work.source;
    job.output_dir = work.output;
    job.cancelled = cancelled;
    map<string, pair<string, uint32_t>> targets;

    // 先尝试复用已封存的同一文件。外部新文件先独立复制再映射，
    // 不持有可被部署工具或编辑器截断的文件映射。
    auto reuse = [&](const string& file, const string& key,
                     std::optional<uint32_t> expected, bool allow_baseline) {
      const string digest = inputs.Track(file, true);
      const string input = "b/" + file;
      if (previous && previous->inputs.count(input)) {
        const auto& old = previous->inputs.at(input);
        if (old == digest && previous->files.count(file)) {
          const auto& existing = previous->files.at(file);
          if (existing.key == key &&
              (!expected || existing.dict_checksum == *expected)) {
            files[file] = existing;
            return true;
          }
          // 词典输入变化时，原部署文件仍是旧摘要，无需先复制整个旧码表。
          if (expected && existing.digest == digest &&
              existing.dict_checksum != *expected)
            return false;
        }
        Require(old == "missing" || digest != "missing",
                "缺少已部署的索引 " + file);
      }
      if (!allow_baseline || digest == "missing")
        return false;
      work.Start();
      IndexFile copy{work.output / file, digest, key};
      fs::create_directories(copy.file.parent_path());
      fs::copy_file(binary_.ResolvePath(file), copy.file);
      Require(ConfigSourceChecksum(copy.file) == digest,
              "复制期间二进制索引已变化 " + file);
      // 残留的部署文件不应妨碍纯源首次构建。只删除私有副本。
      const bool valid = Inspect(*compiler_, &copy);
      const bool can_rebuild =
          without_baseline &&
          (file == reverse ? !prebuilt : expected.has_value());
      Require(valid || can_rebuild, "二进制索引损坏 " + file);
      if (!valid || (expected && copy.dict_checksum != *expected)) {
        fs::remove(copy.file);
        return false;
      }
      files[file] = std::move(copy);
      return true;
    };

    if (!reuse(
            table, table_key,
            prebuilt ? std::nullopt : std::optional<uint32_t>(source.checksum),
            true)) {
      Require(!prebuilt, "缺少主表 " + table);
      job.rebuild_table = true;
    }
    const uint32_t checksum =
        prebuilt ? files.at(table).dict_checksum : source.checksum;
    const string family = name + ":" + std::to_string(checksum);
    if (!reuse(reverse, "reverse-1:" + family, checksum, !job.rebuild_table)) {
      Require(!prebuilt, "缺少或不匹配的反查库 " + reverse);
      job.rebuild_table = true;
    }
    if (job.rebuild_table) {
      work.Start();
      inputs.Snapshot(source, work.source);
      targets[table] = {table_key, checksum};
      targets[reverse] = {"reverse-1:" + family, checksum};
    }
    for (const auto& [prism, rules] : group.prisms) {
      const string file = prism + ".prism.bin";
      const string key = "prism-1:" + family + ":" + rules.key;
      const bool stale_baseline =
          previous && previous->files.count(file) &&
          previous->files.at(file).key != key &&
          previous->files.at(file).dict_checksum == checksum &&
          previous->inputs.count("b/" + file) &&
          previous->inputs.at("b/" + file) == inputs.Track(file, true);
      const bool baseline = rules.matches_deployed && !stale_baseline;
      if (reuse(file, key, checksum, baseline && !job.rebuild_table))
        continue;
      // 无源工作区更新已有二进制时必须等待完整的一组，不能临时合成缺失的一半。
      if (prebuilt && baseline && inputs.Track(file, true) != "missing")
        throw std::runtime_error("等待匹配的拼写索引 " + file);
      work.Start();
      if (rules.schema) {
        Config schema;
        schema.SetItem("/", rules.schema);
        const path definition = work.temp / "schemas" / (prism + ".yaml");
        fs::create_directories(definition.parent_path());
        Require(schema.SaveToFile(definition), "无法保存拼写规则 " + prism);
        job.prisms[prism] = definition;
      } else {
        job.prisms[prism] = path();
      }
      job.rebuild_prisms.insert(prism);
      targets[file] = {key, checksum};
    }
    for (const auto& pack : group.packs) {
      const auto extra = inputs.Read(pack, checksum);
      const string file = pack + ".table.bin";
      const bool compiled = extra.files.empty();
      const string key =
          "pack-1:" + family + ":" +
          (compiled ? "prebuilt" : std::to_string(extra.checksum));
      if (reuse(
              file, key,
              compiled ? std::nullopt : std::optional<uint32_t>(extra.checksum),
              true))
        continue;
      Require(!compiled, "缺少扩展词典 " + pack);
      work.Start();
      inputs.Snapshot(extra, work.source);
      job.packs.push_back(pack);
      job.rebuild_packs.insert(pack);
      targets[file] = {key, extra.checksum};
    }
    if (targets.empty())
      continue;
    // 只重建拼写或扩展包时，给编译器一份独立主表，绝不把已发布路径交给写入端。
    const path temp_table = work.output / table;
    const bool borrow =
        !job.rebuild_table && files.at(table).file != temp_table;
    if (borrow) {
      fs::create_directories(temp_table.parent_path());
      fs::copy_file(files.at(table).file, temp_table);
    }
    for (const auto& [file, target] : targets)
      fs::create_directories((work.output / file).parent_path());
    string error;
    if (!compiler_->Compile(job, &error))
      throw std::runtime_error(error.empty() ? name + " 编译失败" : error);
    if (borrow)
      fs::remove(temp_table);
    for (const auto& [file, target] : targets) {
      IndexFile built{work.output / file, {}, target.first};
      built.digest = ConfigSourceChecksum(built.file);
      Require(!built.digest.empty() && built.digest != "missing" &&
                  Inspect(*compiler_, &built) &&
                  built.dict_checksum == target.second,
              "新索引不完整或源已变化 " + file);
      files[file] = std::move(built);
    }
  }
  Verify(groups, *result, *compiler_);
  if (work.created) {
    set<path> parents;
    for (const auto& [name, file] : files) {
      if (file.file != work.output / name)
        continue;
      Require(SyncLivePath(file.file), "无法刷新索引 " + name);
      for (path dir = file.file.parent_path(); dir != work.temp;
           dir = dir.parent_path())
        parents.insert(dir);
    }
    for (auto it = parents.rbegin(); it != parents.rend(); ++it)
      Require(SyncLivePath(*it, true), "无法刷新索引目录");
    fs::rename(work.output, work.final);
    pending_ = work.final;
    Require(SyncLivePath(directory_, true), "无法封存索引目录");
    for (auto& [name, file] : files)
      if (file.file == work.output / name)
        file.file = work.final / name;
  }
  result->inputs = observed_;
  prepared_ = result;
  readers_.push_back(result);
  return result;
}

an<ConfigMap> LiveIndexSet::Manifest() const {
  auto manifest = New<ConfigMap>();
  auto entries = New<ConfigMap>();
  for (const auto& [name, file] : files) {
    auto row = New<ConfigMap>();
    path generation = file.file;
    for (const auto& part : path(name))
      generation = generation.parent_path();
    row->Set("path", New<ConfigValue>(generation.filename().to_utf8_string() +
                                      "/" + name));
    row->Set("digest", New<ConfigValue>(file.digest));
    row->Set("key", New<ConfigValue>(file.key));
    entries->Set(name, row);
  }
  manifest->Set("files", entries);
  auto inputs_map = New<ConfigMap>();
  for (const auto& [name, digest] : inputs)
    inputs_map->Set(name, New<ConfigValue>(digest));
  manifest->Set("inputs", inputs_map);
  manifest->Set("recipe", New<ConfigValue>(Digest(recipe)));
  return manifest;
}

IndexVersion LiveIndexStore::Restore(const IndexSchemas& schemas,
                                     const an<ConfigMap>& manifest) {
  Require(compiler_ && manifest, "未装载索引编译器");
  auto version = New<LiveIndexSet>();
  auto groups = Plan(schemas, version.get());
  Require(Value(*manifest, "recipe") == Digest(version->recipe),
          "索引清单与方案不匹配");
  auto files = As<ConfigMap>(manifest->Get("files"));
  auto inputs = As<ConfigMap>(manifest->Get("inputs"));
  Require(files && inputs, "缺少索引清单");
  for (const auto& [key, value] : *inputs) {
    Require((boost::starts_with(key, "s/") || boost::starts_with(key, "b/")) &&
                ValidLiveResourceName(key.substr(2)),
            "非法输入路径");
    version->inputs[key] = Value(*inputs, key);
  }
  for (const auto& [name, value] : *files) {
    auto row = As<ConfigMap>(value);
    Require(row && ValidLiveResourceName(name), "非法索引名 " + name);
    const string location = Value(*row, "path");
    Require(IsLiveGeneration(location.substr(0, location.find('/'))) &&
                location.substr(36) == "/" + name,
            "非法索引路径");
    IndexFile file{directory_ / location, Value(*row, "digest"),
                   Value(*row, "key")};
    Require(ConfigSourceChecksum(file.file) == file.digest &&
                Inspect(*compiler_, &file),
            "已发布的索引损坏 " + name);
    version->files[name] = std::move(file);
  }
  Verify(groups, *version, *compiler_);
  readers_.push_back(version);
  return version;
}

void LiveIndexStore::Collect(const IndexVersion& current,
                             const IndexVersion& previous) {
  pending_.clear();
  if (!current)
    return;
  // 工作线程回收，最后一个会话释放快照时不在输入线程上删文件。
  set<path> kept;
  auto keep = [&](const IndexVersion& version) {
    if (version)
      for (const auto& [name, file] : version->files) {
        auto relative = file.file.lexically_relative(directory_);
        if (!relative.empty())
          kept.insert(*relative.begin());
      }
  };
  keep(current);
  keep(previous);
  for (auto it = readers_.begin(); it != readers_.end();) {
    if (auto version = it->lock()) {
      keep(version);
      ++it;
    } else {
      it = readers_.erase(it);
    }
  }
  std::error_code ec;
  for (fs::directory_iterator it(directory_, ec), end; !ec && it != end;
       it.increment(ec)) {
    const path name = it->path().filename();
    if (kept.count(name) || !fs::is_directory(it->symlink_status(ec)) || ec)
      continue;
    const string id = name.to_utf8_string();
    if (IsLiveGeneration(id) ||
        (boost::starts_with(id, "tmp-") && IsLiveGeneration(id.substr(4)))) {
      std::error_code ignored;
      fs::remove_all(it->path(), ignored);
    }
  }
}

}  // namespace rime
