//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <gtest/gtest.h>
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

constexpr char kDefault[] =
    "config_version: '1'\nmenu: {page_size: 2}\nschema_list: [{schema: "
    "alpha}]\n";
constexpr char kBoth[] =
    "config_version: '1'\nschema_list: [{schema: alpha}, {schema: beta}]\n";

std::string Schema(const std::string& id,
                   const std::string& spelling,
                   const std::string& dependency = {}) {
  const auto deps =
      dependency.empty() ? "" : ", dependencies: [" + dependency + "]";
  return "schema: {schema_id: " + id + ", name: " + id + ", version: '1'" +
         deps +
         "}\n"
         "engine:\n"
         "  processors: [speller, selector, express_editor]\n"
         "  segmentors: [abc_segmentor, fallback_segmentor]\n"
         "  translators: [table_translator]\n"
         "translator:\n"
         "  dictionary: " +
         id +
         "\n"
         "  enable_user_dict: false\n"
         "  enable_completion: false\n"
         "  enable_sentence: false\n"
         "speller:\n"
         "  alphabet: abcdefghijklmnopqrstuvwxyz\n"
         "  algebra: ['xform/^m$/" +
         spelling + "/']\n";
}

std::string Dict(const std::string& id, const std::string& top) {
  return "---\nname: " + id + "\nversion: '1'\n...\n" + top +
         "\tm\t90\n次\tm\t80\n末\tm\t70\n";
}

// 只经由公开接口启动。每个用例初始只有共享目录，用户目录也由库创建。
class LiveBootstrapTest : public testing::Test {
 protected:
  enum class State { kReady, kUnavailable, kPartial };

  void SetUp() override {
    auto root =
        fs::temp_directory_path() /
        ("rime-bootstrap-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(root));
    root_ = root;
    shared_ = root / "shared";
    user_ = root / "user";
    ASSERT_TRUE(fs::create_directory(shared_));
    shared_path_ = shared_.u8string();
    user_path_ = user_.u8string();
    RIME_STRUCT_INIT(RimeTraits, traits_);
    traits_.shared_data_dir = shared_path_.c_str();
    traits_.user_data_dir = user_path_.c_str();
    traits_.app_name = "rime.live_config_test";
    traits_.log_dir = "";
    traits_.min_log_level = 2;
  }

  void TearDown() override {
    Stop();
    if (!root_.empty())
      fs::remove_all(root_);
  }

  void Save(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    const auto temp = root_ / "pending.tmp";
    std::ofstream out(temp, std::ios::binary);
    out << text;
    out.close();
    ASSERT_TRUE(out.good());
    fs::rename(temp, file);
  }

  void Sources() {
    Save(shared_ / "default.yaml", kDefault);
    Save(shared_ / "alpha.schema.yaml", Schema("alpha", "a"));
    Save(shared_ / "alpha.dict.yaml", Dict("alpha", "初"));
  }

  std::string Read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    EXPECT_TRUE(in.good());
    return std::string(std::istreambuf_iterator<char>(in), {});
  }

  void Initialize() {
    revision_ = 0;
    api_->setup(&traits_);
    api_->initialize(&traits_);
    running_ = true;
  }

  void Start() {
    Initialize();
    RIME_STRUCT(RimeLiveConfigStatus, status);
    ASSERT_TRUE(api_->get_live_config_status(&status));
    if (!status.revision && !status.ready)
      EXPECT_TRUE(status.preparing);
  }

  void Stop() {
    if (running_)
      api_->finalize();
    running_ = false;
  }

