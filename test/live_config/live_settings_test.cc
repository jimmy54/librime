//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <gtest/gtest.h>
#include <rime_api.h>
#include <rime_levers_api.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

class LiveSettingsTest : public testing::Test {
 protected:
  void SetUp() override {
    const auto root =
        fs::temp_directory_path() /
        ("rime-live-settings-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(root));
    root_ = root;
    shared_ = root / "shared";
    user_ = root / "user";
    ASSERT_TRUE(fs::create_directory(shared_));
    ASSERT_TRUE(fs::create_directory(user_));
    std::ofstream(shared_ / "default.yaml")
        << "config_version: '1'\n"
           "schema_list: [{schema: alpha}, {schema: beta}]\n"
           "switcher: {hotkeys: [F4]}\n";
    for (const auto* id : {"alpha", "beta"}) {
      std::ofstream(shared_ / (std::string(id) + ".schema.yaml"))
          << "schema: {schema_id: " << id << ", name: " << id
          << ", version: '1'}\n"
             "engine:\n"
             "  processors: [speller, selector, express_editor]\n"
             "  segmentors: [abc_segmentor, fallback_segmentor]\n"
             "  translators: [echo_translator]\n"
             "menu: {page_size: 5}\n";
    }
  }

  void TearDown() override {
    if (settings_)
      levers_->custom_settings_destroy(settings_);
    if (started_)
      api_->finalize();
    if (!root_.empty())
      fs::remove_all(root_);
  }

  void Start(bool deployer_only = false, bool wait_for_publication = true) {
    const auto shared = shared_.u8string();
    const auto user = user_.u8string();
    const char* modules[] = {"default", "levers", nullptr};
    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = shared.c_str();
    traits.user_data_dir = user.c_str();
    traits.app_name = "rime.live_config_test";
    traits.log_dir = "";
    traits.min_log_level = 2;
    traits.modules = modules;
    api_->setup(&traits);
    if (deployer_only)
      api_->deployer_initialize(&traits);
    else
      api_->initialize(&traits);
    started_ = true;
    auto* module = api_->find_module("levers");
    ASSERT_NE(nullptr, module);
    ASSERT_NE(nullptr, module->get_api);
    levers_ = reinterpret_cast<RimeLeversApi*>(module->get_api());
    ASSERT_NE(nullptr, levers_);
    if (!deployer_only && wait_for_publication)
      ASSERT_TRUE(WaitForPublication());
  }

  testing::AssertionResult WaitForPublication() {
    RIME_STRUCT(RimeLiveConfigStatus, status);
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    do {
      if (!api_->get_live_config_status(&status) || api_->is_maintenance_mode())
        return testing::AssertionFailure() << "动态服务不可用或进入维护模式";
      if (status.revision > revision_ && status.ready && !status.preparing &&
          !status.error[0]) {
        revision_ = status.revision;
        return testing::AssertionSuccess();
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return testing::AssertionFailure()
           << "等待版本 " << revision_ << " 后的发布超时，当前版本 "
           << status.revision << " 错误 " << status.error;
  }

  std::vector<std::string> Selected(RimeSwitcherSettings* switcher) {
    std::vector<std::string> ids;
    RimeSchemaList list{};
    EXPECT_TRUE(levers_->get_selected_schema_list(switcher, &list));
    for (size_t i = 0; i < list.size; ++i)
      ids.emplace_back(list.list[i].schema_id);
    levers_->schema_list_destroy(&list);
    return ids;
  }

  int PageSize(RimeConfig* config) {
    int size = 0;
    EXPECT_TRUE(api_->config_get_int(config, "menu/page_size", &size));
    return size;
  }

  int PublishedPageSize() {
    RimeConfig config{};
    EXPECT_TRUE(api_->schema_open("alpha", &config));
    int size = PageSize(&config);
    api_->config_close(&config);
    return size;
  }

  fs::path root_, shared_, user_;
  RimeApi* api_ = rime_get_api();
  RimeLeversApi* levers_ = nullptr;
  RimeCustomSettings* settings_ = nullptr;
  bool started_ = false;
  uint64_t revision_ = 0;
};

TEST_F(LiveSettingsTest, FirstSettingsReadWorksBeforeCreatingSession) {
  ASSERT_NO_FATAL_FAILURE(Start(false, false));
  settings_ = levers_->custom_settings_init("alpha.schema", "rime_test");
  EXPECT_FALSE(levers_->load_settings(settings_));
  RimeConfig borrowed{};
  ASSERT_TRUE(levers_->settings_get_config(settings_, &borrowed));
  EXPECT_EQ(5, PageSize(&borrowed));
}

TEST_F(LiveSettingsTest, SwitcherReadsPublishedDefaultsAndSavesSelection) {
  std::ofstream(user_ / "default.custom.yaml")
      << "patch: {switcher/hotkeys: [F8]}\n";
  ASSERT_NO_FATAL_FAILURE(Start());
  EXPECT_FALSE(fs::exists(user_ / "build" / "default.yaml"));
  auto* switcher = levers_->switcher_settings_init();
  settings_ = reinterpret_cast<RimeCustomSettings*>(switcher);
  ASSERT_TRUE(levers_->load_settings(settings_));
  EXPECT_EQ((std::vector<std::string>{"alpha", "beta"}), Selected(switcher));
  EXPECT_STREQ("F8", levers_->get_hotkeys(switcher));

  const char* chosen[] = {"beta"};
  ASSERT_TRUE(levers_->select_schemas(switcher, chosen, 1));
  ASSERT_TRUE(levers_->save_settings(settings_));
  ASSERT_TRUE(WaitForPublication());
  RimeSchemaList list{};
  ASSERT_TRUE(api_->get_schema_list(&list));
  EXPECT_EQ(1u, list.size);
  if (list.size)
    EXPECT_STREQ("beta", list.list[0].schema_id);
  api_->free_schema_list(&list);
  ASSERT_TRUE(levers_->load_settings(settings_));
  EXPECT_EQ(std::vector<std::string>{"beta"}, Selected(switcher));
  EXPECT_STREQ("F8", levers_->get_hotkeys(switcher));
}

TEST_F(LiveSettingsTest, SchemaSettingsBorrowAnIsolatedViewAndPublishPatch) {
  ASSERT_NO_FATAL_FAILURE(Start());
  EXPECT_FALSE(fs::exists(user_ / "build" / "alpha.schema.yaml"));
  const auto session = api_->create_session();
  ASSERT_NE(0u, session);
  ASSERT_TRUE(api_->set_input(session, "a"));
  settings_ = levers_->custom_settings_init("alpha.schema", "rime_test");
  // 沿用原接口语义，尚无定制文件时返回 False，但配置依然可读。
  EXPECT_FALSE(levers_->load_settings(settings_));
  RimeConfig borrowed{};
  ASSERT_TRUE(levers_->settings_get_config(settings_, &borrowed));
  EXPECT_EQ(5, PageSize(&borrowed));
  ASSERT_TRUE(api_->config_set_int(&borrowed, "menu/page_size", 4));
  EXPECT_EQ(5, PublishedPageSize());

  ASSERT_TRUE(levers_->customize_int(settings_, "menu/page_size", 7));
  ASSERT_TRUE(levers_->save_settings(settings_));
  EXPECT_FALSE(levers_->settings_is_modified(settings_));
  EXPECT_TRUE(fs::exists(user_ / "alpha.custom.yaml"));
  ASSERT_TRUE(WaitForPublication());
  EXPECT_EQ(7, PublishedPageSize());
  // 旧会话仍在组词。通知中打开全局设置也应读取新版本。
  struct LoadContext {
    RimeLeversApi* levers;
    RimeCustomSettings* settings;
  } context{levers_, settings_};
  api_->set_notification_handler(
      [](void* data, RimeSessionId, const char*, const char*) {
        auto& ctx = *static_cast<LoadContext*>(data);
        EXPECT_TRUE(ctx.levers->load_settings(ctx.settings));
      },
      &context);
  api_->set_option(session, "test_reload", True);
  api_->set_notification_handler(nullptr, nullptr);
  EXPECT_EQ(7, PageSize(&borrowed));
  EXPECT_STREQ("a", api_->get_input(session));
  EXPECT_TRUE(api_->destroy_session(session));
}

TEST_F(LiveSettingsTest, FailedPatchReplacementCanBeRetried) {
  ASSERT_NO_FATAL_FAILURE(Start());
  settings_ = levers_->custom_settings_init("auxiliary", "rime_test");
  ASSERT_TRUE(levers_->customize_int(settings_, "menu/page_size", 8));
  // 以同名目录阻止文件替换。即使测试进程有更高写权限，替换也会失败。
  const auto target = user_ / "auxiliary.custom.yaml";
  ASSERT_TRUE(fs::create_directory(target));
  EXPECT_FALSE(levers_->save_settings(settings_));
  EXPECT_TRUE(levers_->settings_is_modified(settings_));
  ASSERT_TRUE(fs::is_directory(target));
  ASSERT_TRUE(fs::remove(target));
  EXPECT_TRUE(levers_->save_settings(settings_));
  EXPECT_FALSE(levers_->settings_is_modified(settings_));
  EXPECT_TRUE(fs::is_regular_file(target));
}

TEST_F(LiveSettingsTest, DeployerOnlyReadsExistingFiles) {
  ASSERT_TRUE(fs::create_directory(user_ / "build"));
  std::ofstream(user_ / "build" / "default.yaml")
      << "schema_list: [{schema: beta}]\nswitcher: {hotkeys: [F6]}\n";
  ASSERT_NO_FATAL_FAILURE(Start(true));
  RIME_STRUCT(RimeLiveConfigStatus, status);
  EXPECT_FALSE(api_->get_live_config_status(&status));
  auto* switcher = levers_->switcher_settings_init();
  settings_ = reinterpret_cast<RimeCustomSettings*>(switcher);
  EXPECT_FALSE(levers_->load_settings(settings_));
  EXPECT_EQ(std::vector<std::string>{"beta"}, Selected(switcher));
  EXPECT_STREQ("F6", levers_->get_hotkeys(switcher));
}

}  // namespace
