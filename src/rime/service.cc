//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-08-08 GONG Chen <chen.sst@gmail.com>
//
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/key_event.h>
#include <rime/live_config.h>
#include <rime/live_resources.h>
#include <rime/menu.h>
#include <rime/resource.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime/switcher.h>
#include <rime/translation.h>
#include <rime/translator.h>

#include <algorithm>
#include <memory>
#include <stdexcept>

namespace rime {

Session::Session() : Session(false) {}

Session::Session(bool defer_engine) {
  if (!defer_engine)
    InitializeEngine(LiveConfig::Latest());
}

void Session::InitializeEngine(ConfigVersion version) {
  version_ = std::move(version);
  LiveConfigScope scope(version_);
  the<Engine> engine;
  try {
    engine.reset(Engine::Create());
  } catch (...) {
    if (!LiveConfigScope::HasOverrides() ||
        !Service::instance().live_config()->HasBaseline())
      throw;
    // 工厂只能在会话线程运行。新会话没有旧引擎，回退到最近的显式部署。
    LOG(ERROR) << "动态配置无法创建引擎，新会话回退到已部署配置";
    try {
      throw;
    } catch (const LiveDbOpenError&) {
      RetryUserDb(version_);
    } catch (...) {
      failed_version_ = version_;
    }
    version_ = LiveConfig::Baseline();
    LiveConfigScope fallback(version_);
    engine.reset(Engine::Create());
  }
  ConnectEngine(engine.get());
  engine_ = std::move(engine);
}

bool Session::EnsureEngine() {
  if (initializing_)
    return false;
  auto* live = Service::instance().live_config();
  if (engine_)
    return !LiveConfig::IsStartup(version_) ||
           (live && live->startup() != LiveConfig::Startup::kUnavailable);
  auto input = live ? live->InputVersion() : nullptr;
  if (!input)
    return false;
  // 组件工厂可能重入会话 API。只有连接完毕的引擎才对外可见。
  initializing_ = true;
  try {
    InitializeEngine(std::move(input));
  } catch (const std::exception& ex) {
    LOG(ERROR) << "首次创建会话引擎失败 " << ex.what();
  } catch (...) {
    LOG(ERROR) << "首次创建会话引擎失败";
  }
  initializing_ = false;
  if (!engine_)
    version_.reset();
  return engine_ != nullptr;
}

void Session::ConnectEngine(Engine* engine) {
  engine->sink().connect([this](auto text) { OnCommit(text); });
  SessionId session_id = reinterpret_cast<SessionId>(this);
  engine->message_sink().connect([this, session_id](auto type, auto value) {
    if (type == "defer_schema") {
      pending_schema_ = std::move(value);
      return;
    }
    Service::instance().Notify(session_id, type, value);
  });
}

// 仅在组字后即将选词、翻页或连带提交标点时需要翻译。数字、空格和
// 自定义选字键也可能属于本方案的拼写，优先按 speller 的设置判断。
static bool NeedsTranslation(const KeyEvent& key, Schema* schema) {
  if (key.release() || key.ctrl() || key.alt() || key.super())
    return false;
  int ch = key.keycode();
  if (ch < 0x20 || ch >= 0x7f)
    return (ch >= XK_KP_0 && ch <= XK_KP_9) || ch == XK_Page_Down ||
           ch == XK_Page_Up || ch == XK_Down || ch == XK_Up || ch == XK_Return;
  auto* config = schema->config();
  string alphabet = "abcdefghijklmnopqrstuvwxyz", delimiters;
  config->GetString("speller/alphabet", &alphabet);
  config->GetString("speller/delimiter", &delimiters);
  if (ch == XK_space) {
    bool use_space = false;
    config->GetBool("speller/use_space", &use_space);
    if (!use_space || key.shift())
      return true;
  }
  return alphabet.find(char(ch)) == string::npos &&
         delimiters.find(char(ch)) == string::npos;
}

bool Session::ProcessKey(const KeyEvent& key_event) {
  RefreshLiveConfig();
  ApplyPendingSchema();
  if (LiveConfig::IsStartup(version_) &&
      engine_->active_engine() == engine_.get() && context()->IsComposing() &&
      NeedsTranslation(key_event, schema()) && !PrepareCandidates(true))
    return false;
  LiveConfigScope scope(version_);
  return engine_->ProcessKey(key_event);
}

void Session::RefreshStartup() {
  if (pending_schema_.empty()) {
    if (!LiveConfig::IsStartup(version_))
      return;
    // 普通状态查询只读方案和上下文。首版配置未变化时，留到真正需要
    // 翻译的操作再创建翻译器，避免查询状态时打开词典和用户库。
    auto next = LiveConfig::Latest();
    if (!next || LiveConfig::SameInputConfig(version_, next,
                                             engine_->schema()->schema_id()))
      return;
  }
  RefreshLiveConfig();
  ApplyPendingSchema();
}

void Session::ApplyPendingSchema() {
  if (pending_schema_.empty() || LiveConfigScope::Active() || iterators_ ||
      engine_->active_engine() != engine_.get() || context()->IsComposing() ||
      !commit_text_.empty())
    return;
  LiveConfigScope scope(version_);
  if (LiveConfigScope::HasPartialSchemaList())
    return;
  string requested;
  requested.swap(pending_schema_);
  if (requested == ".next") {
    Switcher switcher(engine_.get());
    switcher.SelectNextSchema();
  } else if (auto* live = Service::instance().live_config();
             live && live->CanSelectSchema(requested)) {
    ApplySchema(new Schema(requested));
  }
}

void Session::PreviewCandidates() {
  auto* ctx = context();
  auto& comp = ctx->composition();
  if (comp.size() != 1 || ctx->HasMenu() ||
      comp.back().status >= Segment::kSelected || !comp.back().HasTag("abc") ||
      comp.back().end != ctx->input().size())
    return;
  auto& segment = comp.back();
  if (!segment.tags.insert("startup_lookup").second)
    return;
  LiveConfigScope scope(version_);
  if (auto* factory = Translator::Require("startup_translator")) {
    the<Translator> translator(factory->Create(
        Ticket(engine_.get(), "translator", "startup_translator")));
    if (!translator)
      return;
    auto result = translator->Query(ctx->input(), segment);
    if (result && !result->exhausted()) {
      segment.menu = New<Menu>();
      segment.menu->AddTranslation(result);
    }
  }
}

bool Session::PrepareCandidates(bool selecting) {
  if (!LiveConfig::IsStartup(version_) || !engine_ ||
      engine_->active_engine() != engine_.get() || !context()->IsComposing())
    return true;
  // 已展示的候选必须保持到选词或修改组字，尤其不能在点击和上屏之间改序。
  if (context()->HasMenu())
    return true;
  RefreshLiveConfig();
  if (!LiveConfig::IsStartup(version_))
    return true;
  auto* live = Service::instance().live_config();
  if (!live || live->startup() == LiveConfig::Startup::kUnavailable)
    return !selecting;
  PreviewCandidates();
  if (!selecting || context()->HasMenu())
    return true;
  if (!live->AwaitStartup())
    return false;
  RefreshLiveConfig();
  return !LiveConfig::IsStartup(version_);
}

void Session::FinishStartup(const ConfigVersion& next) {
  const auto& id = engine_->schema()->schema_id();
  auto* live = Service::instance().live_config();
  LiveConfigScope scope(next);
  if (live->CanSelectSchema(id) &&
      LiveConfig::SameInputConfig(version_, next, id)) {
    engine_->FinishStartup();
  } else {
    // 首轮期间源文件被替换或首选方案失败。只迁移尚未提交的输入，
    // 不重放按键，避免二次执行快捷键和副作用。
    auto plan = live->Plan(version_, next, id);
    the<Engine> replacement(
        Engine::CreateForReload(plan.schema_id, engine_.get()));
    if (!replacement)
      throw std::runtime_error("无法载入首次方案 " + plan.schema_id);
    auto* ctx = engine_->context();
    if (!ctx->input().empty()) {
      replacement->context()->set_input(ctx->input());
      replacement->context()->set_caret_pos(ctx->caret_pos());
    }
    ConnectEngine(replacement.get());
    engine_.swap(replacement);
  }
  version_ = next;
}

void Session::RetryUserDb(const ConfigVersion& version) {
  // 避免每次按键都试开被占用的数据库。新绑定不受旧版本退避限制。
  retry_seconds_ =
      failed_version_.lock() == version ? std::min(30, retry_seconds_ * 2) : 1;
  retry_at_ = Clock::now() + std::chrono::seconds(retry_seconds_);
  failed_version_ = version;
}

void Session::RefreshLiveConfig(const char* requested_schema) {
  auto* live = Service::instance().live_config();
  if (!live || LiveConfigScope::Active())
    return;
  const bool startup = LiveConfig::IsStartup(version_);
  auto next = startup ? live->InputVersion() : live->Current();
  if (!next)
    return;
  if (version_ == next ||
      (failed_version_.lock() == next && Clock::now() < retry_at_))
    return;
  if (startup) {
    if (engine_->active_engine() != engine_.get() ||
        (!requested_schema && (iterators_ || context()->HasMenu())))
      return;
    try {
      FinishStartup(next);
    } catch (const LiveDbOpenError& ex) {
      RetryUserDb(next);
      LOG(ERROR) << "首次载入用户词库失败 " << ex.what();
    } catch (...) {
      failed_version_ = next;
      retry_at_ = Clock::time_point::max();
      LOG(ERROR) << "首次载入翻译组件失败";
    }
    return;
  }
  bool explicit_switch = false;
  if (requested_schema) {
    // 首轮分批发布后，显式切到刚加入的方案与普通 ApplySchema 一样，
    // 允许结束上一个方案的组字和学习事务。无效目标不能触发此行为。
    LiveConfigScope previous(version_);
    if (!live->CanSelectSchema(requested_schema)) {
      LiveConfigScope published(next);
      if (!live->CanSelectSchema(requested_schema))
        return;
      explicit_switch = true;
    }
  }
  auto idle = [&] {
    auto* ctx = engine_->context();
    return engine_->active_engine() == engine_.get() &&
           (explicit_switch || (!iterators_ && commit_text_.empty() &&
                                !ctx->IsComposing() && !ctx->HasMenu()));
  };
  if (!idle())
    return;
  LiveConfigScope scope(next);
  try {
    const auto id = engine_->schema()->schema_id();
    auto plan = live->Plan(version_, next, id);
    if (plan.rebuild) {
      if (!explicit_switch && !engine_->CanReload())
        return;
      the<Engine> replacement(
          Engine::CreateForReload(plan.schema_id, engine_.get()));
      if (!replacement)
        throw std::runtime_error("无法准备新引擎 " + plan.schema_id);
      ConnectEngine(replacement.get());
      // 准备期间可能又保存了一版。原引擎始终保留到替代品完整就绪。
      if (live->Current() != next || !idle() ||
          engine_->schema()->schema_id() != id ||
          (!explicit_switch && !engine_->CanReload()))
        return;
      engine_.swap(replacement);
    } else {
      engine_->schema()->UpdatePageSize(plan.page_size);
      if (auto* menu = engine_->switcher_schema())
        menu->UpdatePageSize(plan.default_page_size);
    }
    version_ = next;
  } catch (const LiveDbOpenError& ex) {
    RetryUserDb(next);
    LOG(ERROR) << "保留当前会话引擎，稍后重试 " << ex.what();
  } catch (const std::exception& ex) {
    retry_at_ = Clock::time_point::max();
    failed_version_ = next;
    LOG(ERROR) << "保留当前会话引擎 " << ex.what();
  } catch (...) {
    retry_at_ = Clock::time_point::max();
    failed_version_ = next;
    LOG(ERROR) << "引擎初始化异常，保留当前会话";
  }
}

void Session::Activate() {
  last_active_time_ = time(nullptr);
}

void Session::ResetCommitText() {
  commit_text_.clear();
}

bool Session::CommitComposition() {
  if (!engine_)
    return false;
  engine_->context()->Commit();
  return !commit_text_.empty();
}

void Session::ClearComposition() {
  if (!engine_)
    return;
  engine_->context()->AbortComposition();
}

void Session::ApplySchema(Schema* schema) {
  pending_schema_.clear();
  engine_->ApplySchema(schema);
}

void Session::OnCommit(const string& commit_text) {
  commit_text_ += commit_text;
}

Context* Session::context() const {
  return engine_ ? engine_->active_engine()->context() : nullptr;
}

Schema* Session::schema() const {
  return engine_ ? engine_->active_engine()->schema() : nullptr;
}

Service::Service() {
  deployer_.message_sink().connect(
      [this](auto type, auto value) { Notify(0, type, value); });
}

Service::~Service() {
  StopService();
}

void Service::StartService() {
#ifndef RIME_NO_THREADING
  if (enable_live_config_ && !live_config_) {
    try {
      live_config_ = std::make_unique<LiveConfig>(deployer_);
    } catch (const std::exception& ex) {
      LOG(ERROR) << "无法启动动态配置 " << ex.what();
      started_ = LiveConfig::HasDeployedSchema(deployer_);
      return;
    }
  }
#endif
  started_ = true;
}

void Service::StopService() {
  started_ = false;
  live_config_.reset();
  enable_live_config_ = true;
  CleanupAllSessions();
}

SessionId Service::CreateSession() {
  SessionId id = kInvalidSessionId;
  if (disabled())
    return id;
  const auto state =
      live_config_ ? live_config_->startup() : LiveConfig::Startup::kReady;
  if (state == LiveConfig::Startup::kUnavailable)
    return id;
  try {
    // 纯源首次构建期间立即分配正式 ID。已有可用版本时仍同步检查工厂错误。
    auto session = New<Session>(state == LiveConfig::Startup::kPreparing);
    session->Activate();
    id = reinterpret_cast<uintptr_t>(session.get());
    sessions_[id] = session;
  } catch (const std::exception& ex) {
    LOG(ERROR) << "Error creating session: " << ex.what();
  } catch (const string& ex) {
    LOG(ERROR) << "Error creating session: " << ex;
  } catch (const char* ex) {
    LOG(ERROR) << "Error creating session: " << ex;
  } catch (int ex) {
    LOG(ERROR) << "Error creating session: " << ex;
  } catch (...) {
    LOG(ERROR) << "Error creating session.";
  }
  return id;
}

an<Session> Service::FindSession(SessionId session_id) {
  if (disabled())
    return nullptr;
  SessionMap::iterator it = sessions_.find(session_id);
  if (it != sessions_.end()) {
    auto& session = it->second;
    session->Activate();
    return session;
  }
  return nullptr;
}

an<Session> Service::GetSession(SessionId session_id) {
  auto session = FindSession(session_id);
  if (!session || !session->EnsureEngine())
    return nullptr;
  return session;
}

bool Service::DestroySession(SessionId session_id) {
  auto it = sessions_.find(session_id);
  if (it == sessions_.end())
    return false;
  sessions_.erase(it);
  return true;
}

void Service::CleanupStaleSessions() {
  time_t now = time(nullptr);
  int count = 0;
  for (auto it = sessions_.begin(); it != sessions_.end();) {
    if (it->second &&
        it->second->last_active_time() < now - Session::kLifeSpan) {
      sessions_.erase(it++);
      ++count;
    } else {
      ++it;
    }
  }
  if (count > 0) {
    LOG(INFO) << "Recycled " << count << " stale sessions.";
  }
}

void Service::CleanupAllSessions() {
  sessions_.clear();
}

void Service::SetNotificationHandler(const NotificationHandler& handler) {
  notification_handler_ = handler;
}

void Service::ClearNotificationHandler() {
  notification_handler_ = nullptr;
}

void Service::Notify(SessionId session_id,
                     const string& message_type,
                     const string& message_value) {
  if (notification_handler_) {
    std::lock_guard<std::mutex> lock(mutex_);
    notification_handler_(session_id, message_type.c_str(),
                          message_value.c_str());
  }
}

ResourceResolver* Service::CreateResourceResolver(const ResourceType& type) {
  the<FallbackResourceResolver> resolver =
      std::make_unique<FallbackResourceResolver>(type);
  resolver->set_root_path(deployer().user_data_dir);
  resolver->set_fallback_root_path(deployer().shared_data_dir);
  return resolver.release();
}

ResourceResolver* Service::CreateUserSpecificResourceResolver(
    const ResourceType& type) {
  the<ResourceResolver> resolver(new ResourceResolver(type));
  resolver->set_root_path(deployer().user_data_dir);
  return resolver.release();
}

ResourceResolver* Service::CreateDeployedResourceResolver(
    const ResourceType& type) {
  the<FallbackResourceResolver> resolver =
      std::make_unique<FallbackResourceResolver>(type);
  resolver->set_root_path(deployer().staging_dir);
  resolver->set_fallback_root_path(deployer().prebuilt_data_dir);
  return resolver.release();
}

ResourceResolver* Service::CreateStagingResourceResolver(
    const ResourceType& type) {
  the<ResourceResolver> resolver(new ResourceResolver(type));
  resolver->set_root_path(deployer().staging_dir);
  return resolver.release();
}

Service& Service::instance() {
  static the<Service> s_instance;
  if (!s_instance) {
    s_instance.reset(new Service);
  }
  return *s_instance;
}

}  // namespace rime