  testing::AssertionResult Wait(State state = State::kReady,
                                std::chrono::seconds timeout = 10s) {
    RIME_STRUCT(RimeLiveConfigStatus, status);
    auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
      if (!api_->get_live_config_status(&status) || api_->is_maintenance_mode())
        return testing::AssertionFailure() << "动态服务不可用或进入维护模式";
      if (status.revision > revision_ && !status.preparing &&
          bool(status.ready) == (state != State::kUnavailable) &&
          bool(status.error[0]) == (state != State::kReady)) {
        revision_ = status.revision;
        return testing::AssertionSuccess();
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return testing::AssertionFailure()
           << "等待版本 " << revision_ << " 后的检查结果超时，当前版本 "
           << status.revision << " 可用 " << status.ready << " 准备中 "
           << status.preparing << " 错误 " << status.error;
  }

  std::vector<std::string> Schemas() {
    std::vector<std::string> ids;
    RimeSchemaList list{};
    EXPECT_TRUE(api_->get_schema_list(&list));
    for (size_t i = 0; i < list.size; ++i)
      ids.emplace_back(list.list[i].schema_id);
    api_->free_schema_list(&list);
    return ids;
  }

  void ExpectTop(RimeSessionId id, char key, const char* text) {
    ASSERT_NE(0u, id);
    api_->clear_composition(id);
    ASSERT_TRUE(api_->process_key(id, key, 0));
    RIME_STRUCT(RimeContext, ctx);
    ASSERT_TRUE(api_->get_context(id, &ctx));
    EXPECT_GT(ctx.menu.num_candidates, 0);
    if (ctx.menu.num_candidates)
      EXPECT_STREQ(text, ctx.menu.candidates[0].text);
    api_->free_context(&ctx);
  }

  void Select(RimeSessionId id, const char* text) {
    ASSERT_TRUE(api_->select_candidate_on_current_page(id, 0));
    RIME_STRUCT(RimeCommit, commit);
    ASSERT_TRUE(api_->get_commit(id, &commit));
    EXPECT_STREQ(text, commit.text);
    api_->free_commit(&commit);
    EXPECT_FALSE(api_->get_commit(id, &commit));
  }

  std::map<fs::path, fs::file_time_type> Indexes() {
    std::map<fs::path, fs::file_time_type> files;
    for (const auto& item : fs::recursive_directory_iterator(user_ / "build"))
      if (item.path().extension() == ".bin")
        files[item.path()] = item.last_write_time();
    return files;
  }

  RimeApi* api_ = rime_get_api();
  RimeTraits traits_{};
  fs::path root_, user_, shared_;
  std::string user_path_, shared_path_;
  uint64_t revision_ = 0;
  bool running_ = false;
};

TEST_F(LiveBootstrapTest, DefaultsToAutomaticSetupAndReloadWithNullTraits) {
  Sources();
  api_->setup(&traits_);
  for (int i = 0; i < 2; ++i) {
    revision_ = 0;
    api_->initialize(nullptr);
    running_ = true;
    ASSERT_TRUE(Wait());
    auto id = api_->create_session();
    ExpectTop(id, 'a', i ? "改" : "初");
    Save(shared_ / "alpha.dict.yaml", Dict("alpha", i ? "终" : "改"));
    ASSERT_TRUE(Wait());
    Select(id, i ? "改" : "初");
    ExpectTop(id, 'a', i ? "终" : "改");
    Stop();
  }
  EXPECT_FALSE(fs::exists(user_ / "build/default.yaml"));
}

TEST_F(LiveBootstrapTest, LegacyTraitsIgnoreMissingAndPartialSwitch) {
  Sources();
  // 尾部哨兵超出旧调用方声明范围，不能读取它来决定开关。
  traits_.enable_live_config = RIME_LIVE_CONFIG_DISABLED;
  for (int extra : {0, 1, 3}) {
    traits_.data_size = offsetof(RimeTraits, enable_live_config) -
                        sizeof(traits_.data_size) + extra;
    Initialize();
    ASSERT_TRUE(Wait());
    ExpectTop(api_->create_session(), 'a', "初");
    Stop();
  }
}

TEST_F(LiveBootstrapTest, OptOutWorksWithoutWritingDynamicFiles) {
  Sources();
  traits_.enable_live_config = RIME_LIVE_CONFIG_DISABLED;
  api_->setup(&traits_);
  api_->initialize(nullptr);
  running_ = true;
  RIME_STRUCT(RimeLiveConfigStatus, status);
  EXPECT_FALSE(api_->get_live_config_status(&status));
  EXPECT_FALSE(fs::exists(user_));
  ASSERT_TRUE(api_->start_maintenance(True));
  api_->join_maintenance_thread();
  ExpectTop(api_->create_session(), 'a', "初");
  EXPECT_FALSE(fs::exists(user_ / "build/.live-index"));
  Stop();
  traits_.enable_live_config = RIME_LIVE_CONFIG_DEFAULT;
  Initialize();
  ASSERT_TRUE(api_->get_live_config_status(&status));
  ASSERT_TRUE(status.ready);
  ExpectTop(api_->create_session(), 'a', "初");
}

TEST_F(LiveBootstrapTest, LegacyMaintenanceRecoversAndRestartsWatching) {
  Sources();
  Save(user_ / "installation.yaml", "installation_id: [\n");
  Initialize();
  ASSERT_TRUE(Wait(State::kUnavailable));
  ASSERT_TRUE(api_->start_maintenance(True));
  api_->join_maintenance_thread();
  // 老前端在 join 后立即读方案和创建会话，不再等待下一次后台轮询。
  EXPECT_FALSE(api_->is_maintenance_mode());
  EXPECT_EQ((std::vector<std::string>{"alpha"}), Schemas());
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ExpectTop(id, 'a', "初");
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  ASSERT_TRUE(status.ready);
  revision_ = status.revision;
  Save(shared_ / "alpha.dict.yaml", Dict("alpha", "改"));
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'a', "改");
}

