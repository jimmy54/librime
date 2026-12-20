//
// Copyright RIME Developers
// Distributed under the BSD License
//

#include <gtest/gtest.h>

#include <rime/component.h>
#include <rime/deployer.h>
#include <rime/lever/deployment_tasks.h>
#include <rime/service.h>
#include <rime_api.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

#include "rime/config/config_component.h"
#include "rime/registry.h"

namespace fs = std::filesystem;
using namespace rime;

class RimeDeploymentTasksTest : public ::testing::Test {
 protected:
  RimeDeploymentTasksTest() = default;

  void CleanUp() {
    std::error_code ec;
    fs::remove("installation.yaml", ec);
  }
  void SetUp() override { CleanUp(); }
  void TearDown() override { CleanUp(); }
};

TEST_F(RimeDeploymentTasksTest, InstallationUpdate) {
  Registry& r = Registry::instance();
  r.Register("installation_update", new Component<InstallationUpdate>);
  // initialization
  string sync_dir;
  {
    rime::Deployer deployer;
    deployer.distribution_code_name = "rime-test";
    deployer.distribution_name = "rime-test";
    deployer.distribution_version = "1.0.0";
    EXPECT_TRUE(
        deployer.RunTask("installation_update", rime::TaskInitializer()));
    Config config;
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_EQ(config["distribution_code_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_version"].ToString(), "1.0.0");
    EXPECT_TRUE(config.HasKey("backup_config_files"));
    EXPECT_TRUE(config.HasKey("install_time"));
    EXPECT_TRUE(config.HasKey("installation_id"));
    EXPECT_TRUE(config.HasKey("rime_version"));
    EXPECT_TRUE(config.HasKey("sync_dir"));
    sync_dir = config["sync_dir"].ToString();
    EXPECT_EQ(path(sync_dir), path(".") / "sync");
    EXPECT_FALSE(config.HasKey("update_time"));
  }
  // update
  string update_time;
  {
    rime::Deployer deployer;
    deployer.distribution_code_name = "rime-test";
    deployer.distribution_name = "rime-test";
    deployer.distribution_version = "2.0.0";
    EXPECT_TRUE(
        deployer.RunTask("installation_update", rime::TaskInitializer()));
    Config config;
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_EQ(config["distribution_code_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_version"].ToString(), "2.0.0");
    EXPECT_TRUE(config.HasKey("backup_config_files"));
    EXPECT_TRUE(config.HasKey("install_time"));
    EXPECT_TRUE(config.HasKey("installation_id"));
    EXPECT_TRUE(config.HasKey("rime_version"));
    EXPECT_TRUE(config.HasKey("sync_dir"));
    EXPECT_EQ(config["sync_dir"].ToString(), sync_dir);
    EXPECT_TRUE(config.HasKey("update_time"));
    update_time = config["update_time"].ToString();
    EXPECT_TRUE(!update_time.empty());
  }
  // no update
  {
    rime::Deployer deployer;
    deployer.distribution_code_name = "rime-test";
    deployer.distribution_name = "rime-test";
    deployer.distribution_version = "2.0.0";
    EXPECT_TRUE(
        deployer.RunTask("installation_update", rime::TaskInitializer()));
    Config config;
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_EQ(config["update_time"].ToString(), update_time);
    EXPECT_TRUE(config.HasKey("sync_dir"));
    EXPECT_EQ(config["sync_dir"].ToString(), sync_dir);
  }
}

TEST_F(RimeDeploymentTasksTest, InstallationUpdateRecover) {
  Registry& r = Registry::instance();
  r.Register("installation_update", new Component<InstallationUpdate>);
  // write a corrupted installation.yaml
  {
    std::ofstream fout("installation.yaml");
    fout << "|\n  abc";  // root node is a scalar
    fout.close();
    Config config;
    config.LoadFromFile(path("installation.yaml"));
    EXPECT_TRUE(config.IsValue(""));
  }
  {
    rime::Deployer deployer;
    deployer.distribution_code_name = "rime-test";
    deployer.distribution_name = "rime-test";
    deployer.distribution_version = "2.0.0";
    EXPECT_TRUE(
        deployer.RunTask("installation_update", rime::TaskInitializer()));
    Config config;
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_EQ(config["distribution_code_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_version"].ToString(), "2.0.0");
    EXPECT_TRUE(config.HasKey("backup_config_files"));
    EXPECT_TRUE(config.HasKey("install_time"));
    EXPECT_TRUE(config.HasKey("installation_id"));
    EXPECT_TRUE(config.HasKey("rime_version"));
    EXPECT_TRUE(config.HasKey("sync_dir"));
    EXPECT_FALSE(config.HasKey("update_time"));  // as if it is newly installed
  }
}

class WorkspaceUpdateTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(fs::create_directory(root_));
    owns_root_ = true;
    fs::create_directory(user_);
    fs::create_directory(shared_);
    fs::create_directory(shared_ / "parts");
    std::ofstream(shared_ / "default.yaml")
        << "schema_list: [{schema: alpha}]\n";
    std::ofstream(shared_ / "alpha.schema.yaml")
        << "schema: {schema_id: alpha}\n"
           "menu: {__include: 'parts/menu:/menu'}\n";
    std::ofstream(menu_) << "menu: {page_size: 5}\n";
    // 组件在构造时绑定目录，测试用独立实例加载临时工作区。
    auto user = user_.to_utf8_string();
    auto shared = shared_.to_utf8_string();
    RIME_STRUCT(RimeTraits, traits);
    traits.user_data_dir = user.c_str();
    traits.shared_data_dir = shared.c_str();
    rime_get_api()->finalize();
    rime_get_api()->deployer_initialize(&traits);
  }

  void TearDown() override {
    rime_get_api()->finalize();
    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = traits.user_data_dir = traits.prebuilt_data_dir =
        traits.staging_dir = ".";
    traits.enable_live_config = RIME_LIVE_CONFIG_DISABLED;
    rime_get_api()->initialize(&traits);
    if (owns_root_) {
      std::error_code ec;
      fs::remove_all(root_, ec);
    }
  }

  bool Update() {
    return Service::instance().deployer().RunTask("workspace_update");
  }

  bool Changed() {
    return Service::instance().deployer().RunTask("detect_modifications",
                                                  vector<path>{user_, shared_});
  }

  int PageSize() {
    Config compiled;
    if (!compiled.LoadFromFile(user_ / "build/alpha.schema.yaml"))
      return 0;
    return compiled["menu"]["page_size"].ToInt();
  }

  const path root_ =
      fs::temp_directory_path() /
      ("rime-workspace-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  const path user_ = root_ / "user";
  const path shared_ = root_ / "shared";
  const path menu_ = shared_ / "parts/menu.yaml";
  bool owns_root_ = false;
};

TEST_F(WorkspaceUpdateTest, StartupPreservesAndSeparatesInstallationIdentity) {
  const path original = user_ / "installation.yaml";
  std::ofstream(original) << "installation_id: first\n"
                             "sync_dir: custom\n"
                             "backup_config_files: false\n"
                             "rime_version: old\n"
                             "extra: keep\n";
  fs::last_write_time(original,
                      fs::last_write_time(original) - std::chrono::hours(24));
  const auto stamp = fs::last_write_time(original);
  Deployer deployer;
  deployer.user_data_dir = user_;
  ASSERT_TRUE(deployer.InitializeInstallation());
  EXPECT_EQ("first", deployer.user_id);
  EXPECT_EQ(path("custom"), deployer.sync_dir);
  EXPECT_FALSE(deployer.backup_config_files);
  EXPECT_EQ(stamp, fs::last_write_time(original));

  const path other = root_ / "second" / "profile";
  deployer.user_data_dir = other;
  ASSERT_TRUE(deployer.InitializeInstallation());
  EXPECT_TRUE(deployer.backup_config_files);
  EXPECT_EQ(other / "sync", deployer.sync_dir);
  const auto id = deployer.user_id;
  ASSERT_FALSE(id.empty());
  EXPECT_NE("unknown", id);
  EXPECT_NE("first", id);
  Config saved;
  ASSERT_TRUE(saved.LoadFromFile(other / "installation.yaml"));
  EXPECT_EQ(id, saved["installation_id"].ToString());
  EXPECT_FALSE(fs::exists(other / "user.yaml"));
  EXPECT_FALSE(fs::exists(other / "sync"));

  deployer.user_data_dir = user_;
  ASSERT_TRUE(deployer.InitializeInstallation());
  EXPECT_EQ("first", deployer.user_id);
  EXPECT_EQ(stamp, fs::last_write_time(original));
  deployer.user_data_dir = other;
  ASSERT_TRUE(deployer.InitializeInstallation());
  EXPECT_EQ(id, deployer.user_id);
}

