//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_LIVE_CONFIG_H_
#define RIME_LIVE_CONFIG_H_

#include <mutex>

#include <rime/common.h>
#include <rime_api.h>

namespace rime {

class Config;
class Deployer;
struct LiveConfigSnapshot;
using ConfigVersion = an<const LiveConfigSnapshot>;

// 同一次操作中由 Switcher、AsciiComposer 等间接打开的配置固定到同一版。
// 允许通知回调嵌套读取最新的全局版本，退出后恢复会话原版本。
class LiveConfigScope {
 public:
  RIME_DLL explicit LiveConfigScope(ConfigVersion version);
  RIME_DLL ~LiveConfigScope();
  LiveConfigScope(const LiveConfigScope&) = delete;
  LiveConfigScope& operator=(const LiveConfigScope&) = delete;
  static bool Active();
  static bool HasOverrides();
  RIME_DLL static bool IsStartup();
  RIME_DLL static bool HasPartialSchemaList();

 private:
  ConfigVersion version_;
  const LiveConfigSnapshot* previous_;
};

struct LiveConfigUpdate {
  string schema_id;
  bool rebuild = false;
  int page_size = 0;
  int default_page_size = 0;
};

class LiveConfig {
 public:
  enum class Startup { kPreparing, kReady, kUnavailable };

  explicit LiveConfig(Deployer& deployer);
  ~LiveConfig();

  static ConfigVersion Latest();
  static ConfigVersion Baseline();
  static bool HasDeployedSchema(const Deployer& deployer);
  ConfigVersion Current() const;
  ConfigVersion InputVersion() const;
  static bool IsStartup(const ConfigVersion& version);
  static bool SameInputConfig(const ConfigVersion& before,
                              const ConfigVersion& after,
                              const string& schema);
  Startup startup() const;
  // 仅在首次同步访问时衔接后台发布。指定方案时可等待它所在的后续批次。
  bool AwaitStartup(const string& config_id = {}) const;
  bool HasBaseline() const;
  bool CanSelectSchema(const string& id) const;
  LiveConfigUpdate Plan(const ConfigVersion& previous,
                        const ConfigVersion& next,
                        const string& schema_id) const;
  the<Config> CreateView(const string& id) const;
  void GetStatus(RimeLiveConfigStatus* status) const;

  // 显式部署可以嵌套调用其他任务。记录当前线程持锁深度，防止回调等待自己发布。
  class Workspace {
   public:
    void lock();
    bool try_lock();
    void unlock();

   private:
    std::recursive_mutex mutex_;
  };
  std::unique_lock<Workspace> LockWorkspace();
  // 显式部署完成后同步核对，以兼容返回后立即读取配置和创建会话的调用方。
  void RefreshAfterDeployment(Deployer& deployer);

 private:
  struct Worker;
  an<Worker> worker_;
};

}  // namespace rime
#endif  // RIME_LIVE_CONFIG_H_