TEST_F(LiveBootstrapTest, SyncWithoutPriorMaintenanceKeepsAutomaticUpdates) {
  Sources();
  Save(user_ / "alpha.custom.yaml", "patch: {menu/page_size: 5}\n");
  Initialize();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  const std::string user_id = api_->get_user_id();
  // 没有执行过部署，按需加载同步组件。原有同步入口仍关闭会话并备份。
  ASSERT_TRUE(api_->sync_user_data());
  api_->join_maintenance_thread();
  EXPECT_FALSE(api_->find_session(id));
  EXPECT_EQ(user_id, api_->get_user_id());
  EXPECT_TRUE(
      fs::is_regular_file(user_ / "sync" / user_id / "alpha.custom.yaml"));
  EXPECT_FALSE(fs::exists(user_ / "build/default.yaml"));
  Save(shared_ / "alpha.dict.yaml", Dict("alpha", "续"));
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "续");
}

TEST_F(LiveBootstrapTest, LegacyTaskAndPrebuiltOnlyStartupStayUsable) {
  Sources();
  Initialize();
  ASSERT_TRUE(api_->run_task("workspace_update"));
  ExpectTop(api_->create_session(), 'a', "初");
  Stop();
  auto prebuilt = (user_ / "build").u8string();
  // 模拟旧发行包。新用户目录没有快照，共享目录也没有任何源文件。
  fs::rename(shared_, root_ / "offline");
  ASSERT_TRUE(fs::create_directory(shared_));
  user_ = root_ / "fresh";
  user_path_ = user_.u8string();
  traits_.user_data_dir = user_path_.c_str();
  traits_.prebuilt_data_dir = prebuilt.c_str();
  Initialize();
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  ASSERT_TRUE(status.ready);
  auto id = api_->create_session();
  ExpectTop(id, 'a', "初");
  ASSERT_TRUE(Wait());
  Select(id, "初");
  ExpectTop(id, 'a', "初");
}

TEST_F(LiveBootstrapTest,
       ExplicitDeploymentRefreshesPublishedViewBeforeReturn) {
  Sources();
  Initialize();
  ASSERT_TRUE(Wait());
  auto held = api_->create_session();
  ExpectTop(held, 'a', "初");
  Save(shared_ / "alpha.dict.yaml", Dict("alpha", "新"));
  ASSERT_TRUE(api_->deploy());
  ExpectTop(api_->create_session(), 'a', "新");
  Select(held, "初");
  ExpectTop(held, 'a', "新");
  Save(user_ / "default.custom.yaml", "patch: {menu/page_size: 6}\n");
  ASSERT_TRUE(api_->deploy_config_file("default.yaml", "config_version"));
  RimeConfig config{};
  ASSERT_TRUE(api_->config_open("default", &config));
  int size = 0;
  EXPECT_TRUE(api_->config_get_int(&config, "menu/page_size", &size));
  EXPECT_EQ(6, size);
  api_->config_close(&config);
  Save(user_ / "alpha.custom.yaml", "patch: {schema/name: 手动}\n");
  auto file = (shared_ / "alpha.schema.yaml").u8string();
  ASSERT_TRUE(api_->deploy_schema(file.c_str()));
  ASSERT_TRUE(api_->schema_open("alpha", &config));
  EXPECT_STREQ("手动", api_->config_get_cstring(&config, "schema/name"));
  api_->config_close(&config);
  Save(shared_ / "alpha.dict.yaml", Dict("alpha", "终"));
  ASSERT_TRUE(api_->start_maintenance(True));
  api_->join_maintenance_thread();
  ExpectTop(api_->create_session(), 'a', "终");
}

