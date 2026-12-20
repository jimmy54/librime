//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <gtest/gtest.h>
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

std::string Conversion(const std::string& table) {
  return R"({
    "name": "本地转换",
    "segmentation": {"type":"mmseg","dict":{"type":"text","file":"seg.txt"}},
    "conversion_chain": [{"dict":{"type":"group","dicts":[
      {"type":"text","file":"seg.txt"},
      {"type":"text","file":")" +
         table + R"("}
    ]}}]
  })";
}

class LiveOpenccTest : public testing::Test {
 protected:
  void SetUp() override {
    auto dir =
        fs::temp_directory_path() /
        ("rime-live-opencc-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(dir));
    root_ = dir;
    shared_ = root_ / "shared";
    user_ = root_ / "user";
    tables_ = shared_ / "opencc" / "forms";
    Save(shared_ / "default.yaml",
         "config_version: '1'\nschema_list: [{schema: forms}]\n");
    Save(shared_ / "forms.schema.yaml",
         "schema: {schema_id: forms, name: 字形, version: '1'}\n"
         "engine:\n"
         "  processors: [speller, selector, express_editor]\n"
         "  segmentors: [abc_segmentor, fallback_segmentor]\n"
         "  translators: [table_translator]\n"
         "  filters: [simplifier@forms]\n"
         "translator: {dictionary: forms, enable_user_dict: false}\n"
         "forms: {opencc_config: forms/main.json, option_name: convert}\n"
         "speller: {alphabet: abcdefghijklmnopqrstuvwxyz}\n");
    Save(shared_ / "forms.dict.yaml",
         "---\nname: forms\nversion: '1'\n...\n體\ta\t90\n次\ta\t70\n");
    Save(tables_ / "main.json", Conversion("map.txt"));
    Save(tables_ / "seg.txt", "另\t异\n");
    Save(tables_ / "map.txt", "體\t甲\n");
  }

  void Save(const fs::path& file, const std::string& value) {
    fs::create_directories(file.parent_path());
    const auto tmp = root_ / "saving";
    std::ofstream out(tmp, std::ios::binary);
    out << value;
    out.close();
    ASSERT_TRUE(out.good());
    // 保留时间戳，检查同名同大小替换不依赖修改时间。
    fs::last_write_time(tmp, time_);
    fs::rename(tmp, file);
  }

  void Start() {
    RIME_STRUCT(RimeTraits, traits);
    auto shared = shared_.u8string(), user = user_.u8string();
    traits.shared_data_dir = shared.c_str();
    traits.user_data_dir = user.c_str();
    traits.enable_live_config = True;
    traits.app_name = "rime.live_config_test";
    traits.log_dir = "";
    traits.min_log_level = 2;
    api_->setup(&traits);
    api_->initialize(&traits);
    running_ = true;
    revision_ = 0;
  }

  void Stop() {
    if (running_)
      api_->finalize();
    running_ = false;
  }

  void TearDown() override {
    Stop();
    if (!root_.empty())
      fs::remove_all(root_);
  }

  testing::AssertionResult Wait(bool success = true) {
    RIME_STRUCT(RimeLiveConfigStatus, s);
    auto end = std::chrono::steady_clock::now() + 10s;
    do {
      if (!api_->get_live_config_status(&s) || api_->is_maintenance_mode())
        return testing::AssertionFailure() << "动态服务不可用";
      if (s.revision > revision_ && !s.preparing) {
        revision_ = s.revision;
        if (success != !s.error[0] || (success && !s.ready))
          return testing::AssertionFailure() << "发布结果不符 " << s.error;
        return testing::AssertionSuccess();
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < end);
    return testing::AssertionFailure() << "等待 OpenCC 更新超时 " << s.error;
  }

  void ExpectTop(RimeSessionId session, const char* expected) {
    RIME_STRUCT(RimeContext, ctx);
    ASSERT_TRUE(api_->get_context(session, &ctx));
    EXPECT_GT(ctx.menu.num_candidates, 0);
    if (ctx.menu.num_candidates)
      EXPECT_STREQ(expected, ctx.menu.candidates[0].text);
    api_->free_context(&ctx);
  }

  void Type(RimeSessionId session, const char* expected) {
    ASSERT_NE(0u, session);
    api_->set_option(session, "convert", True);
    ASSERT_TRUE(api_->process_key(session, 'a', 0));
    ExpectTop(session, expected);
  }

  void Select(RimeSessionId session, const char* expected) {
    ASSERT_TRUE(api_->select_candidate_on_current_page(session, 0));
    RIME_STRUCT(RimeCommit, commit);
    ASSERT_TRUE(api_->get_commit(session, &commit));
    EXPECT_STREQ(expected, commit.text);
    api_->free_commit(&commit);
  }

  RimeApi* api_ = rime_get_api();
  fs::path root_, shared_, user_, tables_;
  const fs::file_time_type time_ = fs::file_time_type::clock::now();
  uint64_t revision_ = 0;
  bool running_ = false;
};

TEST_F(LiveOpenccTest, SwitchesConverterAndKeepsCurrentComposition) {
  Save(tables_ / "other.json", Conversion("other.txt"));
  Save(tables_ / "other.txt", "體\t乙\n");
  Start();
  ASSERT_TRUE(Wait());
  auto old = api_->create_session();
  Type(old, "甲");
  Save(user_ / "forms.custom.yaml",
       "patch: {forms/opencc_config: forms/other.json}\n");
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "乙");
  Select(old, "甲");
  Type(old, "乙");
}

TEST_F(LiveOpenccTest, PinsUnopenedGroupDictionaryUntilSafePoint) {
  Start();
  ASSERT_TRUE(Wait());
  auto held = api_->create_session();
  ASSERT_TRUE(api_->process_key(held, 'a', 0));
  ExpectTop(held, "體");
  Save(tables_ / "map.txt", "體\t乙\n");
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "乙");
  // 第一次启用转换时仍在旧版组字，不能从源路径读到刚刚替换的文件。
  api_->set_option(held, "convert", True);
  ExpectTop(held, "甲");
  Select(held, "甲");
  Type(held, "乙");
}

