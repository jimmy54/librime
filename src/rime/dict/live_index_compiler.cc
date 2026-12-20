//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <algorithm>
#include <fstream>
#include <stdexcept>

#include <boost/algorithm/string/predicate.hpp>

#include <rime/algo/utilities.h>
#include <rime/dict/dict_compiler.h>
#include <rime/dict/dict_settings.h>
#include <rime/dict/entry_collector.h>
#include <rime/dict/prism.h>
#include <rime/dict/reverse_lookup_dictionary.h>
#include <rime/dict/table.h>
#include <rime/dict/table_db.h>
#include <rime/live_index.h>
#include <rime/resource.h>

namespace rime {
namespace {

void CheckCancelled(const LiveIndexJob& job) {
  if (job.cancelled && job.cancelled())
    throw std::runtime_error("动态词典编译已取消");
}

// 编译器只打开工作区提供的私有副本，子目录名也属于资源标识。
void CheckName(const string& name) {
  path relative(name);
  if (name.empty() || relative.has_root_path() ||
      name.find('\\') != string::npos || name.find(':') != string::npos ||
      name.find('\0') != string::npos)
    throw std::runtime_error("词典资源名称无效 " + name);
  for (const auto& part : relative)
    if (part.empty() || part == "." || part == "..")
      throw std::runtime_error("词典资源名称无效 " + name);
}

void AddFile(ChecksumComputer& checksum, const path& file) {
  if (!checksum.TryProcessFile(file))
    throw std::runtime_error("无法读取词典编译输入 " + file.to_utf8_string());
}

}  // namespace

// 不经过在线词典工厂，避免复用或关闭已有会话的映射。
DictCompiler::DictCompiler(const LiveIndexJob& job)
    : dict_name_(job.dictionary),
      packs_(job.packs),
      source_resolver_(std::make_unique<ResourceResolver>(
          ResourceType{"source_file", "", ""})),
      target_resolver_(std::make_unique<ResourceResolver>(
          ResourceType{"target_file", "", ""})) {
  source_resolver_->set_root_path(job.source_dir);
  target_resolver_->set_root_path(job.output_dir);
  auto add_table = [&](const string& name) {
    CheckName(name);
    tables_.push_back(
        New<Table>(target_resolver_->ResolvePath(name + ".table.bin")));
  };
  add_table(dict_name_);
  for (const auto& name : packs_)
    add_table(name);
}

class IsolatedIndexCompiler final : public LiveIndexCompiler {
 public:
  bool Compile(const LiveIndexJob& job, string* error) override {
    if (error)
      error->clear();
    try {
      Build(job);
      return true;
    } catch (const std::exception& ex) {
      if (error)
        *error = job.dictionary + " " + ex.what();
      return false;
    }
  }

  bool Inspect(const path& file,
               uint32_t* dict_checksum,
               size_t* syllables) override {
    try {
      const auto name = file.to_utf8_string();
      uint32_t checksum;
      size_t count = 0;
      if (boost::ends_with(name, ".table.bin")) {
        Table table(file);
        if (!table.Load() || !table.Validate() || !table.num_syllables() ||
            !table.metadata()->num_entries)
          return false;
        checksum = table.dict_file_checksum();
        count = table.num_syllables();
      } else if (boost::ends_with(name, ".prism.bin")) {
        Prism prism(file);
        if (!prism.Load() || !prism.Validate() || !prism.num_syllables())
          return false;
        checksum = prism.dict_file_checksum();
        count = prism.num_syllables();
      } else if (boost::ends_with(name, ".reverse.bin")) {
        ReverseDb reverse(file);
        if (!reverse.Load() || !reverse.Validate())
          return false;
        checksum = reverse.dict_file_checksum();
      } else {
        return false;
      }
      if (dict_checksum)
        *dict_checksum = checksum;
      if (syllables)
        *syllables = count;
      return true;
    } catch (const std::exception& ex) {
      LOG(ERROR) << "动态索引校验失败 " << file << " " << ex.what();
      return false;
    }
  }

  an<Db> LoadStableTable(const path& file, const string& name) override {
    // 仅在私有副本上建表，严格解析成功后才把只读对象交给会话。
    auto table = New<StableDb>(file, name);
    return table->OpenForLiveConfig() ? table : nullptr;
  }