TEST_F(LiveBootstrapTest, StartsPinyinAndCangjieFromOnlyTheirSources) {
  for (const auto& file : fs::directory_iterator(RIME_MINIMAL_DATA_DIR)) {
    const auto ext = file.path().extension();
    if (file.is_regular_file() && (ext == ".yaml" || ext == ".txt"))
      fs::copy_file(file, shared_ / file.path().filename());
  }
  // 旧前端没有状态接口。初始化后只创建一次，直接输入并切换方案。
  Initialize();
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ASSERT_TRUE(api_->find_session(id));
  for (char key : std::string("ni"))
    ASSERT_TRUE(api_->process_key(id, key, 0));
  Select(id, "你");
  ASSERT_TRUE(api_->select_schema(id, "cangjie5"));
  for (char key : std::string("onf"))
    ASSERT_TRUE(api_->process_key(id, key, 0));
  Select(id, "你");
  ASSERT_TRUE(Wait(State::kReady, 120s));
  EXPECT_EQ((std::vector<std::string>{"luna_pinyin", "cangjie5"}), Schemas());
  EXPECT_EQ(6u, Indexes().size());
  EXPECT_FALSE(fs::exists(user_ / "build" / "default.yaml"));
  EXPECT_FALSE(fs::exists(shared_ / "build"));
}

TEST_F(LiveBootstrapTest, FirstSessionUsesOriginalCallsWithoutPolling) {
  Sources();
  api_->setup(&traits_);
  api_->initialize(nullptr);
  running_ = true;
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  api_->set_option(id, "private_mode", True);
  api_->set_property(id, "client", "old");
  EXPECT_TRUE(api_->get_option(id, "private_mode"));
  char value[32] = {};
  ASSERT_TRUE(api_->get_property(id, "client", value, sizeof(value)));
  EXPECT_STREQ("old", value);
  ASSERT_TRUE(api_->get_current_schema(id, value, sizeof(value)));
  EXPECT_STREQ("alpha", value);
  RIME_STRUCT(RimeStatus, status);
  ASSERT_TRUE(api_->get_status(id, &status));
  EXPECT_STREQ("alpha", status.schema_id);
  EXPECT_FALSE(status.is_disabled);
  api_->free_status(&status);
  ASSERT_TRUE(api_->simulate_key_sequence(id, "a"));
  EXPECT_STREQ("a", api_->get_input(id));
  Select(id, "初");
  EXPECT_FALSE(api_->process_key(id, 0xff1b, 0));
  EXPECT_TRUE(api_->destroy_session(id));
}

TEST_F(LiveBootstrapTest, FirstSchemaAndConfigReadsNeedNoSessionOrPolling) {
  // 分开冷启动，避免前一个调用的首次发布掩盖后一个调用的竞态。
  Sources();
  for (const std::string query :
       {"list", "config", "schema", "alpha.schema", "alpha.schema.yaml"}) {
    SCOPED_TRACE(query);
    user_path_ = (root_ / query).u8string();
    traits_.user_data_dir = user_path_.c_str();
    Initialize();
    if (query == "list") {
      EXPECT_EQ((std::vector<std::string>{"alpha"}), Schemas());
    } else {
      RimeConfig config{};
      if (query == "config") {
        ASSERT_TRUE(api_->config_open("default", &config));
        EXPECT_EQ(1u, api_->config_list_size(&config, "schema_list"));
      } else {
        if (query == "schema") {
          ASSERT_TRUE(api_->schema_open("alpha", &config));
        } else {
          ASSERT_TRUE(api_->config_open(query.c_str(), &config));
        }
        EXPECT_STREQ("alpha", api_->config_get_cstring(&config, "schema/name"));
      }
      api_->config_close(&config);
    }
    Stop();
  }
}

TEST_F(LiveBootstrapTest, FirstSessionCanSelectLaterSchemaImmediately) {
  Sources();
  Save(shared_ / "default.yaml", kBoth);
  Save(shared_ / "beta.schema.yaml", Schema("beta", "b"));
  Save(shared_ / "beta.dict.yaml", Dict("beta", "后"));
  Initialize();
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ASSERT_TRUE(api_->select_schema(id, "beta"));
  ASSERT_TRUE(api_->set_input(id, "b"));
  Select(id, "后");
  EXPECT_FALSE(api_->select_schema(id, "missing"));
}

