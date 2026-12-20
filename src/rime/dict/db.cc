//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-11-02 GONG Chen <chen.sst@gmail.com>
//
#include <boost/algorithm/string.hpp>

#include <filesystem>

#include <rime/common.h>
#include <rime/dict/db.h>
#include <rime/resource.h>
#include <rime/service.h>

namespace rime {

// DbAccessor members

bool DbAccessor::MatchesPrefix(const string& key) {
  return boost::starts_with(key, prefix_);
}

// DbComponentBase

static const ResourceType kDbResourceType = {"db", "", ""};

DbComponentBase::DbComponentBase()
    : db_resource_resolver_(
          Service::instance().CreateResourceResolver(kDbResourceType)) {}

DbComponentBase::~DbComponentBase() = default;

path DbComponentBase::DbFilePath(const string& name,
                                 const string& extension) const {
  return db_resource_resolver_->ResolvePath(name + extension);
}

// Db members

Db::Db(const path& file_path, const string& name)
    : name_(name), file_path_(file_path) {}

// 仅当前线程正在试开的实例使用严格策略。嵌套调用和异常都恢复原作用域，
// 不改变 Db 的对象布局，也不干扰后台显式恢复。
static thread_local const Db* opening_live_db = nullptr;

bool Db::OpenForLiveConfig() {
  struct Restore {
    const Db* previous;
    ~Restore() { opening_live_db = previous; }
  } restore{opening_live_db};
  opening_live_db = this;
  return Open();
}

bool Db::opening_for_live_config() const {
  return opening_live_db == this;
}

bool Db::Exists() const {
  return std::filesystem::exists(file_path());
}

bool Db::Remove() {
  if (loaded()) {
    LOG(ERROR) << "attempt to remove opened db '" << name_ << "'.";
    return false;
  }
  return std::filesystem::remove(file_path());
}

bool Db::CreateMetadata() {
  LOG(INFO) << "creating metadata for db '" << name_ << "'.";
  return MetaUpdate("/db_name", name_) &&
         MetaUpdate("/rime_version", RIME_VERSION);
}

}  // namespace rime
