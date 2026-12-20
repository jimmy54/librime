//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <gtest/gtest.h>
#include <rime/key_table.h>
#include <rime_api.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

class LiveUserDbTest : public testing::Test {
 protected:
  void SetUp() override {
    auto root =
        fs::temp_directory_path() /
        ("rime-userdb-live-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(root));
    root_ = root;
    user_ = root_ / "user";
    shared_ = root_ / "shared";
    ASSERT_TRUE(fs::create_directory(user_));
    ASSERT_TRUE(fs::create_directory(shared_));
    user_path_ = user_.u8string();
    shared_path_ = shared_.u8string();
    Save(shared_ / "default.yaml",
         "config_version: '1'\nschema_list: [{schema: demo}]\n");
    Save(shared_ / "demo.schema.yaml",
         "schema: {schema_id: demo, name: 示例, version: '1'}\n"
         "engine:\n"
         "  processors: [speller, selector, express_editor]\n"
         "  segmentors: [abc_segmentor, fallback_segmentor]\n"
         "  translators: [table_translator@extra]\n"
         "extra: {dictionary: demo, enable_sentence: false, enable_completion: "
         "false}\n"
         "speller: {alphabet: abcdefghijklmnopqrstuvwxyz}\n");
    Save(shared_ / "demo.dict.yaml",
         "---\nname: demo\nversion: "
         "'1'\n...\n甲\tm\t100\n乙\tm\t50\n丙\tm\t10\n");
  }

  void TearDown() override {
    if (running_)
      api_->finalize();
    if (!root_.empty())
      fs::remove_all(root_);
  }

  void Save(const fs::path& file, const std::string& value) {
    auto tmp = root_ / "save.tmp";
    std::ofstream out(tmp, std::ios::binary);
    out << value;
    out.close();
    ASSERT_TRUE(out.good());
    fs::rename(tmp, file);
  }

  void Bind(const std::string& name, const std::string& db_class = "userdb") {
    Save(user_ / "demo.custom.yaml", "patch: {extra/user_dict: '" + name +
                                         "', extra/db_class: '" + db_class +
                                         "'}\n");
  }

  void Start() {
    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = shared_path_.c_str();
    traits.user_data_dir = user_path_.c_str();
    traits.enable_live_config = True;
    traits.log_dir = "";
    traits.min_log_level = 2;
    traits.app_name = "rime.live_config_test";
    api_->setup(&traits);
    api_->initialize(&traits);
    running_ = true;
    revision_ = 0;
  }

  testing::AssertionResult Wait(bool success = true) {
    RIME_STRUCT(RimeLiveConfigStatus, status);
    auto deadline = std::chrono::steady_clock::now() + 10s;
    do {
      if (!api_->get_live_config_status(&status) || api_->is_maintenance_mode())
        return testing::AssertionFailure() << "动态模式不可用";
      if (status.revision > revision_ && !status.preparing) {
        revision_ = status.revision;
        if (status.ready && (success == !status.error[0]))
          return testing::AssertionSuccess();
        return testing::AssertionFailure()
               << "版本 " << revision_ << " 错误 " << status.error;
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return testing::AssertionFailure()
           << "等待版本 " << revision_ << " 后的检查超时";
  }

  void Type(RimeSessionId id, const char* expected) {
    ASSERT_NE(0u, id);
    api_->clear_composition(id);
    ASSERT_TRUE(api_->process_key(id, 'm', 0));
    RIME_STRUCT(RimeContext, ctx);
    ASSERT_TRUE(api_->get_context(id, &ctx));
    EXPECT_GT(ctx.menu.num_candidates, 0);
    if (ctx.menu.num_candidates)
      EXPECT_STREQ(expected, ctx.menu.candidates[0].text);
    api_->free_context(&ctx);
  }

  void Select(RimeSessionId id, int index, const char* expected) {
    ASSERT_TRUE(api_->select_candidate_on_current_page(id, index));
    RIME_STRUCT(RimeCommit, commit);
    ASSERT_TRUE(api_->get_commit(id, &commit));
    EXPECT_STREQ(expected, commit.text);
    api_->free_commit(&commit);
    EXPECT_FALSE(api_->get_commit(id, &commit));
  }

  RimeApi* api_ = rime_get_api();
  fs::path root_, user_, shared_;
  std::string user_path_, shared_path_;
  uint64_t revision_ = 0;
  bool running_ = false;
};

TEST_F(LiveUserDbTest, KeepsLearningWithItsOriginalDatabaseAcrossSessions) {
  Bind("first");
  Start();
  ASSERT_TRUE(Wait());
  EXPECT_FALSE(fs::exists(user_ / "first.userdb"));
  auto old = api_->create_session();
  Type(old, "甲");
  Bind("second");
  ASSERT_TRUE(Wait());
  EXPECT_FALSE(fs::exists(user_ / "second.userdb"));
  auto current = api_->create_session();
  Type(current, "甲");
  Select(old, 1, "乙");
  Select(current, 2, "丙");
  ASSERT_TRUE(api_->destroy_session(old));
  ASSERT_TRUE(api_->destroy_session(current));
  auto reader = api_->create_session();
  Type(reader, "丙");
  Bind("first");
  ASSERT_TRUE(Wait());
  Type(reader, "乙");
  Bind("second");
  ASSERT_TRUE(Wait());
  Type(reader, "丙");
  EXPECT_TRUE(fs::is_directory(user_ / "first.userdb"));
  EXPECT_TRUE(fs::is_directory(user_ / "second.userdb"));
}

TEST_F(LiveUserDbTest, AllowsUndoBeforeChangingDatabase) {
  Bind("one");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  Type(id, "甲");
  Select(id, 1, "乙");
  Bind("two");
  ASSERT_TRUE(Wait());
  EXPECT_FALSE(api_->process_key(id, XK_BackSpace, 0));
  EXPECT_FALSE(fs::exists(user_ / "two.userdb"));
  Type(id, "甲");
  EXPECT_TRUE(fs::is_directory(user_ / "two.userdb"));
  Bind("one");
  ASSERT_TRUE(Wait());
  Type(id, "甲");
}

TEST_F(LiveUserDbTest, SharesOneConnectionForLevelDbAliases) {
  Bind("same");
  Start();
  ASSERT_TRUE(Wait());
  auto original = api_->create_session();
  Type(original, "甲");
  Select(original, 1, "乙");
  Bind("same", "leveldb");
  ASSERT_TRUE(Wait());
  // 两种后端打开同一个目录。打开第二个连接会与当前进程持有的锁冲突。
  auto other = api_->create_session();
  ASSERT_NE(0u, other);
  EXPECT_FALSE(api_->process_key(original, XK_BackSpace, 0));
  Type(other, "甲");
  Select(other, 2, "丙");
  ASSERT_TRUE(api_->destroy_session(other));
  Type(original, "丙");
  EXPECT_FALSE(fs::exists(user_ / "same.userdb.old"));
}

TEST_F(LiveUserDbTest, DistinguishesSameNameWithDifferentBackends) {
  Save(user_ / "same.txt", "只读\tm\t123\n");
  Save(user_ / "same.userdb.txt",
       "# Rime user dictionary\n#@/tick\t10\n\nm \t文本\tc=10 d=1 t=1\n");
  Bind("same", "stabledb");
  Start();
  ASSERT_TRUE(Wait());
  auto held = api_->create_session();
  Type(held, "只读");
  Bind("same", "plain_userdb");
  ASSERT_TRUE(Wait());
  auto other = api_->create_session();
  Type(other, "文本");
  Select(held, 0, "只读");
  Type(held, "文本");
  Bind("same", "userdb");
  ASSERT_TRUE(Wait());
  Type(held, "甲");
  EXPECT_TRUE(fs::is_directory(user_ / "same.userdb"));
  Select(other, 0, "文本");
  Bind("same", "stabledb");
  ASSERT_TRUE(Wait());
  Type(held, "只读");
}

TEST_F(LiveUserDbTest, WatchesStableTableAndRestoresSharedFallback) {
  Save(shared_ / "phrases.txt", "共享\tm\t101\n");
  Bind("phrases", "stabledb");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  Type(id, "共享");
  Save(user_ / "phrases.txt", "用户\tm\t101\n");
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "用户");
  Select(id, 0, "共享");
  Type(id, "用户");
  Save(user_ / "phrases.txt", "更新\tm\t101\n");
  ASSERT_TRUE(Wait());
  Select(id, 0, "用户");
  Type(id, "更新");
  ASSERT_TRUE(fs::remove(user_ / "phrases.txt"));
  ASSERT_TRUE(Wait());
  Type(id, "共享");
  ASSERT_TRUE(fs::remove(shared_ / "phrases.txt"));
  ASSERT_TRUE(Wait(false));
  Type(api_->create_session(), "共享");
  Save(user_ / "phrases.txt", "恢复\tm\t101\n");
  ASSERT_TRUE(Wait());
  Type(id, "恢复");
}

TEST_F(LiveUserDbTest, RejectsInvalidBindingsWithoutTouchingOnlineDatabase) {
  Save(user_ / "safe.txt", "有效\tm\t101\n");
  Bind("safe", "stabledb");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  Type(id, "有效");
  Bind("safe", "dictionary");
  ASSERT_TRUE(Wait(false));
  Type(id, "有效");
  Bind("../outside");
  ASSERT_TRUE(Wait(false));
  Type(api_->create_session(), "有效");
  EXPECT_FALSE(fs::exists(root_ / "outside.userdb"));
  Save(user_ / "invalid.userdb", "占位文件");
  Bind("invalid");
  ASSERT_TRUE(Wait(false));
  Type(api_->create_session(), "有效");
  Bind("fixed");
  ASSERT_TRUE(Wait());
  Type(id, "甲");
}

TEST_F(LiveUserDbTest, RetriesRepairedBindingWithoutTouchingConfig) {
  Bind("safe");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  Type(id, "甲");
  Save(user_ / "repaired.userdb", "占位文件");
  Bind("repaired");
  ASSERT_TRUE(Wait(false));
  ASSERT_TRUE(fs::remove(user_ / "repaired.userdb"));
  ASSERT_TRUE(Wait());
  Type(id, "甲");
  EXPECT_TRUE(fs::is_directory(user_ / "repaired.userdb"));
}

TEST_F(LiveUserDbTest, RetriesWhenLocalDatabaseShadowsInvalidSharedPath) {
  Bind("safe");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  Type(id, "甲");
  const auto invalid = shared_ / "local.userdb.txt";
  ASSERT_TRUE(fs::create_directory(invalid));
  Bind("local", "plain_userdb");
  ASSERT_TRUE(Wait(false));
  Save(user_ / "local.userdb.txt",
       "# Rime user dictionary\n#@/tick\t10\n\nm \t本地\tc=10 d=1 t=1\n");
  ASSERT_TRUE(Wait());
  Type(id, "本地");
  EXPECT_TRUE(fs::is_directory(invalid));
}

TEST_F(LiveUserDbTest, RejectsBrokenStableTableBeforePublishing) {
  Save(user_ / "table.txt", "只读\tm\t100\n");
  Bind("table", "stabledb");
  Start();
  ASSERT_TRUE(Wait());
  Save(user_ / "table.txt", "坏行\t  \r\n");
  ASSERT_TRUE(Wait(false));
  Type(api_->create_session(), "只读");
  Save(user_ / "table.txt", "新表\tm\t100\n");
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "新表");
}

TEST_F(LiveUserDbTest, NeverRepairsDamagedDatabaseDuringActivation) {
  Bind("target");
  Start();
  ASSERT_TRUE(Wait());
  // 后台只检查了绑定。真正打开前 CURRENT 已损坏，不应尝试修复或替换原库。
  auto dir = user_ / "target.userdb";
  ASSERT_TRUE(fs::create_directory(dir));
  Save(dir / "CURRENT", "broken");
  EXPECT_EQ(0u, api_->create_session());
  api_->finalize();
  running_ = false;
  std::ifstream current(dir / "CURRENT");
  std::string line;
  ASSERT_TRUE(std::getline(current, line));
  EXPECT_EQ("broken", line);
  EXPECT_FALSE(fs::exists(user_ / "target.userdb.old"));
}

TEST_F(LiveUserDbTest, NeverOverwritesPartiallyParsedWritableText) {
  for (const auto& backend : {"tabledb", "plain_userdb"}) {
    SCOPED_TRACE(backend);
    const bool table = std::string(backend) == "tabledb";
    Bind("partial", backend);
    Start();
    ASSERT_TRUE(Wait());
    auto file = user_ / (table ? "partial.txt" : "partial.userdb.txt");
    const std::string contents =
        table ? "首行\tm\t99\n损坏行\n" : "m \t首行\tc=10 d=1 t=1\n损坏行\n";
    Save(file, contents);
    EXPECT_EQ(0u, api_->create_session());
    api_->finalize();
    running_ = false;
    std::ifstream in(file, std::ios::binary);
    EXPECT_EQ(contents, std::string(std::istreambuf_iterator<char>(in), {}));
  }
}

TEST_F(LiveUserDbTest, ManualSwitchCannotWriteIntoDamagedLearningMetadata) {
  Save(shared_ / "default.yaml",
       "config_version: '1'\nschema_list: [{schema: demo}, {schema: other}]\n");
  Save(shared_ / "other.schema.yaml",
       "schema: {schema_id: other, name: 备用, version: '1'}\n"
       "engine:\n"
       "  processors: [speller, selector, express_editor]\n"
       "  segmentors: [abc_segmentor, fallback_segmentor]\n"
       "  translators: [table_translator]\n"
       "translator: {dictionary: demo, user_dict: damaged, db_class: "
       "plain_userdb, enable_sentence: false, enable_completion: false}\n"
       "speller: {alphabet: abcdefghijklmnopqrstuvwxyz}\n");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  const auto file = user_ / "damaged.userdb.txt";
  const std::string contents = "#@/tick\tbroken\nm \t只读\tc=10 d=1 t=1\n";
  Save(file, contents);
  // 手动切换在原引擎上完成，允许使用主表，但不能继续使用加载失败的用户库。
  ASSERT_TRUE(api_->select_schema(id, "other"));
  Type(id, "甲");
  Select(id, 0, "甲");
  api_->finalize();
  running_ = false;
  std::ifstream in(file, std::ios::binary);
  EXPECT_EQ(contents, std::string(std::istreambuf_iterator<char>(in), {}));
}

TEST_F(LiveUserDbTest, FailedActivationKeepsOldSessionUntilNextBinding) {
  Save(user_ / "safe.txt", "有效\tm\t101\n");
  Bind("safe", "stabledb");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  Type(id, "有效");
  Bind("broken");
  ASSERT_TRUE(Wait());
  auto dir = user_ / "broken.userdb";
  ASSERT_TRUE(fs::create_directory(dir));
  Save(dir / "CURRENT", "broken");
  Type(id, "有效");
  Select(id, 0, "有效");
  Bind("fixed");
  ASSERT_TRUE(Wait());
  Type(id, "甲");
  EXPECT_TRUE(fs::is_directory(user_ / "fixed.userdb"));
  EXPECT_FALSE(fs::exists(user_ / "broken.userdb.old"));
}

TEST_F(LiveUserDbTest, RetriesRepairedDatabaseWithoutRebinding) {
  Save(user_ / "old.txt", "原库\tm\t101\n");
  Bind("old", "stabledb");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  Type(id, "原库");
  Bind("personal", "plain_userdb");
  ASSERT_TRUE(Wait());
  auto file = user_ / "personal.userdb.txt";
  Save(file, "#@/tick\tbroken\nm \t新库\tc=10 d=1 t=1\n");
  Type(id, "原库");
  Save(file, "#@/tick\t1\nm \t新库\tc=10 d=1 t=1\n");
  std::this_thread::sleep_for(1200ms);
  Type(id, "新库");
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  EXPECT_EQ(revision_, status.revision);
}

TEST_F(LiveUserDbTest, PublishedReadOnlyTableIsAlreadyInMemory) {
  Save(user_ / "words.txt", "已加载\tm\t101\n");
  Bind("words", "stabledb");
  Start();
  ASSERT_TRUE(Wait());
  // 发布后、首次创建引擎前拿走副本，输入线程不应重新解析文件。
  auto dir = user_ / "build" / ".live-resources";
  ASSERT_TRUE(fs::is_directory(dir));
  auto file = fs::directory_iterator(dir)->path() / "table.txt";
  ASSERT_TRUE(fs::is_regular_file(file));
  fs::rename(file, root_ / "saved.txt");
  Type(api_->create_session(), "已加载");
}

}  // namespace
