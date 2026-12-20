//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-08-08 GONG Chen <chen.sst@gmail.com>
//
#ifndef RIME_SERVICE_H_
#define RIME_SERVICE_H_

#include <stdint.h>
#include <time.h>
#include <chrono>
#include <mutex>

#include <rime/common.h>
#include <rime/deployer.h>

namespace rime {

using SessionId = uintptr_t;

static const SessionId kInvalidSessionId = 0;

using NotificationHandler = function<void(SessionId session_id,
                                          const char* message_type,
                                          const char* message_value)>;

class Context;
class Engine;
class KeyEvent;
class LiveConfig;
struct LiveConfigSnapshot;
class Schema;

class Session {
 public:
  static const int kLifeSpan = 5 * 60;  // seconds

  Session();
  explicit Session(bool defer_engine);
  bool ProcessKey(const KeyEvent& key_event);
  // 普通读取只展示已可用的预编辑和候选。明确选词时需要可提交的结果。
  bool PrepareCandidates(bool selecting = false);
  void RefreshStartup();
  void RefreshLiveConfig(const char* requested_schema = nullptr);
  an<const LiveConfigSnapshot> config_version() const { return version_; }
  void BeginCandidateList() { ++iterators_; }
  void EndCandidateList() { --iterators_; }
  void Activate();
  void ResetCommitText();
  bool CommitComposition();
  void ClearComposition();
  void ApplySchema(Schema* schema);

  RIME_DLL Context* context() const;
  RIME_DLL Schema* schema() const;
  time_t last_active_time() const { return last_active_time_; }
  const string& commit_text() const { return commit_text_; }

 private:
  friend class Service;
  bool EnsureEngine();
  void InitializeEngine(an<const LiveConfigSnapshot> version);
  void FinishStartup(const an<const LiveConfigSnapshot>& version);
  void ApplyPendingSchema();
  void PreviewCandidates();
  void OnCommit(const string& commit_text);
  void ConnectEngine(Engine* engine);
  void RetryUserDb(const an<const LiveConfigSnapshot>& version);

  an<const LiveConfigSnapshot> version_;
  weak<const LiveConfigSnapshot> failed_version_;
  using Clock = std::chrono::steady_clock;
  Clock::time_point retry_at_ = Clock::time_point::max();
  int retry_seconds_ = 0;
  size_t iterators_ = 0;
  bool initializing_ = false;
  the<Engine> engine_;
  time_t last_active_time_ = 0;
  string commit_text_;
  string pending_schema_;
};

class ResourceResolver;
struct ResourceType;

class RIME_DLL Service {
 public:
  ~Service();

  void EnableLiveConfig(bool enable) { enable_live_config_ = enable; }
  LiveConfig* live_config() const { return live_config_.get(); }
  void StartService();
  void StopService();

  SessionId CreateSession();
  // 仅查找和续期，可读取尚无输入的空会话。依赖引擎的操作使用 GetSession。
  an<Session> FindSession(SessionId session_id);
  an<Session> GetSession(SessionId session_id);
  bool DestroySession(SessionId session_id);
  void CleanupStaleSessions();
  void CleanupAllSessions();

  void SetNotificationHandler(const NotificationHandler& handler);
  void ClearNotificationHandler();
  void Notify(SessionId session_id,
              const string& message_type,
              const string& message_value);

  ResourceResolver* CreateResourceResolver(const ResourceType& type);
  ResourceResolver* CreateUserSpecificResourceResolver(
      const ResourceType& type);
  ResourceResolver* CreateDeployedResourceResolver(const ResourceType& type);
  ResourceResolver* CreateStagingResourceResolver(const ResourceType& type);

  Deployer& deployer() { return deployer_; }
  bool disabled() { return !started_ || deployer_.IsMaintenanceMode(); }

  static Service& instance();

 private:
  Service();

  using SessionMap = map<SessionId, an<Session>>;
  SessionMap sessions_;
  Deployer deployer_;
  NotificationHandler notification_handler_;
  std::mutex mutex_;
  bool started_ = false;
  bool enable_live_config_ = true;
  the<LiveConfig> live_config_;
};

}  // namespace rime

#endif  // RIME_SERVICE_H_
