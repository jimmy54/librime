//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <gtest/gtest.h>
#include <rime/key_table.h>
#include <rime/processor.h>
#include <rime_api.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr char kPatch[] = "luna_pinyin.custom.yaml";
constexpr char kPageSize[] = "menu/page_size";

class LiveConfigTest : public testing::Test {
 protected:
  static void SetUpTestSuite() {
    auto dir =
        fs::temp_directory_path() /
        ("rime-live-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(dir));
    root_ = dir;
    // 与 rime_deployer --build 使用同一任务，只构建一次词典。
    RIME_STRUCT(RimeTraits, base);
    auto user = root_.u8string();
    base.shared_data_dir = RIME_MINIMAL_DATA_DIR;
    base.user_data_dir = user.c_str();
    base.app_name = "rime.live_config_test";
    base.log_dir = "";
    base.min_log_level = 2;
    auto* api = rime_get_api();
    ASSERT_TRUE(RIME_API_AVAILABLE(api, get_live_config_status));
    api->setup(&base);
    api->deployer_initialize(&base);
    bool built = api->run_task("workspace_update");
    api->finalize();
    ASSERT_TRUE(built);
  }

  static void TearDownTestSuite() {
    if (!root_.empty())
      fs::remove_all(root_);
  }

  void SetUp() override {
    dir_ =
        root_ / testing::UnitTest::GetInstance()->current_test_info()->name();
    ASSERT_TRUE(fs::create_directory(dir_));
    fs::copy(root_ / "build", dir_ / "build", fs::copy_options::recursive);
    user_ = dir_.u8string();
    RIME_STRUCT_INIT(RimeTraits, traits_);
    traits_.shared_data_dir = RIME_MINIMAL_DATA_DIR;
    traits_.user_data_dir = user_.c_str();
    traits_.enable_live_config = True;
    api_->initialize(&traits_);
    ASSERT_TRUE(WaitForUpdate());
    ASSERT_EQ(5, PageSize());
  }

  void TearDown() override { api_->finalize(); }

  testing::AssertionResult WaitForUpdate(bool expect_success = true,
                                         int final_page_size = 0) {
    RIME_STRUCT(RimeLiveConfigStatus, status);
    auto deadline = std::chrono::steady_clock::now() + 10s;
    do {
      if (api_->get_live_config_status(&status) &&
          status.revision > revision_) {
        revision_ = status.revision;
        if (expect_success != (status.error[0] == '\0'))
          return testing::AssertionFailure()
                 << "版本 " << revision_ << " 更新状态不符，错误 "
                 << status.error;
        if (!final_page_size || PageSize() == final_page_size)
          return testing::AssertionSuccess();
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return testing::AssertionFailure()
           << "等待版本 " << revision_ << " 更新超时";
  }

  // 模拟编辑器的原子保存，所有写入都沿用同一修改时间。
  void Save(const char* name, const char* contents) {
    auto tmp = dir_ / "pending.tmp";
    std::ofstream out(tmp);
    out << contents;
    out.close();
    ASSERT_TRUE(out.good());
    fs::last_write_time(tmp, timestamp_);
    fs::rename(tmp, dir_ / name);
  }

  int PageSize(const char* schema = "luna_pinyin") {
    RimeConfig config{};
    if (!api_->schema_open(schema, &config))
      return -1;
    int size = -1;
    EXPECT_TRUE(api_->config_get_int(&config, kPageSize, &size));
    api_->config_close(&config);
    return size;
  }

  void TypeNi(RimeSessionId id) {
    ASSERT_NE(0u, id);
    ASSERT_TRUE(api_->process_key(id, 'n', 0));
    ASSERT_TRUE(api_->process_key(id, 'i', 0));
  }

  void ExpectCommit(RimeSessionId id, const std::string& expected) {
    RIME_STRUCT(RimeCommit, commit);
    ASSERT_TRUE(api_->get_commit(id, &commit));
    EXPECT_EQ(expected, commit.text);
    api_->free_commit(&commit);
    EXPECT_FALSE(api_->get_commit(id, &commit));
  }

  void ExpectSchema(RimeSessionId id, const char* schema, const char* name) {
    RIME_STRUCT(RimeStatus, status);
    ASSERT_TRUE(api_->get_status(id, &status));
    EXPECT_STREQ(schema, status.schema_id);
    EXPECT_STREQ(name, status.schema_name);
    api_->free_status(&status);
  }

  std::vector<std::string> SchemaList() {
    std::vector<std::string> result;
    RimeSchemaList schemas{};
    if (!api_->get_schema_list(&schemas)) {
      ADD_FAILURE() << "读取方案列表失败";
      return result;
    }
    for (size_t i = 0; i < schemas.size; ++i)
      result.emplace_back(schemas.list[i].schema_id);
    api_->free_schema_list(&schemas);
    return result;
  }

  void ExpectMenu(RimeSessionId id, int size) {
    EXPECT_STREQ("ni", api_->get_input(id));
    RIME_STRUCT(RimeContext, ctx);
    ASSERT_TRUE(api_->get_context(id, &ctx));
    EXPECT_EQ(size, ctx.menu.page_size);
    EXPECT_EQ(size, ctx.menu.num_candidates);
    if (ctx.menu.num_candidates > 0)
      EXPECT_STREQ("你", ctx.menu.candidates[0].text);
    api_->free_context(&ctx);
  }

  using Page = std::vector<std::pair<std::string, std::string>>;
  Page ReadPage(RimeSessionId id, int size, int number) {
    RIME_STRUCT(RimeContext, ctx);
    Page page;
    if (!api_->get_context(id, &ctx)) {
      ADD_FAILURE() << "读取候选失败";
      return page;
    }
    EXPECT_EQ(size, ctx.menu.page_size);
    EXPECT_EQ(number, ctx.menu.page_no);
    for (int i = 0; i < ctx.menu.num_candidates; ++i) {
      const auto& candidate = ctx.menu.candidates[i];
      page.emplace_back(candidate.text,
                        candidate.comment ? candidate.comment : "");
    }
    api_->free_context(&ctx);
    return page;
  }

  std::map<fs::path, fs::file_time_type> DictionaryTimes() {
    std::map<fs::path, fs::file_time_type> times;
    for (const auto& entry : fs::directory_iterator(dir_ / "build")) {
      if (entry.path().extension() == ".bin")
        times.emplace(entry.path(), entry.last_write_time());
    }
    return times;
  }

  inline static fs::path root_;
  RimeApi* api_ = rime_get_api();
  RimeTraits traits_{};
  std::string user_;
  fs::path dir_;
  fs::file_time_type timestamp_ = fs::file_time_type::clock::now();
  uint64_t revision_ = 0;
};

TEST_F(LiveConfigTest, AdoptsPageSizeBetweenCompositions) {
  const auto before = DictionaryTimes();
  ASSERT_FALSE(before.empty());
  auto a = api_->create_session();
  auto b = api_->create_session();
  api_->set_option(a, "private_mode", True);
  TypeNi(a);
  TypeNi(b);
  ExpectMenu(a, 5);
  RimeConfig old{};
  ASSERT_TRUE(api_->schema_open("luna_pinyin", &old));

  Save(kPatch, "patch:\n  menu/page_size: 7\n");
  auto update = WaitForUpdate();
  int previous = 0;
  EXPECT_TRUE(api_->config_get_int(&old, kPageSize, &previous));
  api_->config_close(&old);
  ASSERT_TRUE(update);
  EXPECT_EQ(5, previous);
  EXPECT_EQ(7, PageSize());
  EXPECT_EQ(5, PageSize("cangjie5"));
  ExpectMenu(a, 5);
  auto fresh = api_->create_session();
  TypeNi(fresh);
  ExpectMenu(fresh, 7);

  ASSERT_TRUE(api_->select_candidate(a, 0));
  // 旧的上屏结果尚未取走，此时即使继续输入，也不能切换版本。
  TypeNi(a);
  ExpectMenu(a, 5);
  RIME_STRUCT(RimeCommit, commit);
  ASSERT_TRUE(api_->get_commit(a, &commit));
  EXPECT_STREQ("你", commit.text);
  api_->free_commit(&commit);
  EXPECT_FALSE(api_->get_commit(a, &commit));
  api_->clear_composition(a);
  TypeNi(a);
  ExpectMenu(a, 7);
  EXPECT_TRUE(api_->get_option(a, "private_mode"));
  ExpectMenu(b, 5);
  api_->clear_composition(b);
  ASSERT_TRUE(api_->set_input(b, "ni"));
  ExpectMenu(b, 7);
  EXPECT_EQ(before, DictionaryTimes());
}

TEST_F(LiveConfigTest, DefaultsToLiveConfigAndChecksStatusSize) {
  RimeLiveConfigStatus status{};
  EXPECT_FALSE(api_->get_live_config_status(nullptr));
  EXPECT_FALSE(api_->get_live_config_status(&status));
  RIME_STRUCT_INIT(RimeLiveConfigStatus, status);
  --status.data_size;
  EXPECT_FALSE(api_->get_live_config_status(&status));
  RIME_STRUCT_INIT(RimeLiveConfigStatus, status);
  api_->finalize();
  // 旧头文件没有该字段，不能把其后的内存当成关闭开关。
  traits_.enable_live_config = RIME_LIVE_CONFIG_DISABLED;
  traits_.data_size =
      offsetof(RimeTraits, enable_live_config) - sizeof(traits_.data_size);
  api_->initialize(&traits_);
  EXPECT_TRUE(api_->get_live_config_status(&status));
  EXPECT_TRUE(status.ready);
  api_->finalize();
  RIME_STRUCT_INIT(RimeTraits, traits_);
  traits_.enable_live_config = RIME_LIVE_CONFIG_DISABLED;
  api_->initialize(&traits_);
  EXPECT_FALSE(api_->get_live_config_status(&status));
  EXPECT_NE(0u, api_->create_session());
}

TEST_F(LiveConfigTest, KeepsOpenSwitcherUntilNextActivation) {
  auto id = api_->create_session();
  ASSERT_TRUE(api_->process_key(id, XK_F4, 0));
  auto menu = ReadPage(id, 5, 0);
  ASSERT_FALSE(menu.empty());
  Save("default.custom.yaml", "patch: {menu/page_size: 7}\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(menu, ReadPage(id, 5, 0));
  ASSERT_TRUE(api_->process_key(id, XK_Escape, 0));
  ASSERT_TRUE(api_->process_key(id, XK_F4, 0));
  EXPECT_FALSE(ReadPage(id, 7, 0).empty());
}

TEST_F(LiveConfigTest, PreservesSecondPageAndMatchesCleanDeployment) {
  const char patch[] =
      "patch:\n"
      "  menu/page_size: 7\n"
      "  schema/name: 对照拼音\n"
      "  'punctuator/half_shape/,/commit': '★'\n"
      "  key_binder/bindings/+: [{when: always, accept: F6, toggle: "
      "full_shape}]\n";
  auto check_behavior = [&](RimeSessionId session) {
    ExpectSchema(session, "luna_pinyin", "对照拼音");
    ASSERT_TRUE(api_->process_key(session, ',', 0));
    ExpectCommit(session, "★");
    ASSERT_TRUE(api_->process_key(session, XK_F6, 0));
    EXPECT_TRUE(api_->get_option(session, "full_shape"));
  };
  auto id = api_->create_session();
  api_->set_option(id, "private_mode", True);
  TypeNi(id);
  ASSERT_TRUE(api_->change_page(id, False));
  auto old = ReadPage(id, 5, 1);
  ASSERT_EQ(5u, old.size());
  Save(kPatch, patch);
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(old, ReadPage(id, 5, 1));
  api_->clear_composition(id);
  TypeNi(id);
  auto first = ReadPage(id, 7, 0);
  ASSERT_TRUE(api_->change_page(id, False));
  auto second = ReadPage(id, 7, 1);
  ASSERT_EQ(7u, second.size());
  ASSERT_TRUE(api_->select_candidate_on_current_page(id, 1));
  RIME_STRUCT(RimeCommit, commit);
  ASSERT_TRUE(api_->get_commit(id, &commit));
  EXPECT_EQ(second[1].first, commit.text);
  api_->free_commit(&commit);
  check_behavior(id);

  // 同一份补丁在空目录完整部署，逐项比较两页的候选文本、注释和顺序。
  api_->finalize();
  dir_ /= "clean";
  ASSERT_TRUE(fs::create_directory(dir_));
  Save(kPatch, patch);
  user_ = dir_.u8string();
  traits_.user_data_dir = user_.c_str();
  traits_.enable_live_config = RIME_LIVE_CONFIG_DISABLED;
  api_->deployer_initialize(&traits_);
  ASSERT_TRUE(api_->run_task("workspace_update"));
  api_->initialize(&traits_);
  id = api_->create_session();
  api_->set_option(id, "private_mode", True);
  TypeNi(id);
  EXPECT_EQ(first, ReadPage(id, 7, 0));
  ASSERT_TRUE(api_->change_page(id, False));
  EXPECT_EQ(second, ReadPage(id, 7, 1));
  ASSERT_TRUE(api_->select_candidate_on_current_page(id, 1));
  ExpectCommit(id, second[1].first);
  check_behavior(id);
}

TEST_F(LiveConfigTest, BindsCachedSizeToLatestDeployedFile) {
  Save(kPatch, "patch: {menu/page_size: 7}\n");
  ASSERT_TRUE(WaitForUpdate());
  // 基线内容改变，页长未变，仍需更新缓存中的基线摘要。
  std::ofstream(dir_ / "build" / "luna_pinyin.schema.yaml", std::ios::app)
      << "\n# 基线更新\n";
  ASSERT_TRUE(WaitForUpdate());
  api_->finalize();
  Save(kPatch, "patch: [\n");
  api_->initialize(&traits_);
  revision_ = 0;
  ASSERT_TRUE(WaitForUpdate(false));
  EXPECT_EQ(7, PageSize());
  api_->finalize();
  std::ofstream(dir_ / "build" / "luna_pinyin.schema.yaml", std::ios::app)
      << "\n# 离线替换基线\n";
  api_->initialize(&traits_);
  revision_ = 0;
  ASSERT_TRUE(WaitForUpdate(false));
  EXPECT_EQ(5, PageSize());
}

TEST_F(LiveConfigTest, TracksChangesWithIdenticalTimestampsAndDeletion) {
  Save(kPatch, "patch:\n  menu/page_size: 7\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(7, PageSize());
  Save(kPatch, "patch:\n  menu/page_size: 9\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(9, PageSize());
  ASSERT_TRUE(fs::remove(dir_ / kPatch));
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(5, PageSize());
}

TEST_F(LiveConfigTest, ContinuesTypingAndIteratingDuringRepeatedSaves) {
  auto reading = api_->create_session();
  auto typing = api_->create_session();
  TypeNi(reading);
  RimeCandidateListIterator iter{};
  ASSERT_TRUE(api_->candidate_list_begin(reading, &iter));
  EXPECT_TRUE(api_->candidate_list_next(&iter));
  EXPECT_STREQ("你", iter.candidate.text);
  for (int i = 0; i < 30; ++i) {
    Save(kPatch, i % 2 ? "patch: {menu/page_size: 8, schema/name: 甲}\n"
                       : "patch: {menu/page_size: 6, schema/name: 乙}\n");
    EXPECT_FALSE(api_->is_maintenance_mode());
    EXPECT_TRUE(api_->process_key(typing, 'n', 0));
    std::this_thread::sleep_for(40ms);
    EXPECT_TRUE(api_->process_key(typing, 'i', 0));
    EXPECT_STREQ("ni", api_->get_input(typing));
    api_->clear_composition(typing);
  }
  Save(kPatch, "patch: {menu/page_size: 9, schema/name: 最终拼音}\n");
  auto ready = WaitForUpdate(true, 9);
  EXPECT_TRUE(api_->candidate_list_next(&iter));
  EXPECT_EQ(1, iter.index);
  api_->candidate_list_end(&iter);
  ASSERT_TRUE(ready);
  ExpectMenu(reading, 5);
  ExpectSchema(reading, "luna_pinyin", "朙月拼音");
  TypeNi(typing);
  ExpectMenu(typing, 9);
  ExpectSchema(typing, "luna_pinyin", "最终拼音");
}

TEST_F(LiveConfigTest, RebuildsDependentsOfIncludedDefaultPatch) {
  ASSERT_TRUE(fs::create_directory(dir_ / "settings"));
  Save("settings/pages.yaml", "values: {menu/page_size: 6}\n");
  Save("default.custom.yaml", "patch: {__include: 'settings/pages:/values'}\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(6, PageSize());
  EXPECT_EQ(6, PageSize("cangjie5"));

  // 方案内的显式覆盖优先于 default 的新值。
  Save(kPatch, "patch: {menu/page_size: 7}\n");
  ASSERT_TRUE(WaitForUpdate());
  Save("settings/pages.yaml", "values: {menu/page_size: 8}\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(7, PageSize());
  EXPECT_EQ(8, PageSize("cangjie5"));
  RimeConfig config{};
  ASSERT_TRUE(api_->config_open("default", &config));
  int size = 0;
  EXPECT_TRUE(api_->config_get_int(&config, kPageSize, &size));
  api_->config_close(&config);
  EXPECT_EQ(8, size);
}

TEST_F(LiveConfigTest, WritesToOpenHandleDoNotMutatePublishedConfig) {
  Save(kPatch, "patch: {menu/page_size: 7}\n");
  ASSERT_TRUE(WaitForUpdate());
  RimeConfig local{};
  ASSERT_TRUE(api_->config_open("luna_pinyin.schema", &local));
  EXPECT_TRUE(api_->config_set_int(&local, kPageSize, 9));
  int size = 0;
  EXPECT_TRUE(api_->config_get_int(&local, kPageSize, &size));
  EXPECT_EQ(9, size);
  EXPECT_EQ(7, PageSize());
  auto session = api_->create_session();
  TypeNi(session);
  ExpectMenu(session, 7);
  api_->config_close(&local);
}

TEST_F(LiveConfigTest, RejectsInvalidPageSizesAndAdoptsLastRapidSave) {
  Save(kPatch, "patch: {menu/page_size: 7}\n");
  ASSERT_TRUE(WaitForUpdate());
  for (const char* contents :
       {"patch: {menu/page_size: 0}\n", "patch: {menu/page_size: -1}\n",
        "patch: {menu/page_size: 11}\n", "patch: {menu/page_size: 3abc}\n"}) {
    SCOPED_TRACE(contents);
    Save(kPatch, contents);
    ASSERT_TRUE(WaitForUpdate(false));
    EXPECT_EQ(7, PageSize());
  }

  // 允许合并保存事件，也允许完成部分中间版本。只要求最后一次保存生效。
  Save(kPatch, "patch: {menu/page_size: 6}\n");
  Save(kPatch, "patch: {menu/page_size: 8}\n");
  Save(kPatch, "patch: {menu/page_size: 9}\n");
  ASSERT_TRUE(WaitForUpdate(true, 9));
}

TEST_F(LiveConfigTest, FailedCacheWriteKeepsLastPublishedPageSize) {
  auto cache = dir_ / "build" / ".live-config";
  // 即使测试进程有管理员权限，也无法将普通文件重命名为已有的目录。
  if (fs::is_regular_file(cache))
    fs::rename(cache, dir_ / "old-cache");
  ASSERT_TRUE(fs::create_directory(cache));
  Save(kPatch, "patch: {menu/page_size: 7}\n");
  ASSERT_TRUE(WaitForUpdate(false));
  EXPECT_EQ(5, PageSize());
  ASSERT_TRUE(fs::remove(cache));
  Save(kPatch, "patch: {menu/page_size: 8}\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(8, PageSize());
  EXPECT_TRUE(fs::is_regular_file(cache));
}

TEST_F(LiveConfigTest, RejectsBrokenOrMixedPatchesAndRecovers) {
  Save(kPatch, "patch:\n  menu/page_size: 7\n");
  ASSERT_TRUE(WaitForUpdate());
  Save(kPatch, "patch:\n  menu/page_size: [\n");
  ASSERT_TRUE(WaitForUpdate(false));
  EXPECT_EQ(7, PageSize());
  std::this_thread::sleep_for(800ms);
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  EXPECT_EQ(revision_, status.revision);

  // 源文件仍损坏，重启后应能直接使用上次成功的版本。
  api_->finalize();
  api_->initialize(&traits_);
  EXPECT_EQ(7, PageSize());
  revision_ = 0;
  ASSERT_TRUE(WaitForUpdate(false));
  EXPECT_EQ(7, PageSize());
  Save(kPatch, "patch:\n  menu/page_size: 8\n  speller/alphabet: [abc]\n");
  ASSERT_TRUE(WaitForUpdate(false));
  EXPECT_EQ(7, PageSize());
  Save(kPatch, "patch:\n  menu/page_size: 6\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(6, PageSize());
}

TEST_F(LiveConfigTest, AdoptsInheritedBindingsAndPunctuationAfterCommit) {
  const auto before = DictionaryTimes();
  ASSERT_FALSE(before.empty());
  auto id = api_->create_session();
  api_->set_option(id, "private_mode", True);
  api_->set_property(id, "client", "editor");
  TypeNi(id);
  ASSERT_TRUE(api_->change_page(id, False));
  auto second = ReadPage(id, 5, 1);
  ASSERT_EQ(5u, second.size());
  const char comma[] = "punctuator/half_shape/,/commit";
  RimeConfig old{};
  ASSERT_TRUE(api_->schema_open("luna_pinyin", &old));
  Save("default.custom.yaml",
       "patch:\n"
       "  menu/page_size: 7\n"
       "  'punctuator/half_shape/,/commit': '※'\n"
       "  key_binder/bindings/+: [{when: always, accept: F6, toggle: "
       "full_shape}]\n");
  auto ready = WaitForUpdate();
  char value[64]{};
  EXPECT_TRUE(api_->config_get_string(&old, comma, value, sizeof(value)));
  EXPECT_STREQ("，", value);
  api_->config_close(&old);
  ASSERT_TRUE(ready);
  EXPECT_EQ(second, ReadPage(id, 5, 1));

  auto fresh = api_->create_session();
  api_->set_option(fresh, "private_mode", True);
  ASSERT_TRUE(api_->process_key(fresh, ',', 0));
  ExpectCommit(fresh, "※");
  TypeNi(fresh);
  ExpectMenu(fresh, 7);

  // 正在翻页的会话仍按旧页长选词，待取上屏期间也不能提前更换按键绑定。
  ASSERT_TRUE(api_->select_candidate_on_current_page(id, 1));
  api_->set_option(id, "full_shape", True);
  api_->process_key(id, XK_F6, 0);
  EXPECT_TRUE(api_->get_option(id, "full_shape"));
  ExpectCommit(id, second[1].first);
  ASSERT_TRUE(api_->process_key(id, XK_F6, 0));
  EXPECT_FALSE(api_->get_option(id, "full_shape"));
  EXPECT_TRUE(api_->get_option(id, "private_mode"));
  EXPECT_TRUE(api_->get_property(id, "client", value, sizeof(value)));
  EXPECT_STREQ("editor", value);
  ASSERT_TRUE(api_->process_key(id, ',', 0));
  ExpectCommit(id, "※");
  TypeNi(id);
  ExpectMenu(id, 7);
  EXPECT_EQ(before, DictionaryTimes());
}

TEST_F(LiveConfigTest, PreservesCommitHistoryAndAsciiModeAcrossReload) {
  auto id = api_->create_session();
  auto ascii = api_->create_session();
  api_->set_option(id, "private_mode", True);
  api_->set_option(ascii, "ascii_mode", True);
  // 数字由客户端处理，历史中应保留透传记录，确保小数点仍按数字分隔符处理。
  ASSERT_FALSE(api_->process_key(id, '3', 0));
  Save(kPatch,
       "patch:\n"
       "  schema/name: 动态拼音\n"
       "  punctuator/digit_separator_action: commit\n"
       "  'punctuator/half_shape/./commit': '★'\n");
  ASSERT_TRUE(WaitForUpdate());
  ASSERT_TRUE(api_->process_key(id, '.', 0));
  ExpectCommit(id, ".");
  ExpectSchema(id, "luna_pinyin", "动态拼音");
  ASSERT_TRUE(api_->process_key(id, '.', 0));
  ExpectCommit(id, "★");
  api_->process_key(ascii, XK_F7, 0);
  ExpectSchema(ascii, "luna_pinyin", "动态拼音");
  EXPECT_TRUE(api_->get_option(ascii, "ascii_mode"));
}

TEST_F(LiveConfigTest, AdoptsSchemaListAtIdleAndRebuildsSwitcher) {
  const auto before = DictionaryTimes();
  const std::vector<std::string> original{"luna_pinyin", "cangjie5"};
  const std::vector<std::string> reordered{"cangjie5", "luna_pinyin"};
  EXPECT_EQ(original, SchemaList());
  auto id = api_->create_session();
  api_->set_option(id, "private_mode", True);
  ASSERT_TRUE(api_->process_key(id, XK_F4, 0));
  auto menu = ReadPage(id, 5, 0);
  ASSERT_FALSE(menu.empty());
  Save("default.custom.yaml",
       "patch:\n"
       "  schema_list: [{schema: cangjie5}, {schema: luna_pinyin}]\n"
       "  switcher/hotkeys: [F8]\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(reordered, SchemaList());
  EXPECT_EQ(menu, ReadPage(id, 5, 0));
  ExpectSchema(api_->create_session(), "cangjie5", "倉頡五代");
  ASSERT_TRUE(api_->process_key(id, XK_Escape, 0));
  ASSERT_TRUE(api_->process_key(id, XK_F8, 0));
  EXPECT_FALSE(ReadPage(id, 5, 0).empty());
  ASSERT_TRUE(api_->process_key(id, XK_Escape, 0));
  ExpectSchema(id, "luna_pinyin", "朙月拼音");

  // 仓颉依赖朙月拼音的词典。移出可选方案后，依赖关系不能使旧方案继续被选中。
  TypeNi(id);
  Save("default.custom.yaml", "patch: {schema_list: [{schema: cangjie5}]}\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(std::vector<std::string>{"cangjie5"}, SchemaList());
  ExpectSchema(id, "luna_pinyin", "朙月拼音");
  ExpectMenu(id, 5);
  api_->clear_composition(id);
  ASSERT_TRUE(api_->process_key(id, ',', 0));
  ExpectCommit(id, "，");
  ExpectSchema(id, "cangjie5", "倉頡五代");
  EXPECT_TRUE(api_->get_option(id, "private_mode"));

  ASSERT_TRUE(fs::remove(dir_ / "default.custom.yaml"));
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(original, SchemaList());
  // 自动回退不能覆盖用户的默认方案偏好。
  ExpectSchema(api_->create_session(), "luna_pinyin", "朙月拼音");
  EXPECT_EQ(before, DictionaryTimes());
}

TEST_F(LiveConfigTest, RejectsInvalidSchemasAndBrokenIndexChangesAsOneBatch) {
  const auto before = DictionaryTimes();
  Save(kPatch,
       "patch:\n"
       "  schema/name: 有效拼音\n"
       "  'punctuator/half_shape/,/commit': '★'\n");
  ASSERT_TRUE(WaitForUpdate());
  for (const auto* input :
       {"patch: {schema_list: []}\n",
        "patch: {schema_list: [{schema: cangjie5, case: false}]}\n",
        "patch: {schema_list: [{schema: missing}]}\n"}) {
    SCOPED_TRACE(input);
    Save("default.custom.yaml", input);
    ASSERT_TRUE(WaitForUpdate(false));
    EXPECT_EQ((std::vector<std::string>{"luna_pinyin", "cangjie5"}),
              SchemaList());
  }
  ASSERT_TRUE(fs::remove(dir_ / "default.custom.yaml"));
  ASSERT_TRUE(WaitForUpdate());
  for (const auto* input :
       {"patch: {schema/name: 无效拼音, speller/algebra: [invalid]}\n",
        "patch: {schema/name: 无效拼音, cangjie/dictionary: missing}\n"}) {
    SCOPED_TRACE(input);
    Save(kPatch, input);
    ASSERT_TRUE(WaitForUpdate(false));
    ExpectSchema(api_->create_session(), "luna_pinyin", "有效拼音");
  }
  // 保持无效源文件并重启，必须恢复整棵已发布的配置树。
  api_->finalize();
  api_->initialize(&traits_);
  auto id = api_->create_session();
  ExpectSchema(id, "luna_pinyin", "有效拼音");
  revision_ = 0;
  ASSERT_TRUE(WaitForUpdate(false));
  api_->set_option(id, "private_mode", True);
  ASSERT_TRUE(api_->process_key(id, ',', 0));
  ExpectCommit(id, "★");
  ASSERT_TRUE(fs::remove(dir_ / kPatch));
  ASSERT_TRUE(WaitForUpdate());
  ASSERT_TRUE(api_->process_key(id, ',', 0));
  ExpectCommit(id, "，");
  ExpectSchema(id, "luna_pinyin", "朙月拼音");
  EXPECT_EQ(before, DictionaryTimes());
}

TEST_F(LiveConfigTest, LetsOldEngineUndoLearningBeforeReload) {
  auto id = api_->create_session();
  ASSERT_FALSE(api_->get_option(id, "private_mode"));
  TypeNi(id);
  auto first = ReadPage(id, 5, 0);
  ASSERT_EQ(5u, first.size());
  ASSERT_TRUE(api_->select_candidate(id, 3));
  ExpectCommit(id, first[3].first);
  Save(kPatch, "patch: {schema/name: 更新后拼音}\n");
  ASSERT_TRUE(WaitForUpdate());
  ExpectSchema(id, "luna_pinyin", "朙月拼音");
  // 退格必须到达拥有学习事务的引擎。下一次输入才能切换并检查排序已恢复。
  EXPECT_FALSE(api_->process_key(id, XK_BackSpace, 0));
  ExpectSchema(id, "luna_pinyin", "朙月拼音");
  TypeNi(id);
  ExpectSchema(id, "luna_pinyin", "更新后拼音");
  EXPECT_EQ(first, ReadPage(id, 5, 0));
}

TEST_F(LiveConfigTest, FinishesHeldChordEvenWithoutVisibleComposition) {
  auto id = api_->create_session();
  api_->set_option(id, "private_mode", True);
  Save(kPatch,
       "patch:\n"
       "  'engine/processors/@before 0': chord_composer\n"
       "  chord_composer/alphabet: '{space}'\n");
  ASSERT_TRUE(WaitForUpdate());
  // 单独按住空格时经典并击器不显示组字，只有组件本身知道还有按键待释放。
  ASSERT_TRUE(api_->process_key(id, XK_space, 0));
  EXPECT_TRUE(api_->get_option(id, "_chord_typing"));
  EXPECT_STREQ("", api_->get_input(id));
  Save(kPatch, "patch: {schema/name: 退出并击}\n");
  ASSERT_TRUE(WaitForUpdate());
  ASSERT_TRUE(api_->process_key(id, XK_space, kReleaseMask));
  ExpectCommit(id, " ");
  TypeNi(id);
  ExpectSchema(id, "luna_pinyin", "退出并击");
  EXPECT_FALSE(api_->get_option(id, "_chord_typing"));
  ExpectMenu(id, 5);
}

TEST_F(LiveConfigTest, WaitsForIteratorAndProtectsBorrowedInput) {
  auto id = api_->create_session();
  api_->set_option(id, "private_mode", True);
  TypeNi(id);
  RimeCandidateListIterator iter{};
  ASSERT_TRUE(api_->candidate_list_begin(id, &iter));
  EXPECT_TRUE(api_->candidate_list_next(&iter));
  Save(kPatch, "patch: {schema/name: 更新后拼音}\n");
  auto ready = WaitForUpdate();
  api_->clear_composition(id);
  EXPECT_FALSE(api_->candidate_list_next(&iter));
  EXPECT_TRUE(api_->set_input(id, "ni"));
  ExpectSchema(id, "luna_pinyin", "朙月拼音");
  api_->candidate_list_end(&iter);
  ASSERT_TRUE(ready);
  api_->clear_composition(id);
  ASSERT_TRUE(api_->set_input(id, api_->get_input(id)));
  ExpectSchema(id, "luna_pinyin", "更新后拼音");
  TypeNi(id);
  ExpectMenu(id, 5);
  ASSERT_TRUE(api_->candidate_list_begin(id, &iter));
  EXPECT_TRUE(api_->destroy_session(id));
  EXPECT_FALSE(api_->candidate_list_next(&iter));
  api_->candidate_list_end(&iter);
}

TEST_F(LiveConfigTest, RejectsDamagedCacheEvenIfYamlStillParses) {
  Save(kPatch, "patch: {schema/name: 缓存拼音, menu/page_size: 7}\n");
  ASSERT_TRUE(WaitForUpdate());
  api_->finalize();
  auto cache = dir_ / "build" / ".live-config";
  std::ifstream in(cache);
  std::string text((std::istreambuf_iterator<char>(in)), {});
  in.close();
  const std::string name = "缓存拼音";
  auto pos = text.find(name);
  ASSERT_NE(std::string::npos, pos);
  text.replace(pos, name.size(), "损坏拼音");
  std::ofstream(cache) << text;
  Save(kPatch, "patch: [\n");
  api_->initialize(&traits_);
  revision_ = 0;
  ASSERT_TRUE(WaitForUpdate(false));
  ExpectSchema(api_->create_session(), "luna_pinyin", "朙月拼音");
  EXPECT_EQ(5, PageSize());
}

TEST_F(LiveConfigTest, RestoresDefaultAndDependentSchemasAsOneVersion) {
  Save("default.custom.yaml",
       "patch:\n"
       "  schema_list: [{schema: cangjie5}, {schema: luna_pinyin}]\n"
       "  'punctuator/half_shape/,/commit': '◆'\n"
       "  menu/page_size: 7\n");
  ASSERT_TRUE(WaitForUpdate());
  Save(kPatch, "patch: {menu/page_size: 8, schema/name: 缓存拼音}\n");
  ASSERT_TRUE(WaitForUpdate());
  api_->finalize();
  Save("default.custom.yaml", "patch: [\n");
  api_->initialize(&traits_);
  revision_ = 0;
  ASSERT_TRUE(WaitForUpdate(false));
  EXPECT_EQ((std::vector<std::string>{"cangjie5", "luna_pinyin"}),
            SchemaList());
  EXPECT_EQ(7, PageSize("cangjie5"));
  EXPECT_EQ(8, PageSize());
  auto id = api_->create_session();
  ExpectSchema(id, "cangjie5", "倉頡五代");
  ASSERT_TRUE(api_->select_schema(id, "luna_pinyin"));
  ExpectSchema(id, "luna_pinyin", "缓存拼音");
  ASSERT_TRUE(api_->process_key(id, ',', 0));
  ExpectCommit(id, "◆");
}

TEST_F(LiveConfigTest, ChecksComponentTypesAndRecoversMissingReverseIndex) {
  auto id = api_->create_session();
  for (auto invalid :
       {"patch: {'engine/processors/@before 0': unknown_processor}\n",
        "patch: {'engine/processors/@before 0': abc_segmentor}\n",
        "patch: {recognizer/patterns/test: '['}\n"}) {
    SCOPED_TRACE(invalid);
    Save(kPatch, invalid);
    ASSERT_TRUE(WaitForUpdate(false));
    TypeNi(id);
    ExpectMenu(id, 5);
    api_->clear_composition(id);
  }
  const auto original = dir_ / "build" / "luna_pinyin.reverse.bin";
  const auto moved = dir_ / "held.reverse.bin";
  fs::rename(original, moved);
  Save(kPatch, "patch: {schema/name: 索引就绪}\n");
  ASSERT_TRUE(WaitForUpdate(false));
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  EXPECT_NE(std::string::npos,
            std::string(status.error).find("luna_pinyin.reverse.bin"));
  ExpectSchema(id, "luna_pinyin", "朙月拼音");
  fs::rename(moved, original);
  ASSERT_TRUE(WaitForUpdate());
  TypeNi(id);
  ExpectSchema(id, "luna_pinyin", "索引就绪");
  ExpectMenu(id, 5);
}

TEST_F(LiveConfigTest, FiltersSchemaCasesAndLoadsDefaultAsciiBindings) {
  auto id = api_->create_session();
  auto shift = [&] {
    api_->process_key(id, XK_Shift_L, 0);
    api_->process_key(id, XK_Shift_L, kReleaseMask);
  };
  shift();
  EXPECT_TRUE(api_->get_option(id, "ascii_mode"));
  api_->set_option(id, "ascii_mode", False);
  Save("default.custom.yaml",
       "patch:\n"
       "  mode/show: false\n"
       "  schema_list: [{schema: luna_pinyin, case: [mode/show]}, "
       "{schema: cangjie5}]\n"
       "  ascii_composer/switch_key/Shift_L: noop\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(std::vector<std::string>{"cangjie5"}, SchemaList());
  shift();
  ExpectSchema(id, "cangjie5", "倉頡五代");
  EXPECT_FALSE(api_->get_option(id, "ascii_mode"));
  ASSERT_TRUE(fs::remove(dir_ / "default.custom.yaml"));
  ASSERT_TRUE(WaitForUpdate());
  shift();
  EXPECT_TRUE(api_->get_option(id, "ascii_mode"));
}

TEST_F(LiveConfigTest, ManualSchemaSwitchToleratesMissingDictionary) {
  // 手动选择允许加载列表之外的已部署方案。缺词库时仍应能切回可用方案。
  Save("build/incomplete.schema.yaml",
       "schema: {schema_id: incomplete, name: 缺少词库}\n"
       "engine: {translators: [script_translator]}\n"
       "translator: {dictionary: absent, enable_user_dict: false}\n");
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ASSERT_TRUE(api_->select_schema(id, "incomplete"));
  ExpectSchema(id, "incomplete", "缺少词库");
  ASSERT_TRUE(api_->select_schema(id, "luna_pinyin"));
  TypeNi(id);
  ExpectMenu(id, 5);
}

TEST_F(LiveConfigTest, MissingPublishedPrismAbortsOnlyNewEngine) {
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  Save(kPatch, "patch: {schema/name: 新拼音, translator/prism: new_pinyin}\n");
  ASSERT_TRUE(WaitForUpdate());
  // 模拟发布完成后、会话首次映射新 Prism 之前文件丢失。
  fs::path prism;
  for (const auto& entry :
       fs::recursive_directory_iterator(dir_ / "build" / ".live-index")) {
    if (entry.path().filename() == "new_pinyin.prism.bin")
      prism = entry.path();
  }
  ASSERT_FALSE(prism.empty());
  ASSERT_TRUE(fs::remove(prism));
  // 旧会话保留原引擎，新会话回退到部署基线。
  for (auto session : {id, api_->create_session()}) {
    TypeNi(session);
    ExpectSchema(session, "luna_pinyin", "朙月拼音");
    ExpectMenu(session, 5);
  }
}

TEST_F(LiveConfigTest, FailedEngineConstructionKeepsOldSessionUsable) {
  class FailedProcessor : public rime::Processor::Component {
   public:
    rime::Processor* Create(const rime::Ticket&) override {
      ++attempts;
      return nullptr;
    }
    int attempts = 0;
  };
  api_->finalize();
  auto factory = new FailedProcessor;
  rime::Registry::instance().Register("failed_processor", factory);
  api_->initialize(&traits_);
  revision_ = 0;
  ASSERT_TRUE(WaitForUpdate());
  auto id = api_->create_session();
  api_->set_option(id, "private_mode", True);
  const char invalid[] =
      "patch: {schema/name: 失败拼音, engine/processors: [failed_processor]}\n";
  Save(kPatch, invalid);
  // 注册类型正确，后台不会调用工厂。失败发生在真实的会话切换边界。
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(0, factory->attempts);
  TypeNi(id);
  ExpectSchema(id, "luna_pinyin", "朙月拼音");
  ExpectMenu(id, 5);
  ASSERT_TRUE(api_->select_candidate(id, 0));
  ExpectCommit(id, "你");
  TypeNi(id);
  EXPECT_EQ(1, factory->attempts);
  api_->clear_composition(id);
  auto fresh = api_->create_session();
  TypeNi(fresh);
  ExpectSchema(fresh, "luna_pinyin", "朙月拼音");
  ExpectMenu(fresh, 5);
  EXPECT_EQ(2, factory->attempts);
  Save(kPatch, "patch: {schema/name: 恢复拼音}\n");
  ASSERT_TRUE(WaitForUpdate());
  TypeNi(id);
  ExpectSchema(id, "luna_pinyin", "恢复拼音");
  EXPECT_TRUE(api_->get_option(id, "private_mode"));
  ExpectMenu(id, 5);

  Save(kPatch, invalid);
  ASSERT_TRUE(WaitForUpdate());
  api_->finalize();
  rime::Registry::instance().Register("failed_processor", new FailedProcessor);
  Save(kPatch, "patch: [\n");
  api_->initialize(&traits_);
  revision_ = 0;
  ASSERT_TRUE(WaitForUpdate(false));
  auto restarted = api_->create_session();
  TypeNi(restarted);
  ExpectSchema(restarted, "luna_pinyin", "朙月拼音");
  ExpectMenu(restarted, 5);
}

TEST_F(LiveConfigTest, ReloadsConditionalReverseLookupFilter) {
  auto id = api_->create_session();
  api_->set_option(id, "private_mode", True);
  api_->set_option(id, "show_codes", True);
  TypeNi(id);
  auto old = ReadPage(id, 5, 0);
  ASSERT_EQ(5u, old.size());
  Save(kPatch,
       "patch:\n"
       "  'engine/filters/@0': {name: reverse_lookup_filter@cangjie_lookup, "
       "when: show_codes}\n"
       "  cangjie_lookup/tags: [abc]\n"
       "  cangjie_lookup/overwrite_comment: true\n"
       "  cangjie_lookup/comment_format: []\n");
  ASSERT_TRUE(WaitForUpdate());
  EXPECT_EQ(old, ReadPage(id, 5, 0));
  api_->clear_composition(id);
  TypeNi(id);
  auto changed = ReadPage(id, 5, 0);
  ASSERT_EQ(old.size(), changed.size());
  EXPECT_EQ("你", changed.front().first);
  EXPECT_EQ("onf", changed.front().second);
  api_->set_option(id, "show_codes", False);
  EXPECT_EQ(old, ReadPage(id, 5, 0));
}

TEST_F(LiveConfigTest, CancelledChordDoesNotBlockLaterUpdates) {
  Save(kPatch,
       "patch:\n"
       "  'engine/processors/@before 0': {name: chord_composer, "
       "when: enable_chord}\n"
       "  chord_composer/alphabet: '{space}'\n");
  ASSERT_TRUE(WaitForUpdate());
  auto ascii = api_->create_session();
  auto disabled = api_->create_session();
  auto aborted = api_->create_session();
  for (auto id : {ascii, disabled, aborted}) {
    api_->set_option(id, "enable_chord", True);
    ASSERT_TRUE(api_->process_key(id, XK_space, 0));
    EXPECT_STREQ("", api_->get_input(id));
  }
  api_->set_option(ascii, "ascii_mode", True);
  api_->process_key(ascii, XK_space, kReleaseMask);
  api_->set_option(ascii, "ascii_mode", False);
  api_->set_option(disabled, "enable_chord", False);
  api_->process_key(disabled, XK_space, kReleaseMask);
  api_->clear_composition(aborted);
  Save(kPatch, "patch: {schema/name: 已取消并击}\n");
  ASSERT_TRUE(WaitForUpdate());
  for (auto id : {ascii, disabled, aborted}) {
    RIME_STRUCT(RimeCommit, commit);
    EXPECT_FALSE(api_->get_commit(id, &commit));
    TypeNi(id);
    ExpectSchema(id, "luna_pinyin", "已取消并击");
    ExpectMenu(id, 5);
  }
}

TEST_F(LiveConfigTest, DeferredStreamingKeyCanFinishOrBeCancelled) {
  Save(kPatch,
       "patch:\n"
       "  'engine/processors/@before 0': streaming_chord_processor\n"
       "  streaming_chord/key_map/space: A\n");
  ASSERT_TRUE(WaitForUpdate());
  auto held = api_->create_session();
  auto aborted = api_->create_session();
  for (auto id : {held, aborted}) {
    ASSERT_TRUE(api_->process_key(id, XK_space, 0));
    EXPECT_STREQ("", api_->get_input(id));
  }
  Save(kPatch, "patch: {schema/name: 结束串流并击}\n");
  ASSERT_TRUE(WaitForUpdate());
  api_->clear_composition(aborted);
  ASSERT_TRUE(api_->process_key(held, XK_space, kReleaseMask));
  ExpectCommit(held, " ");
  for (auto id : {held, aborted}) {
    TypeNi(id);
    ExpectSchema(id, "luna_pinyin", "结束串流并击");
    ExpectMenu(id, 5);
  }
}

}  // namespace

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