TEST_F(LiveBootstrapTest, CreatesWorkspaceAndRestoresIdentityAndIndexes) {
  Sources();
  ASSERT_FALSE(fs::exists(user_));
  Start();
  ASSERT_TRUE(Wait());
  EXPECT_EQ((std::vector<std::string>{"alpha"}), Schemas());
  auto id = api_->create_session();
  ExpectTop(id, 'a', "初");
  Select(id, "初");
  ASSERT_NE(nullptr, api_->get_user_id());
  const std::string installation = api_->get_user_id();
  ASSERT_FALSE(installation.empty());
  EXPECT_NE("unknown", installation);
  ASSERT_TRUE(fs::is_regular_file(user_ / "installation.yaml"));
  RimeConfig config{};
  ASSERT_TRUE(api_->user_config_open("installation", &config));
  EXPECT_STREQ(installation.c_str(),
               api_->config_get_cstring(&config, "installation_id"));
  api_->config_close(&config);
  const auto indexes = Indexes();
  ASSERT_EQ(3u, indexes.size());
  EXPECT_FALSE(fs::exists(shared_ / "build"));

  // 上一版 C 调用方只提供截至 error 的空间，后续内存不能写入。
  RIME_STRUCT(RimeLiveConfigStatus, old);
  old.data_size = offsetof(RimeLiveConfigStatus, ready) - sizeof(old.data_size);
  old.ready = old.preparing = -1;
  ASSERT_TRUE(api_->get_live_config_status(&old));
  EXPECT_EQ(revision_, old.revision);
  EXPECT_EQ(-1, old.ready);
  EXPECT_EQ(-1, old.preparing);

  Stop();
  Start();
  // 恢复快照后可以直接创建会话，无需等待新一轮后台检查。
  ExpectTop(api_->create_session(), 'a', "初");
  ASSERT_TRUE(Wait());
  EXPECT_EQ(installation, api_->get_user_id());
  EXPECT_EQ(indexes, Indexes());
}

TEST_F(LiveBootstrapTest, RebuildsMissingCachedIndexInCustomStagingDirectory) {
  Sources();
  const auto stage = root_ / "custom" / "staging";
  const auto stage_path = stage.u8string();
  traits_.staging_dir = stage_path.c_str();
  Start();
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "初");
  Stop();
  ASSERT_TRUE(fs::is_regular_file(stage / ".live-config"));
  fs::path prism;
  for (const auto& file : fs::recursive_directory_iterator(stage))
    if (file.path().filename() == "alpha.prism.bin")
      prism = file.path();
  ASSERT_FALSE(prism.empty());
  ASSERT_TRUE(fs::remove(prism));
  // 仅有启动时生成的清单及残缺的索引，无法退回任何显式部署版本。
  Start();
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "初");
  Stop();
}

TEST_F(LiveBootstrapTest, HonorsOverridesAndKeepsOldCandidatesDuringUpdate) {
  Sources();
  Save(user_ / "alpha.dict.yaml", Dict("alpha", "用"));
  Save(user_ / "alpha.custom.yaml",
       "patch: {speller/algebra: ['xform/^m$/x/']}\n");
  Start();
  ASSERT_TRUE(Wait());
  auto old = api_->create_session();
  ExpectTop(old, 'x', "用");
  RimeCandidateListIterator iterator{};
  ASSERT_TRUE(api_->candidate_list_begin(old, &iterator));
  Save(user_ / "alpha.dict.yaml", Dict("alpha", "新"));
  auto updated = Wait();
  if (api_->candidate_list_next(&iterator))
    EXPECT_STREQ("用", iterator.candidate.text);
  else
    ADD_FAILURE() << "更新后旧候选迭代器失效";
  api_->candidate_list_end(&iterator);
  ASSERT_TRUE(updated);
  ExpectTop(api_->create_session(), 'x', "新");
  Select(old, "用");
  ExpectTop(old, 'x', "新");
  Stop();

  Save(user_ / "alpha.custom.yaml", "patch: [\n");
  Start();
  ASSERT_TRUE(Wait(State::kPartial));
  ExpectTop(api_->create_session(), 'x', "新");
  ASSERT_TRUE(fs::remove(user_ / "alpha.custom.yaml"));
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "新");
}