TEST_F(LiveOpenccTest, RestoresSnapshotAndRetriesMissingDependency) {
  Start();
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "甲");
  Stop();
  Save(tables_ / "main.json", "{");
  Start();
  Type(api_->create_session(), "甲");
  ASSERT_TRUE(Wait(false));
  Save(tables_ / "main.json", Conversion("missing.txt"));
  ASSERT_TRUE(Wait(false));
  Type(api_->create_session(), "甲");
  Save(tables_ / "missing.txt", "體\t丙\n");
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "丙");
}

TEST_F(LiveOpenccTest, DropsUnreadableDictionaryWhenConfigChanges) {
  // 旧词典路径排在 main.json 前面，不能先校验它再决定是否重读配置。
  const auto old = tables_ / "a.txt";
  Save(old, "體\t乙\n");
  Save(tables_ / "main.json", Conversion("a.txt"));
  Start();
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "乙");
  ASSERT_TRUE(fs::remove(old));
  ASSERT_TRUE(fs::create_directory(old));
  ASSERT_TRUE(Wait(false));
  Type(api_->create_session(), "乙");
  Save(tables_ / "main.json", Conversion("map.txt"));
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "甲");
}

TEST_F(LiveOpenccTest, RejectsEmptyChainAndRecoversWithoutRestart) {
  Save(
      tables_ / "main.json",
      R"({"name":"坏配置","segmentation":{"type":"mmseg","dict":{"type":"text","file":"seg.txt"}},"conversion_chain":[]})");
  Start();
  ASSERT_TRUE(Wait(false));
  EXPECT_EQ(0u, api_->create_session());
  Save(tables_ / "main.json", Conversion("map.txt"));
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "甲");
}

TEST_F(LiveOpenccTest, TracksUserShadowAndFallbackToSharedConfig) {
  Start();
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "甲");
  auto local = user_ / "opencc" / "forms";
  Save(local / "seg.txt", "另\t异\n");
  Save(local / "map.txt", "體\t用\n");
  Save(local / "main.json", Conversion("map.txt"));
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "用");
  ASSERT_TRUE(fs::remove(local / "main.json"));
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "甲");
}

TEST_F(LiveOpenccTest, PublishesTableAndConversionTogetherAndRollsBackAsOne) {
  Start();
  ASSERT_TRUE(Wait());
  auto held = api_->create_session();
  Type(held, "甲");
  const auto cache = user_ / "build" / ".live-resources";
  const auto first = fs::directory_iterator(cache)->path();
  Save(tables_ / "new.json", Conversion("new.txt"));
  Save(tables_ / "new.txt", "詞\t新\n");
  Save(user_ / "forms.custom.yaml",
       "patch: {forms/opencc_config: forms/new.json, "
       "translator/enable_user_dict: true, translator/db_class: stabledb, "
       "translator/user_dict: words}\n");
  ASSERT_TRUE(Wait(false));
  Type(api_->create_session(), "甲");
  Save(user_ / "words.txt", "詞\ta\t100\n");
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "新");
  Select(held, "甲");
  Type(held, "新");
  Stop();
  // 新词表损坏时只可恢复整份旧清单，不能混用新版转换器和旧版词表。
  bool damaged = false;
  for (const auto& dir : fs::directory_iterator(cache)) {
    const auto table = dir.path() / "table.txt";
    if (fs::exists(table)) {
      Save(table, "损坏");
      damaged = true;
    }
  }
  ASSERT_TRUE(damaged);
  ASSERT_TRUE(fs::is_directory(first));
  Save(tables_ / "new.json", "{");
  Start();
  Type(api_->create_session(), "甲");
  ASSERT_TRUE(Wait(false));
  Save(tables_ / "new.json", Conversion("new.txt"));
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "新");
}

TEST_F(LiveOpenccTest, ReplacesBinaryTableBoundByAbsoluteConfigPath) {
  const fs::path data(RIME_OPENCC_DICT_DIR);
  const std::string format =
      fs::exists(data / "TSCharacters.ocd2") ? "ocd2" : "ocd";
  const auto config = root_ / "external" / "forms.json";
  const auto binary = config.parent_path() / "dictionary.bin";
  auto replace = [&](const std::string& name) {
    std::ifstream file(data / (name + "." + format), std::ios::binary);
    ASSERT_TRUE(file.good());
    Save(binary, std::string(std::istreambuf_iterator<char>(file), {}));
  };
  const auto dict = R"({"type":")" + format + R"(","file":"dictionary.bin"})";
  Save(config, R"({"name":"外部转换","segmentation":{"type":"mmseg","dict":)" +
                   dict + R"(},"conversion_chain":[{"dict":)" + dict + "}]}");
  Save(user_ / "forms.custom.yaml",
       "patch: {forms/opencc_config: '" + config.generic_u8string() + "'}\n");
  replace("TSCharacters");
  Start();
  ASSERT_TRUE(Wait());
  auto old = api_->create_session();
  Type(old, "体");
  Save(binary, "broken");
  ASSERT_TRUE(Wait(false));
  Type(api_->create_session(), "体");
  replace("STCharacters");
  ASSERT_TRUE(Wait());
  Type(api_->create_session(), "體");
  Select(old, "体");
  Type(old, "體");
}

}  // namespace
