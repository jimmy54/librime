//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_LIVE_INDEX_H_
#define RIME_LIVE_INDEX_H_

#include <cstdint>

#include <rime/component.h>
#include <rime_api.h>

namespace rime {

class Db;

// 一次任务只处理一个主词典。源目录是只读副本，输出目录独立于在线映射。
struct LiveIndexJob {
  string dictionary;
  vector<string> packs;
  map<string, path> prisms;
  path source_dir;
  path output_dir;
  bool rebuild_table = false;
  set<string> rebuild_packs;
  set<string> rebuild_prisms;
  function<bool()> cancelled;
};

// 由 dict 模块注册，核心库不反向链接词典库。后台仅使用无状态的编译器。
class LiveIndexCompiler : public ComponentBase {
 public:
  virtual bool Compile(const LiveIndexJob& job, string* error) = 0;
  virtual bool Inspect(const path& file,
                       uint32_t* dict_checksum,
                       size_t* syllables) = 0;
  virtual bool SameSyllabary(const path& primary, const path& pack) = 0;
  virtual an<Db> LoadStableTable(const path& file, const string& name) = 0;
};

LiveIndexCompiler* CreateLiveIndexCompiler();

// 在线工厂必须在创建映射之前取本次会话固定的路径，显式部署仍走原路径。
RIME_DLL path ResolveLiveIndex(const string& filename, const path& fallback);
RIME_DLL bool HasLiveIndexes();

}  // namespace rime

#endif  // RIME_LIVE_INDEX_H_
