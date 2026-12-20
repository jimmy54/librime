//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-12-01 GONG Chen <chen.sst@gmail.com>
//
#include <chrono>
#include <ctime>
#include <exception>
#include <filesystem>
#include <utility>

#include <boost/algorithm/string/trim.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <rime/common.h>
#include <rime/config.h>
#include <rime/config/config_data.h>
#include <rime/deployer.h>
#include <rime/live_config.h>
#include <rime/service.h>

namespace rime {

static std::unique_lock<LiveConfig::Workspace> LockLiveWorkspace() {
  if (auto* live = Service::instance().live_config())
    return live->LockWorkspace();
  return {};
}

static void RefreshLiveWorkspace(Deployer* deployer) {
  auto& service = Service::instance();
  if (deployer == &service.deployer() && service.live_config())
    service.live_config()->RefreshAfterDeployment(*deployer);
}

Deployer::Deployer()
    : shared_data_dir("."),
      user_data_dir("."),
      prebuilt_data_dir("build"),
      staging_dir("build"),
      sync_dir("sync"),
      user_id("unknown"),
      backup_config_files(true) {}

Deployer::~Deployer() {
  JoinWorkThread();
}

bool Deployer::InitializeInstallation(bool update) {
  namespace fs = std::filesystem;
  // 同一进程切换用户目录后，不能沿用旧用户的身份或同步设置。
  user_id = "unknown";
  sync_dir = user_data_dir / "sync";
  backup_config_files = true;
  std::error_code ec;
  fs::create_directories(user_data_dir, ec);
  if (ec) {
    LOG(ERROR) << "无法创建用户目录 " << user_data_dir << " " << ec.message();
    return false;
  }

  const path file = user_data_dir / "installation.yaml";
  const auto status = fs::symlink_status(file, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) {
    LOG(ERROR) << "无法检查安装信息 " << file << " " << ec.message();
    return false;
  }
  auto data = New<ConfigData>();
  Config config(data);
  string id;
  if (fs::exists(status)) {
    if (!fs::is_regular_file(file, ec)) {
      LOG(ERROR) << "无法读取安装信息 " << file;
      return false;
    }
    if (!config.LoadFromFile(file) || !config.IsMap("")) {
      if (!update) {
        LOG(ERROR) << "安装信息损坏，保留原文件 " << file;
        return false;
      }
      data->root.reset();
    } else {
      config.GetString("installation_id", &id);
      if (id.empty() && !update) {
        LOG(ERROR) << "缺少有效的安装标识，保留原文件 " << file;
        return false;
      }
      string dir;
      if (config.GetString("sync_dir", &dir))
        sync_dir = path(dir);
      config.GetBool("backup_config_files", &backup_config_files);
      string last_code_name, last_distribution, last_rime;
      config.GetString("distribution_code_name", &last_code_name);
      config.GetString("distribution_version", &last_distribution);
      config.GetString("rime_version", &last_rime);
      if (!id.empty() &&
          (!update || (last_code_name == distribution_code_name &&
                       last_distribution == distribution_version &&
                       last_rime == RIME_VERSION))) {
        user_id = id;
        return true;
      }
    }
  }

  const auto now = std::time(nullptr);
  const char* date = std::ctime(&now);
  if (!date)
    return false;
  const auto time_str = boost::trim_copy(string(date));
  if (id.empty()) {
    id = boost::uuids::to_string(boost::uuids::random_generator()());
    config.SetString("installation_id", id);
    config.SetString("install_time", time_str);
  } else {
    config.SetString("update_time", time_str);
  }
  if (!distribution_name.empty())
    config.SetString("distribution_name", distribution_name);
  if (!distribution_code_name.empty())
    config.SetString("distribution_code_name", distribution_code_name);
  if (!distribution_version.empty())
    config.SetString("distribution_version", distribution_version);
  config.SetString("sync_dir", sync_dir.to_utf8_string());
  config.SetBool("backup_config_files", backup_config_files);
  config.SetString("rime_version", RIME_VERSION);
  if (!data->SaveToFileAtomic(file, true)) {
    LOG(ERROR) << "无法保存安装信息 " << file;
    return false;
  }
  user_id = std::move(id);
  return true;
}

bool Deployer::RunTask(const string& task_name, TaskInitializer arg) {
  auto lock = LockLiveWorkspace();
  auto* c = DeploymentTask::Require(task_name);
  if (!c) {
    LOG(ERROR) << "unknown deployment task: " << task_name;
    return false;
  }
  the<DeploymentTask> t(c->Create(arg));
  if (!t) {
    LOG(ERROR) << "error creating deployment task: " << task_name;
    return false;
  }
  if (!t->Run(this))
    return false;
  if (task_name == "workspace_update" || task_name == "schema_update" ||
      task_name == "config_file_update" || task_name == "prebuild_all_schemas")
    RefreshLiveWorkspace(this);
  return true;
}

bool Deployer::ScheduleTask(const string& task_name, TaskInitializer arg) {
  auto* c = DeploymentTask::Require(task_name);
  if (!c) {
    LOG(ERROR) << "unknown deployment task: " << task_name;
    return false;
  }
  an<DeploymentTask> t(c->Create(arg));
  if (!t) {
    LOG(ERROR) << "error creating deployment task: " << task_name;
    return false;
  }
  ScheduleTask(t);
  return true;
}

void Deployer::ScheduleTask(an<DeploymentTask> task) {
  std::lock_guard<std::mutex> lock(mutex_);
  pending_tasks_.push(task);
}

an<DeploymentTask> Deployer::NextTask() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!pending_tasks_.empty()) {
    auto result = pending_tasks_.front();
    pending_tasks_.pop();
    return result;
  }
  // there is still chance that a task is added by another thread
  // right after this call... careful.
  return nullptr;
}

