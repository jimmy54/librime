//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_LIVE_RESOURCES_H_
#define RIME_LIVE_RESOURCES_H_

#include <stdexcept>

#include <rime/component.h>
#include <rime_api.h>

namespace rime {

class Db;
class Opencc;

// 可写用户库的文件锁或内容可在配置未变化时恢复。
class LiveDbOpenError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// 由 gears 注册。实现只处理独立文件副本，不调用在线引擎或读写用户库。
class LiveOpenccLoader : public ComponentBase {
 public:
  virtual an<Opencc> Prepare(const path& source,
                             const path& output,
                             const function<path(const path&)>& capture) = 0;
  virtual an<Opencc> Load(const path& config) = 0;
};

class LiveGrammarValidator : public ComponentBase {
 public:
  virtual bool Validate(const path& file) = 0;
};

LiveOpenccLoader* CreateLiveOpenccLoader();
LiveGrammarValidator* CreateLiveGrammarValidator();

// 仅在引擎所属的快照内解析。原有显式部署或未绑定的资源走各自原始路径。
RIME_DLL an<Opencc> ResolveLiveOpencc(const string& name);
RIME_DLL path ResolveLiveGrammar(const string& language);
RIME_DLL an<Db> ResolveLiveStableDb(const string& name);

}  // namespace rime

#endif  // RIME_LIVE_RESOURCES_H_