TEST_F(WorkspaceUpdateTest, StartupKeepsCorruptedInstallationUntouched) {
  Deployer deployer;
  deployer.user_data_dir = user_;
  const path file = user_ / "installation.yaml";
  for (const string invalid : {"[", "invalid", "installation_id: []\n"}) {
    SCOPED_TRACE(invalid);
    std::ofstream(file) << invalid;
    deployer.user_id = "previous";
    EXPECT_FALSE(deployer.InitializeInstallation());
    EXPECT_EQ("unknown", deployer.user_id);
    std::ifstream input(file);
    EXPECT_EQ(invalid, string(std::istreambuf_iterator<char>(input), {}));
  }
}

TEST_F(WorkspaceUpdateTest, SameTimestampChangesNestedDependency) {
  ASSERT_TRUE(Update());
  ASSERT_EQ(5, PageSize());
  // 固定到将来，排除目录和文件时间戳触发更新的可能。
  the<Config> user(Config::Require("user_config")->Create("user"));
  user->SetInt("var/last_build_time", static_cast<int>(time(nullptr)) + 60);
  EXPECT_FALSE(Changed());
  const auto time = fs::last_write_time(menu_);
  std::ofstream(menu_) << "menu: {page_size: 7}\n";
  fs::last_write_time(menu_, time);
  EXPECT_TRUE(Changed());
  ASSERT_TRUE(Update());
  EXPECT_EQ(7, PageSize());
}

TEST_F(WorkspaceUpdateTest, AddedAndRemovedOverrides) {
  ASSERT_TRUE(Update());
  ASSERT_EQ(5, PageSize());
  fs::create_directory(user_ / "parts");
  auto override_file = user_ / "parts/menu.yaml";
  std::ofstream(override_file) << "menu: {page_size: 6}\n";
  fs::last_write_time(override_file, fs::last_write_time(menu_));
  ASSERT_TRUE(Update());
  EXPECT_EQ(6, PageSize());
  fs::remove(override_file);
  ASSERT_TRUE(Update());
  EXPECT_EQ(5, PageSize());
}

TEST_F(WorkspaceUpdateTest, SourceFreeConfigUsesPrebuilt) {
  fs::create_directory(shared_ / "build");
  std::ofstream(shared_ / "build/packaged.yaml") << "value: 5\n";
  EXPECT_TRUE(
      rime_get_api()->deploy_config_file("packaged.yaml", "config_version"));
  EXPECT_FALSE(fs::exists(user_ / "build/packaged.yaml"));
}

TEST_F(WorkspaceUpdateTest, InvalidPatchKeepsOutputAndLastSuccess) {
  const auto patch = user_ / "alpha.custom.yaml";
  std::ofstream(patch) << "patch: {menu/page_size: 9}\n";
  ASSERT_TRUE(Update());
  ASSERT_EQ(9, PageSize());
  the<Config> user(Config::Require("user_config")->Create("user"));
  user->SetInt("var/last_build_time", 1);
  std::ofstream(patch) << "patch: [\n";
  EXPECT_FALSE(Update());
  EXPECT_FALSE(rime_get_api()->deploy_config_file("alpha.schema.yaml",
                                                  "schema/version"));
  EXPECT_FALSE(
      rime_get_api()->deploy_config_file("alpha.schema", "schema/version"));
  EXPECT_EQ(9, PageSize());
  EXPECT_EQ(1, (*user)["var"]["last_build_time"].ToInt());
  fs::remove(patch);
  ASSERT_TRUE(Update());
  EXPECT_EQ(5, PageSize());
}

TEST_F(WorkspaceUpdateTest, BrokenDefaultDoesNotUseCachedSchemaList) {
  ASSERT_TRUE(Update());
  the<Config> cached(Config::Require("config")->Create("default"));
  ASSERT_EQ(1u, cached->GetListSize("schema_list"));
  const auto patch = user_ / "default.custom.yaml";
  std::ofstream(patch) << "patch: [\n";
  EXPECT_FALSE(Update());
  std::ofstream(patch) << "patch: {schema_list: [{schema: missing}]}\n";
  EXPECT_FALSE(Update());
  EXPECT_EQ("alpha", (*cached)["schema_list"][0]["schema"].ToString());
}

TEST_F(WorkspaceUpdateTest, FailedLinkAndFailedOutputAreReported) {
  ASSERT_TRUE(Update());
  fs::remove(menu_);
  EXPECT_FALSE(Update());
  EXPECT_EQ(5, PageSize());
  std::ofstream(menu_) << "menu: {page_size: 6}\n";
  auto output = user_ / "build/alpha.schema.yaml";
  fs::remove(output);
  fs::create_directory(output);
  EXPECT_FALSE(Update());
  EXPECT_TRUE(fs::is_directory(output));
}
