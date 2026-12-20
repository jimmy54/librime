//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-03-14 GONG Chen <chen.sst@gmail.com>
//
#ifndef RIME_ENGINE_H_
#define RIME_ENGINE_H_

#include <rime/common.h>
#include <rime/messenger.h>
#include <rime_api.h>

namespace rime {

class KeyEvent;
class Schema;
class Context;

class Engine : public Messenger {
 public:
  using CommitSink = signal<void(const string& commit_text)>;

  virtual ~Engine();
  virtual bool ProcessKey(const KeyEvent& /*key_event*/) { return false; }
  virtual bool ProcessSyntheticKey(const KeyEvent& /*key_event*/) {
    return false;
  }
  virtual void ApplySchema(Schema* /*schema*/) {}
  virtual void CommitText(string text) { sink_(text); }
  virtual void Compose(Context* /*ctx*/) {}

  Schema* schema() const { return schema_.get(); }
  Context* context() const { return context_.get(); }
  CommitSink& sink() { return sink_; }

  Engine* active_engine() { return active_engine_ ? active_engine_ : this; }
  void set_active_engine(Engine* engine = nullptr) { active_engine_ = engine; }

  RIME_DLL static Engine* Create();
  // 在会话线程准备候选引擎。沿用会话状态，不写入用户方案偏好。
  RIME_DLL static Engine* CreateForReload(const string& schema_id,
                                          Engine* previous);
  RIME_DLL bool CanReload() const;
  // 仅在构造可回退的新引擎时，组件才可因动态资源缺失而中止构造。
  RIME_DLL bool IsPreparingLiveConfig() const;
  RIME_DLL Schema* switcher_schema() const;
  void FinishStartup();

 protected:
  Engine();

  the<Schema> schema_;
  the<Context> context_;
  CommitSink sink_;
  Engine* active_engine_ = nullptr;
};

}  // namespace rime

#endif  // RIME_ENGINE_H_