TEST_F(LiveBootstrapTest, RecoversAsRequiredSourcesArrive) {
  Start();
  ASSERT_TRUE(Wait(State::kUnavailable));
  EXPECT_EQ(0u, api_->create_session());
  Save(shared_ / "default.yaml", kDefault);
  ASSERT_TRUE(Wait(State::kUnavailable));
  EXPECT_EQ(0u, api_->create_session());
  Save(shared_ / "alpha.schema.yaml", Schema("alpha", "a"));
  ASSERT_TRUE(Wait(State::kUnavailable));
  EXPECT_EQ(0u, api_->create_session());
  Save(shared_ / "alpha.dict.yaml", Dict("alpha", "补"));
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "补");
}

TEST_F(LiveBootstrapTest, RejectsInvalidInitialPatchAndRegex) {
  Sources();
  const auto patch = user_ / "alpha.custom.yaml";
  Save(patch, "patch: [\n");
  Start();
  ASSERT_TRUE(Wait(State::kUnavailable));
  EXPECT_EQ(0u, api_->create_session());
  Save(patch, "patch: {speller/auto_select_pattern: '['}\n");
  ASSERT_TRUE(Wait(State::kUnavailable));
  EXPECT_EQ(0u, api_->create_session());
  Save(patch, "patch: {speller/algebra: ['xform/^m$/q/']}\n");
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'q', "初");
}

TEST_F(LiveBootstrapTest, RepairsMissingAndMalformedDeployedConfigsFromSource) {
  Sources();
  Save(user_ / "build" / "default.yaml", kDefault);
  Start();
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "初");
  Stop();
  Save(user_ / "build" / "alpha.schema.yaml", "schema: [\n");
  Save(user_ / "build" / "default.yaml", "schema_list: [\n");
  Save(user_ / "alpha.dict.yaml", Dict("alpha", "修"));
  Start();
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "修");
}

TEST_F(LiveBootstrapTest, IncludesSourceOnlyDictionaryDependency) {
  Save(shared_ / "default.yaml", kDefault);
  Save(shared_ / "alpha.schema.yaml",
       "schema: {schema_id: alpha, name: alpha, version: '1', dependencies: "
       "[beta]}\n"
       "engine:\n"
       "  processors: [speller, selector, express_editor]\n"
       "  segmentors: [abc_segmentor, fallback_segmentor]\n"
       "  translators: [table_translator@aux]\n"
       "aux: {dictionary: beta, enable_user_dict: false}\n"
       "speller: {alphabet: abcdefghijklmnopqrstuvwxyz}\n");
  Save(shared_ / "beta.schema.yaml",
       "schema: {schema_id: beta, name: beta, version: '1'}\n"
       "translator: {dictionary: beta}\n"
       "speller: {algebra: ['xform/^m$/b/']}\n");
  Save(shared_ / "beta.dict.yaml", Dict("beta", "依"));
  Start();
  ASSERT_TRUE(Wait());
  EXPECT_EQ((std::vector<std::string>{"alpha"}), Schemas());
  ExpectTop(api_->create_session(), 'b', "依");
}

TEST_F(LiveBootstrapTest, KeepsFirstUsableWhenLaterSchemaIsBroken) {
  Sources();
  Save(shared_ / "default.yaml", kBoth);
  Save(shared_ / "beta.schema.yaml", Schema("beta", "b"));
  Save(shared_ / "beta.dict.yaml", "name: [\n...\n");
  Start();
  ASSERT_TRUE(Wait(State::kPartial));
  EXPECT_EQ((std::vector<std::string>{"alpha"}), Schemas());
  auto id = api_->create_session();
  ExpectTop(id, 'a', "初");
  Save(shared_ / "beta.dict.yaml", Dict("beta", "后"));
  ASSERT_TRUE(Wait());
  EXPECT_EQ((std::vector<std::string>{"alpha", "beta"}), Schemas());
  Select(id, "初");
  auto second = api_->create_session();
  ASSERT_TRUE(api_->select_schema(second, "beta"));
  ExpectTop(second, 'b', "后");
}