bool Deployer::HasPendingTasks() {
  std::lock_guard<std::mutex> lock(mutex_);
  return !pending_tasks_.empty();
}

bool Deployer::Run() {
  auto lock = LockLiveWorkspace();
  LOG(INFO) << "running deployment tasks:";
  message_sink_("deploy", "start");
  int success = 0;
  int failure = 0;
  do {
    while (auto task = NextTask()) {
      try {
        if (task->Run(this))
          ++success;
        else
          ++failure;
      } catch (const std::exception& ex) {
        ++failure;
        LOG(ERROR) << "Error deploying: " << ex.what();
      }
      // boost::this_thread::interruption_point();
    }
    LOG(INFO) << success + failure << " tasks ran: " << success << " success, "
              << failure << " failure.";
    // 维护完成通知及 join 返回后，旧调用方会立即读取方案或创建会话。
    if (maintenance_mode_ && success && !failure)
      RefreshLiveWorkspace(this);
    message_sink_("deploy", !failure ? "success" : "failure");
    // new tasks could have been enqueued while we were sending the message.
    // before quitting, double check if there is nothing left to do.
  } while (HasPendingTasks());
  return !failure;
}

bool Deployer::StartWork(bool maintenance_mode) {
  if (IsWorking()) {
    LOG(WARNING) << "a work thread is already running.";
    return false;
  }
  maintenance_mode_ = maintenance_mode;
  if (pending_tasks_.empty()) {
    return false;
  }
#ifdef RIME_NO_THREADING
  LOG(INFO) << "running " << pending_tasks_.size() << " tasks in main thread.";
  return Run();
#else
  LOG(INFO) << "starting work thread for " << pending_tasks_.size()
            << " tasks.";
  work_ = std::async(std::launch::async, [this] { Run(); });
  return work_.valid();
#endif
}

bool Deployer::StartMaintenance() {
  return StartWork(true);
}

bool Deployer::IsWorking() {
  if (!work_.valid())
    return false;
  auto status = work_.wait_for(std::chrono::milliseconds(0));
  return status != std::future_status::ready;
}

bool Deployer::IsMaintenanceMode() {
  return maintenance_mode_ && IsWorking();
}

void Deployer::JoinWorkThread() {
  if (work_.valid())
    work_.get();
}

void Deployer::JoinMaintenanceThread() {
  JoinWorkThread();
}

path Deployer::user_data_sync_dir() const {
  return sync_dir / user_id;
}

}  // namespace rime