  bool SameSyllabary(const path& primary, const path& pack) override {
    try {
      Table a(primary), b(pack);
      if (!a.Load() || !b.Load() || !a.num_syllables() ||
          a.num_syllables() != b.num_syllables())
        return false;
      for (uint32_t i = 0; i < a.num_syllables(); ++i) {
        const auto text = a.GetSyllableById(i);
        if (text.empty() || text != b.GetSyllableById(i))
          return false;
      }
      return true;
    } catch (const std::exception& ex) {
      LOG(ERROR) << "扩展词典音节校验失败 " << pack << " " << ex.what();
      return false;
    }
  }

 private:
  // 与显式编译的校验顺序一致。扩展表以主词典校验值为种子。
  static uint32_t BuildTable(DictCompiler& compiler,
                             const LiveIndexJob& job,
                             size_t index,
                             EntryCollector& collector,
                             uint32_t seed) {
    const auto& name = index == 0 ? job.dictionary : job.packs[index - 1];
    auto& source = *compiler.source_resolver_;
    DictSettings settings;
    std::ifstream in(source.ResolvePath(name + ".dict.yaml").c_str());
    if (!settings.LoadDictHeader(in) || settings.dict_name() != name ||
        settings.dict_version().empty())
      throw std::runtime_error("词典头部无效 " + name);
    if (auto rules = settings.GetList("encoder/rules")) {
      for (const auto& item : *rules) {
        auto rule = As<ConfigMap>(item);
        if (!rule || !rule->GetValue("formula"))
          throw std::runtime_error("造词规则无效 " + name);
      }
    }
    vector<path> files;
    ChecksumComputer checksum(seed);
    auto tables = settings.GetTables();
    for (const auto& item : *tables) {
      CheckCancelled(job);
      const auto& table = As<ConfigValue>(item)->str();
      CheckName(table);
      files.push_back(source.ResolvePath(table + ".dict.yaml"));
      AddFile(checksum, files.back());
    }
    if (settings.use_preset_vocabulary()) {
      const auto vocabulary = settings.vocabulary();
      CheckName(vocabulary);
      AddFile(checksum, source.ResolvePath(vocabulary + ".txt"));
    }
    const uint32_t digest = checksum.Checksum();
    if (!compiler.BuildTable(index, collector, &settings, files, digest, &job))
      throw std::runtime_error("词典编译失败 " + name);
    return digest;
  }

  static void Build(const LiveIndexJob& job) {
    CheckCancelled(job);
    DictCompiler compiler(job);
    Syllabary syllabary;
    uint32_t digest;
    if (job.rebuild_table) {
      EntryCollector collector;
      digest = BuildTable(compiler, job, 0, collector, 0);
      syllabary = std::move(collector.syllabary);
    } else {
      // 只有拼写规则或扩展表变化时，不要求主词典源存在。
      auto& table = *compiler.tables_.front();
      if (!table.Load() || !table.Validate() ||
          !table.GetSyllabary(&syllabary) || syllabary.empty() ||
          syllabary.size() != table.num_syllables())
        throw std::runtime_error("无法读取主表音节 " + job.dictionary);
      digest = table.dict_file_checksum();
      table.Close();
    }
    for (const auto& name : job.rebuild_prisms) {
      CheckCancelled(job);
      CheckName(name);
      const auto& schema = job.prisms.at(name);
      ChecksumComputer checksum;
      if (!schema.empty())
        AddFile(checksum, schema);
      compiler.prism_ = New<Prism>(
          compiler.target_resolver_->ResolvePath(name + ".prism.bin"));
      if (!compiler.BuildPrism(schema, digest,
                               schema.empty() ? 0 : checksum.Checksum(),
                               syllabary, &job))
        throw std::runtime_error("拼写索引编译失败 " + name +
                                 "，请检查 speller/algebra");
    }
    for (const auto& name : job.rebuild_packs) {
      CheckCancelled(job);
      auto it = std::find(job.packs.begin(), job.packs.end(), name);
      if (it == job.packs.end())
        throw std::runtime_error("扩展词典未绑定 " + name);
      EntryCollector collector(std::move(syllabary));
      BuildTable(compiler, job, 1 + (it - job.packs.begin()), collector,
                 digest);
      syllabary = std::move(collector.syllabary);
    }
    CheckCancelled(job);
  }
};

LiveIndexCompiler* CreateLiveIndexCompiler() {
  return new IsolatedIndexCompiler;
}

}  // namespace rime