TEST_F(LiveBootstrapTest, SkipsBrokenFirstSchemaUntilItIsRepaired) {
  Save(shared_ / "default.yaml", kBoth);
  Save(shared_ / "alpha.schema.yaml", "schema: [\n");
  Save(shared_ / "alpha.dict.yaml", Dict("alpha", "前"));
  Save(shared_ / "beta.schema.yaml", Schema("beta", "b"));
  Save(shared_ / "beta.dict.yaml", Dict("beta", "后"));
  Start();
  ASSERT_TRUE(Wait(State::kPartial));
  EXPECT_EQ((std::vector<std::string>{"beta"}), Schemas());
  ExpectTop(api_->create_session(), 'b', "后");
  Save(shared_ / "alpha.schema.yaml", Schema("alpha", "a"));
  ASSERT_TRUE(Wait());
  EXPECT_EQ((std::vector<std::string>{"alpha", "beta"}), Schemas());
  auto first = api_->create_session();
  ASSERT_TRUE(api_->select_schema(first, "alpha"));
  ExpectTop(first, 'a', "前");
}

TEST_F(LiveBootstrapTest, RestoresPreferredSchemaFromFirstPublication) {
  Sources();
  Save(shared_ / "default.yaml", kBoth);
  Save(shared_ / "beta.schema.yaml", Schema("beta", "b"));
  Save(shared_ / "beta.dict.yaml", Dict("beta", "选"));
  Save(user_ / "user.yaml", "var: {previously_selected_schema: beta}\n");
  Start();
  ASSERT_TRUE(Wait());
  ASSERT_GE(revision_, 2u);
  EXPECT_EQ((std::vector<std::string>{"alpha", "beta"}), Schemas());
  ExpectTop(api_->create_session(), 'b', "选");
  Stop();

  // 即使后台在首次轮询前已完成全部编译，上一版清单仍能证明优先发布的是 beta。
  const auto build = user_ / "build";
  const auto first = Read(build / ".live-config.previous");
  ASSERT_NE(std::string::npos, first.find("beta.table.bin"));
  EXPECT_EQ(std::string::npos, first.find("alpha.table.bin"));
  Save(build / ".live-config", "configs: [\n");
  Save(shared_ / "alpha.schema.yaml", "schema: [\n");
  Start();
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ExpectTop(id, 'b', "选");
  ASSERT_TRUE(Wait(State::kPartial));
  EXPECT_EQ((std::vector<std::string>{"beta"}), Schemas());
  EXPECT_FALSE(api_->select_schema(id, "alpha"));
  EXPECT_FALSE(api_->select_schema(id, "missing"));
  Select(id, "选");
  ExpectTop(id, 'b', "选");
}

TEST_F(LiveBootstrapTest, RejectsEmptyEngineUntilSchemaIsUsable) {
  Sources();
  Save(shared_ / "alpha.schema.yaml",
       "schema: {schema_id: alpha, name: alpha, version: '1'}\n"
       "engine: {}\n"
       "translator: {dictionary: alpha}\n");
  Start();
  ASSERT_TRUE(Wait(State::kUnavailable));
  EXPECT_EQ(0u, api_->create_session());
  RimeSchemaList schemas{};
  EXPECT_FALSE(api_->get_schema_list(&schemas));
  EXPECT_EQ(0u, schemas.size);
  api_->free_schema_list(&schemas);
  Save(shared_ / "alpha.schema.yaml", Schema("alpha", "a"));
  ASSERT_TRUE(Wait());
  EXPECT_EQ((std::vector<std::string>{"alpha"}), Schemas());
  ExpectTop(api_->create_session(), 'a', "初");
}

TEST_F(LiveBootstrapTest, FallsBackWhenPreferredSchemaRequiresAllDictionaries) {
  Save(shared_ / "default.yaml", kBoth);
  Save(shared_ / "alpha.schema.yaml", Schema("alpha", "a", "beta"));
  Save(shared_ / "alpha.dict.yaml", "name: [\n...\n");
  Save(shared_ / "beta.schema.yaml", Schema("beta", "b"));
  Save(shared_ / "beta.dict.yaml", Dict("beta", "备"));
  Start();
  // 构建 alpha 的依赖已覆盖两个方案，失败后仍应单独尝试 beta。
  ASSERT_TRUE(Wait(State::kPartial));
  EXPECT_EQ((std::vector<std::string>{"beta"}), Schemas());
  auto id = api_->create_session();
  ExpectTop(id, 'b', "备");
  Save(shared_ / "alpha.dict.yaml", Dict("alpha", "修"));
  ASSERT_TRUE(Wait());
  EXPECT_EQ((std::vector<std::string>{"alpha", "beta"}), Schemas());
  Select(id, "备");
  ASSERT_TRUE(api_->select_schema(id, "alpha"));
  ExpectTop(id, 'a', "修");
}

TEST_F(LiveBootstrapTest,
       RebuildsAroundCorruptExternalTableWithoutOverwritingIt) {
  Sources();
  const auto table = user_ / "build" / "alpha.table.bin";
  const std::string corrupt = "incomplete table";
  Save(table, corrupt);
  const auto stamp = fs::last_write_time(table);
  Start();
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "初");
  Stop();
  EXPECT_EQ(corrupt, Read(table));
  EXPECT_EQ(stamp, fs::last_write_time(table));
}

TEST_F(LiveBootstrapTest, RefusesSessionWhenStagingDirectoryIsBlocked) {
  Sources();
  const auto blocked = user_ / "build";
  Save(blocked, "occupied");
  Initialize();
  RIME_STRUCT(RimeLiveConfigStatus, status);
  EXPECT_FALSE(api_->get_live_config_status(&status));
  EXPECT_EQ(0u, api_->create_session());
  Stop();
  EXPECT_EQ("occupied", Read(blocked));
}

TEST_F(LiveBootstrapTest, PreservesBrokenInstallationUntilRepaired) {
  Sources();
  const auto file = user_ / "installation.yaml";
  Save(file, "installation_id: [\n");
  Start();
  ASSERT_TRUE(Wait(State::kUnavailable));
  EXPECT_EQ(0u, api_->create_session());
  Stop();
  EXPECT_EQ("installation_id: [\n", Read(file));
  Save(file, "installation_id: existing\n");
  Start();
  ASSERT_TRUE(Wait());
  EXPECT_STREQ("existing", api_->get_user_id());
  ExpectTop(api_->create_session(), 'a', "初");
}

TEST_F(LiveBootstrapTest, WatchesAllFailedDictionariesForRepair) {
  Save(shared_ / "default.yaml", kBoth);
  Save(shared_ / "alpha.schema.yaml", Schema("alpha", "a"));
  Save(shared_ / "beta.schema.yaml", Schema("beta", "b"));
  Start();
  ASSERT_TRUE(Wait(State::kUnavailable));
  Save(shared_ / "beta.dict.yaml", Dict("beta", "先"));
  ASSERT_TRUE(Wait(State::kPartial));
  ExpectTop(api_->create_session(), 'b', "先");
  Save(shared_ / "alpha.dict.yaml", Dict("alpha", "后"));
  ASSERT_TRUE(Wait());
  EXPECT_EQ((std::vector<std::string>{"alpha", "beta"}), Schemas());
}

TEST_F(LiveBootstrapTest, ChecksUserDatabaseNameBeforePublishingAnyChanges) {
  Sources();
  Start();
  ASSERT_TRUE(Wait());
  Save(user_ / "alpha.custom.yaml",
       "patch: {translator/user_dict: ../escape, speller/algebra: "
       "['xform/^m$/x/']}\n");
  ASSERT_TRUE(Wait(State::kPartial));
  ExpectTop(api_->create_session(), 'a', "初");
  Save(user_ / "alpha.custom.yaml",
       "patch: {speller/algebra: ['xform/^m$/x/']}\n");
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'x', "初");
}

TEST_F(LiveBootstrapTest, AddsAndRemovesDictionaryDependenciesWithoutDeploy) {
  Sources();
  Start();
  ASSERT_TRUE(Wait());
  const auto patch = user_ / "alpha.custom.yaml";
  Save(patch,
       "patch: {schema/dependencies: [beta], speller/algebra: "
       "['xform/^m$/x/']}\n");
  ASSERT_TRUE(Wait(State::kPartial));
  ExpectTop(api_->create_session(), 'a', "初");
  Save(shared_ / "beta.dict.yaml", Dict("beta", "依"));
  Save(shared_ / "beta.schema.yaml",
       "schema: {schema_id: beta, name: beta, version: '1'}\n"
       "translator: {dictionary: beta}\n");
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'x', "初");
  ASSERT_TRUE(fs::remove(patch));
  ASSERT_TRUE(Wait());
  ExpectTop(api_->create_session(), 'a', "初");
}

}  // namespace
