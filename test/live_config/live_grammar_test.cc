//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <darts.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <thread>

#include <rime/config.h>
#include <rime/gear/grammar.h>
#include <rime/live_resources.h>
#include <rime/resource.h>
#include <rime/service.h>
#include <rime/setup.h>
#include <rime_api.h>

namespace {
using namespace rime;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

// 写出标准 .gram 的头部和双数组。键分别是“甲乙”和“甲丙”的紧凑编码。
constexpr char kFirst[] = "\xb5\x32\x8e\x59";
constexpr char kSecond[] = "\xb5\x32\x8e\x19";

struct Header {
  char format[32] = "Rime::Grammar/1.0";
  uint32_t checksum = 0;
  uint32_t units = 0;
  int32_t offset = 4;
};

string Model(const char* key) {
  Darts::DoubleArray trie;
  const int value = 100000;
  EXPECT_EQ(0, trie.build(1, &key, nullptr, &value));
  Header header;
  header.units = static_cast<uint32_t>(trie.size());
  string data(reinterpret_cast<const char*>(&header), sizeof(header));
  data.append(static_cast<const char*>(trie.array()), trie.total_size());
  return data;
}

class PairGrammar final : public Grammar {
 public:
  PairGrammar(Config* config, string preferred)
      : config_(config), preferred_(std::move(preferred)) {}

  double Query(const string& context, const string& word, bool) override {
    // 插件允许保留配置至实例析构，首次输入才读取参数。
    int boost = 0;
    config_->GetInt("grammar/boost", &boost);
    return context == "甲" && word == preferred_ ? boost : 0;
  }

 private:
  Config* config_;
  string preferred_;
};

// 模拟已发布插件的工厂约定。它先按 language 查缓存，首次遇到此键时才解析路径。
class PairGrammarComponent final : public Grammar::Component {
 public:
  Grammar* Create(Config* config) override {
    string name;
    if (!config->GetString("grammar/language", &name) || name.empty())
      return nullptr;
    bool reject = false;
    if (config->GetBool("grammar/reject", &reject) && reject)
      return nullptr;
    auto& preferred = cache_[name];
    if (preferred.empty()) {
      the<ResourceResolver> resolver(
          Service::instance().CreateResourceResolver({"gram_db", "", ".gram"}));
      std::ifstream in(resolver->ResolvePath(name), std::ios::binary);
      Header header;
      if (!in.read(reinterpret_cast<char*>(&header), sizeof(header)) ||
          header.units != 256 || header.offset != 4)
        return nullptr;
      uint32_t units[256];
      if (!in.read(reinterpret_cast<char*>(units), sizeof(units)))
        return nullptr;
      Darts::DoubleArray trie;
      trie.set_array(units, 256);
      preferred = trie.exactMatchSearch<int>(kFirst) > 0 ? "乙" : "丙";
    }
    return new PairGrammar(config, preferred);
  }

 private:
  map<string, string> cache_;
};

// 精确停在首次校验阶段，避免以词典大小或机器速度猜测后台是否已经发布。
class PausedValidator : public LiveGrammarValidator {
 public:
  explicit PausedValidator(std::future<bool> result, bool has_first = false)
      : result_(std::move(result)), has_first_(has_first) {}

  bool Validate(const path&) override {
    if (!result_.valid())
      return true;
    entered.set_value();
    if (result_.wait_for(10s) != std::future_status::ready)
      return false;
    const bool accepted = result_.get();
    // 模拟插件回调查询初始方案。构建线程不能等待自己发布，也不能泄露半成品。
    RimeSchemaList list{};
    auto* api = rime_get_api();
    const bool published = api->get_schema_list(&list);
    api->free_schema_list(&list);
    return accepted && published == has_first_;
  }

  std::promise<void> entered;

 private:
  std::future<bool> result_;
  bool has_first_;
};

class LiveGrammarTest : public testing::Test {
 protected:
  void SetUp() override {
    auto dir =
        fs::temp_directory_path() /
        ("rime-grammar-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(dir));
    root_ = dir;
    shared_ = root_ / "shared";
    user_ = root_ / "user";
    fs::create_directory(shared_);
    fs::create_directory(user_);
    Save(shared_ / "default.yaml",
         "config_version: '1'\nschema_list: [{schema: pair}]\n");
    Save(shared_ / "pair.schema.yaml",
         "schema: {schema_id: pair, name: 组句, version: '1'}\n"
         "engine:\n"
         "  processors: [speller, selector, express_editor]\n"
         "  segmentors: [abc_segmentor, fallback_segmentor]\n"
         "  translators: [table_translator]\n"
         "translator: {dictionary: pair, enable_user_dict: false, "
         "enable_sentence: true, enable_completion: false, max_homographs: 2}\n"
         "speller: {alphabet: ab}\n"
         "grammar: {language: left, boost: 20}\n");
    Save(shared_ / "pair.dict.yaml",
         "---\nname: pair\nversion: "
         "'1'\n...\n甲\ta\t99\n乙\tb\t80\n丙\tb\t90\n");
    Save(shared_ / "left.gram", Model(kFirst));
  }

  void TearDown() override {
    Stop();
    if (!root_.empty())
      fs::remove_all(root_);
  }

  void Save(const fs::path& file, const string& contents) {
    const auto temporary = root_ / "pending";
    std::ofstream stream(temporary, std::ios::binary);
    stream << contents;
    stream.close();
    ASSERT_TRUE(stream.good());
    fs::last_write_time(temporary, stamp_);
    fs::rename(temporary, file);
  }

  void Start(bool register_grammar = true,
             PausedValidator* validator = nullptr) {
    revision_ = 0;
    const auto shared = shared_.u8string();
    const auto user = user_.u8string();
    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = shared.c_str();
    traits.user_data_dir = user.c_str();
    traits.app_name = "rime.live_config_test";
    traits.min_log_level = 2;
    traits.log_dir = "";
    const char* modules[] = {"core", "dict", "gears", nullptr};
    traits.modules = modules;
    api_->setup(&traits);
    if (validator) {
      LoadModules(modules);
      Registry::instance().Register("live_grammar_validator", validator);
    }
    if (register_grammar)
      Registry::instance().Register("grammar", new PairGrammarComponent);
    api_->initialize(&traits);
    running_ = true;
  }

  void Stop() {
    if (running_)
      api_->finalize();
    running_ = false;
  }

  testing::AssertionResult Wait(bool success = true) {
    RIME_STRUCT(RimeLiveConfigStatus, status);
    auto deadline = std::chrono::steady_clock::now() + 10s;
    do {
      if (!api_->get_live_config_status(&status) || api_->is_maintenance_mode())
        return testing::AssertionFailure() << "动态服务不可用";
      if (status.revision > revision_ && !status.preparing) {
        revision_ = status.revision;
        if (!status.ready || success != (status.error[0] == 0))
          return testing::AssertionFailure()
                 << "检查状态异常 #" << revision_ << " " << status.error;
        return testing::AssertionSuccess();
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return testing::AssertionFailure() << "未检测到模型变更 #" << revision_;
  }

  void ExpectPair(RimeSessionId id, const char* text) {
    ASSERT_NE(0u, id);
    api_->clear_composition(id);
    ASSERT_TRUE(api_->process_key(id, 'a', 0));
    ASSERT_TRUE(api_->process_key(id, 'b', 0));
    RIME_STRUCT(RimeContext, context);
    ASSERT_TRUE(api_->get_context(id, &context));
    EXPECT_GT(context.menu.num_candidates, 0);
    if (context.menu.num_candidates)
      EXPECT_STREQ(text, context.menu.candidates[0].text);
    api_->free_context(&context);
  }

  void Commit(RimeSessionId id, const char* text) {
    ASSERT_TRUE(api_->select_candidate_on_current_page(id, 0));
    ExpectCommit(id, text);
  }

  void ExpectCommit(RimeSessionId id, const char* text) {
    RIME_STRUCT(RimeCommit, commit);
    ASSERT_TRUE(api_->get_commit(id, &commit));
    EXPECT_STREQ(text, commit.text);
    api_->free_commit(&commit);
  }

  void PlainSources() {
    // 暂停依赖方案的校验。主方案只有显式编码，能在没有二进制索引时直接查词。
    Save(shared_ / "default.yaml",
         "config_version: '1'\nschema_list: [{schema: plain}]\n");
    Save(shared_ / "plain.schema.yaml",
         "schema: {schema_id: plain, name: 首选, version: '1', dependencies: "
         "[pair]}\n"
         "engine:\n"
         "  processors: [speller, punctuator, selector, express_editor]\n"
         "  segmentors: [abc_segmentor, punct_segmentor, fallback_segmentor]\n"
         "  translators: [punct_translator, table_translator]\n"
         "  filters: [single_char_filter, uniquifier]\n"
         "translator: {dictionary: plain, enable_user_dict: false, "
         "enable_completion: true, enable_sentence: false}\n"
         "punctuator: {half_shape: {',': {commit: '，'}}}\n"
         "speller: {alphabet: ab23m, auto_clear: auto, "
         "algebra: ['xform/^m$/23/']}\n");
    Save(shared_ / "plain.dict.yaml",
         "---\nname: plain\nversion: "
         "'1'\n..."
         "\n后\ta\t50\n先\ta\t100\n先\ta\t80\n词组\tb\t200\n字\tb\t100\n数\tm"
         "\t90\n");
  }

  RimeApi* api_ = rime_get_api();
  fs::path root_, shared_, user_;
  fs::file_time_type stamp_ = fs::file_time_type::clock::now();
  uint64_t revision_ = 0;
  bool running_ = false;
};

TEST_F(LiveGrammarTest, FirstSessionsAreIndependentWhileBuildIsPaused) {
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto discarded = api_->create_session();
  ASSERT_NE(0u, discarded);
  api_->cleanup_all_sessions();
  EXPECT_FALSE(api_->find_session(discarded));
  auto first = api_->create_session();
  auto second = api_->create_session();
  auto removed = api_->create_session();
  ASSERT_NE(0u, first);
  ASSERT_NE(0u, second);
  ASSERT_NE(first, second);
  ASSERT_TRUE(api_->find_session(first));
  ASSERT_TRUE(api_->destroy_session(removed));
  EXPECT_FALSE(api_->find_session(removed));
  api_->cleanup_stale_sessions();
  ASSERT_TRUE(api_->find_session(second));
  // 前端创建后通常立即清空组字和刷新空候选框，不应因此等待词典。
  api_->clear_composition(first);
  EXPECT_FALSE(api_->commit_composition(first));
  RIME_STRUCT(RimeContext, empty);
  ASSERT_TRUE(api_->get_context(first, &empty));
  EXPECT_EQ(0, empty.composition.length);
  EXPECT_EQ(0, empty.menu.num_candidates);
  api_->free_context(&empty);
  RIME_STRUCT(RimeCommit, commit);
  EXPECT_FALSE(api_->get_commit(first, &commit));
  EXPECT_STREQ("", api_->get_input(first));
  EXPECT_EQ(0u, api_->get_caret_pos(first));
  EXPECT_FALSE(api_->select_candidate(first, 0));
  RimeCandidateListIterator iterator{};
  EXPECT_FALSE(api_->candidate_list_begin(first, &iterator));
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  EXPECT_FALSE(status.ready);
  EXPECT_TRUE(status.preparing);
  resume.set_value(true);
  ASSERT_TRUE(api_->process_key(first, 'a', 0));
  ASSERT_TRUE(api_->set_input(second, "ab"));
  EXPECT_STREQ("a", api_->get_input(first));
  Commit(second, "甲乙");
  ASSERT_TRUE(api_->process_key(first, 'b', 0));
  Commit(first, "甲乙");
}

TEST_F(LiveGrammarTest, StartupKeysAndStatusDoNotWaitForResources) {
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto first = api_->create_session();
  auto second = api_->create_session();
  ASSERT_NE(0u, first);
  ASSERT_NE(0u, second);
  // 校验器只能在本线程读完状态、预编辑和输入后继续。超时为失败兜底。
  RIME_STRUCT(RimeStatus, status);
  ASSERT_TRUE(api_->get_status(first, &status));
  EXPECT_STREQ("pair", status.schema_id);
  EXPECT_STREQ("组句", status.schema_name);
  EXPECT_FALSE(status.is_disabled);
  EXPECT_FALSE(status.is_composing);
  api_->free_status(&status);
  api_->set_option(first, "private_mode", True);
  api_->set_property(first, "client", "test");
  EXPECT_FALSE(api_->process_key(first, 0xff1b, 0));
  ASSERT_TRUE(api_->process_key(first, 'a', 0));
  ASSERT_TRUE(api_->get_status(first, &status));
  EXPECT_TRUE(status.is_composing);
  api_->free_status(&status);
  RIME_STRUCT(RimeContext, ctx);
  ASSERT_TRUE(api_->get_context(first, &ctx));
  EXPECT_STREQ("a", ctx.composition.preedit);
  api_->free_context(&ctx);
  ASSERT_TRUE(api_->process_key(first, 'b', 0));
  EXPECT_STREQ("ab", api_->get_input(first));
  ASSERT_TRUE(api_->simulate_key_sequence(second, "ab{BackSpace}"));
  EXPECT_STREQ("a", api_->get_input(second));
  api_->clear_composition(second);
  EXPECT_STREQ("", api_->get_input(second));
  ASSERT_TRUE(api_->set_input(second, "ab"));
  api_->set_caret_pos(second, 1);
  RIME_STRUCT(RimeLiveConfigStatus, live);
  ASSERT_TRUE(api_->get_live_config_status(&live));
  ASSERT_TRUE(live.preparing && !live.ready && !live.revision);
  resume.set_value(true);
  ASSERT_TRUE(Wait());
  ASSERT_TRUE(api_->get_context(first, &ctx));
  ASSERT_GT(ctx.menu.num_candidates, 0);
  EXPECT_STREQ("甲乙", ctx.menu.candidates[0].text);
  api_->free_context(&ctx);
  EXPECT_TRUE(api_->get_option(first, "private_mode"));
  char property[16]{};
  ASSERT_TRUE(api_->get_property(first, "client", property, sizeof(property)));
  EXPECT_STREQ("test", property);
  Commit(first, "甲乙");
  ASSERT_TRUE(api_->get_context(second, &ctx));
  api_->free_context(&ctx);
  EXPECT_EQ(1u, api_->get_caret_pos(second));
  EXPECT_STREQ("ab", api_->get_input(second));
  api_->set_caret_pos(second, 2);
  Commit(second, "甲乙");
}

TEST_F(LiveGrammarTest, StartupCandidatesStayStableUntilSelection) {
  PlainSources();
  Save(shared_ / "next.dict.yaml",
       "---\nname: next\nversion: '1'\n...\n新\ta\t100\n");
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ASSERT_TRUE(api_->process_key(id, 'a', 0));
  RIME_STRUCT(RimeContext, ctx);
  ASSERT_TRUE(api_->get_context(id, &ctx));
  ASSERT_EQ(2, ctx.menu.num_candidates);
  EXPECT_STREQ("先", ctx.menu.candidates[0].text);
  EXPECT_STREQ("后", ctx.menu.candidates[1].text);
  api_->free_context(&ctx);
  auto other = api_->create_session();
  ASSERT_TRUE(api_->simulate_key_sequence(other, "a{space}"));
  RIME_STRUCT(RimeCommit, commit);
  ASSERT_TRUE(api_->get_commit(other, &commit));
  EXPECT_STREQ("先", commit.text);
  api_->free_commit(&commit);
  EXPECT_FALSE(api_->get_commit(other, &commit));
  RIME_STRUCT(RimeLiveConfigStatus, live);
  ASSERT_TRUE(api_->get_live_config_status(&live));
  ASSERT_TRUE(live.preparing && !live.ready);
  api_->set_option(id, "private_mode", True);
  Save(user_ / "plain.custom.yaml", "patch: {translator/dictionary: next}\n");
  resume.set_value(true);
  ASSERT_TRUE(Wait());
  Commit(id, "先");
  ASSERT_TRUE(api_->process_key(id, 'a', 0));
  Commit(id, "新");
}

TEST_F(LiveGrammarTest, StartupUsesSchemaForDigitsPunctuationAndRanking) {
  PlainSources();
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  auto check = [&] {
    EXPECT_TRUE(api_->simulate_key_sequence(id, "a{comma}"));
    ExpectCommit(id, "先，");
    EXPECT_TRUE(api_->simulate_key_sequence(id, "b{space}"));
    ExpectCommit(id, "字");
    EXPECT_TRUE(api_->process_key(id, '2', 0));
    EXPECT_TRUE(api_->process_key(id, '3', 0));
    EXPECT_STREQ("23", api_->get_input(id));
    RIME_STRUCT(RimeContext, ctx);
    ASSERT_TRUE(api_->get_context(id, &ctx));
    ASSERT_GT(ctx.menu.num_candidates, 0);
    EXPECT_STREQ("数", ctx.menu.candidates[0].text);
    api_->free_context(&ctx);
    EXPECT_TRUE(api_->process_key(id, ' ', 0));
    ExpectCommit(id, "数");
    ASSERT_TRUE(api_->process_key(id, 'm', 0));
    ASSERT_TRUE(api_->get_context(id, &ctx));
    EXPECT_EQ(0, ctx.menu.num_candidates);
    api_->free_context(&ctx);
    api_->clear_composition(id);
  };
  check();
  RIME_STRUCT(RimeLiveConfigStatus, live);
  ASSERT_TRUE(api_->get_live_config_status(&live));
  ASSERT_TRUE(live.preparing && !live.ready);
  resume.set_value(true);
  ASSERT_TRUE(Wait());
  check();
}

TEST_F(LiveGrammarTest, StartupStatusDoesNotOpenUnchangedDictionary) {
  PlainSources();
  Save(user_ / "plain.custom.yaml",
       "patch: {translator/enable_user_dict: true}\n");
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto id = api_->create_session();
  ASSERT_TRUE(api_->process_key(id, 'a', 0));
  resume.set_value(true);
  ASSERT_TRUE(Wait());
  RIME_STRUCT(RimeStatus, status);
  ASSERT_TRUE(api_->get_status(id, &status));
  EXPECT_TRUE(status.is_composing);
  api_->free_status(&status);
  char schema[32]{};
  ASSERT_TRUE(api_->get_current_schema(id, schema, sizeof(schema)));
  EXPECT_STREQ("plain", schema);
  EXPECT_FALSE(fs::exists(user_ / "plain.userdb"));
  RIME_STRUCT(RimeContext, ctx);
  ASSERT_TRUE(api_->get_context(id, &ctx));
  EXPECT_TRUE(fs::exists(user_ / "plain.userdb"));
  EXPECT_GT(ctx.menu.num_candidates, 0);
  api_->free_context(&ctx);
  Commit(id, "先");
}

TEST_F(LiveGrammarTest, StartupStatusPicksUpReplacementWithoutTyping) {
  PlainSources();
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto id = api_->create_session();
  RIME_STRUCT(RimeStatus, status);
  ASSERT_TRUE(api_->get_status(id, &status));
  EXPECT_STREQ("首选", status.schema_name);
  api_->free_status(&status);
  Save(user_ / "plain.custom.yaml", "patch: {schema/name: 改名}\n");
  resume.set_value(true);
  ASSERT_TRUE(Wait());
  ASSERT_TRUE(api_->get_status(id, &status));
  EXPECT_STREQ("改名", status.schema_name);
  api_->free_status(&status);
}

TEST_F(LiveGrammarTest, StartupSchemaShortcutsUsePublishedSchemesOnly) {
  PlainSources();
  Save(shared_ / "default.yaml",
       "config_version: '1'\nschema_list: [{schema: plain}, {schema: pair}]\n");
  Save(user_ / "plain.custom.yaml",
       "patch:\n"
       "  engine/processors: [key_binder, speller, selector, express_editor]\n"
       "  key_binder/bindings:\n"
       "    - {when: always, accept: Control+1, select: .next}\n"
       "    - {when: always, accept: Control+2, select: pair}\n"
       "    - {when: always, accept: Control+3, select: absent}\n");
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto next = api_->create_session();
  auto named = api_->create_session();
  auto missing = api_->create_session();
  auto check = [&](RimeSessionId id, const char* expected) {
    RIME_STRUCT(RimeStatus, status);
    ASSERT_TRUE(api_->get_status(id, &status));
    EXPECT_STREQ(expected, status.schema_id);
    api_->free_status(&status);
  };
  ASSERT_TRUE(api_->process_key(next, '1', 4));
  ASSERT_TRUE(api_->process_key(named, '2', 4));
  ASSERT_TRUE(api_->process_key(missing, '3', 4));
  for (auto id : {next, named, missing})
    check(id, "plain");
  ASSERT_TRUE(api_->process_key(named, 'a', 0));
  RIME_STRUCT(RimeLiveConfigStatus, live);
  ASSERT_TRUE(api_->get_live_config_status(&live));
  ASSERT_TRUE(live.preparing && !live.ready);
  resume.set_value(true);
  ASSERT_TRUE(Wait());
  check(next, "pair");
  check(missing, "plain");
  check(named, "plain");
  EXPECT_STREQ("a", api_->get_input(named));
  api_->clear_composition(named);
  check(named, "pair");
  ExpectPair(named, "甲乙");
}

TEST_F(LiveGrammarTest, StartupInputSurvivesFailedBuildAndRepair) {
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ASSERT_TRUE(api_->process_key(id, 'a', 0));
  EXPECT_STREQ("a", api_->get_input(id));
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  ASSERT_TRUE(status.preparing && !status.ready);
  resume.set_value(false);
  auto deadline = std::chrono::steady_clock::now() + 10s;
  do {
    ASSERT_TRUE(api_->get_live_config_status(&status));
    if (!status.preparing)
      break;
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < deadline);
  ASSERT_FALSE(status.preparing);
  ASSERT_FALSE(status.ready);
  EXPECT_FALSE(api_->process_key(id, 'b', 0));
  EXPECT_STREQ("a", api_->get_input(id));
  revision_ = status.revision;
  Save(shared_ / "left.gram", Model(kSecond));
  ASSERT_TRUE(Wait());
  ASSERT_TRUE(api_->process_key(id, 'b', 0));
  Commit(id, "甲丙");
}

TEST_F(LiveGrammarTest, FirstSessionSurvivesFailedBuildAndRepair) {
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future());
  auto entered = validator->entered.get_future();
  Start(true, validator);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  resume.set_value(false);
  // 首键不再充当后台任务的同步点。先确认本轮确实失败，再验证拒绝新输入。
  RimeSchemaList list{};
  ASSERT_FALSE(api_->get_schema_list(&list));
  EXPECT_FALSE(api_->process_key(id, 'a', 0));
  EXPECT_TRUE(api_->find_session(id));
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  EXPECT_FALSE(status.ready);
  EXPECT_FALSE(status.preparing);
  EXPECT_NE(0, status.error[0]);
  EXPECT_EQ(0u, api_->create_session());
  revision_ = status.revision;
  Save(shared_ / "left.gram", Model(kSecond));
  ASSERT_TRUE(Wait());
  EXPECT_STREQ("", api_->get_input(id));
  ASSERT_TRUE(api_->simulate_key_sequence(id, "ab"));
  Commit(id, "甲丙");
}

TEST_F(LiveGrammarTest, FirstSessionCanSwitchAfterLearningInFirstBatch) {
  Save(shared_ / "default.yaml",
       "config_version: '1'\nschema_list: [{schema: learn}, {schema: pair}]\n");
  Save(shared_ / "learn.schema.yaml",
       "schema: {schema_id: learn, name: 先, version: '1'}\n"
       "engine:\n"
       "  processors: [speller, selector, express_editor]\n"
       "  segmentors: [abc_segmentor, fallback_segmentor]\n"
       "  translators: [table_translator]\n"
       "translator: {dictionary: learn, enable_user_dict: true, "
       "enable_completion: false, enable_sentence: false}\n"
       "speller: {alphabet: ab}\n");
  Save(shared_ / "learn.dict.yaml",
       "---\nname: learn\nversion: '1'\n...\n先\ta\t100\n后\ta\t50\n");
  std::promise<bool> resume;
  auto* validator = new PausedValidator(resume.get_future(), true);
  auto entered = validator->entered.get_future();
  Start(true, validator);
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ASSERT_EQ(std::future_status::ready, entered.wait_for(10s));
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  ASSERT_TRUE(status.ready && status.preparing);
  ASSERT_TRUE(api_->process_key(id, 'a', 0));
  Commit(id, "先");
  // 用户明确切方案不受自动更新的学习撤销窗口限制。
  resume.set_value(true);
  ASSERT_TRUE(api_->select_schema(id, "pair"));
  ExpectPair(id, "甲乙");
  Commit(id, "甲乙");
}

TEST_F(LiveGrammarTest, ReplacesCachedModelAndPreservesComposition) {
  Start();
  ASSERT_TRUE(Wait());
  auto held = api_->create_session();
  ExpectPair(held, "甲乙");
  Save(shared_ / "left.gram", Model(kSecond));
  ASSERT_TRUE(Wait());
  ExpectPair(api_->create_session(), "甲丙");
  Commit(held, "甲乙");
  ExpectPair(held, "甲丙");
  RimeConfig schema{};
  ASSERT_TRUE(api_->schema_open("pair", &schema));
  EXPECT_STREQ("left", api_->config_get_cstring(&schema, "grammar/language"));
  api_->config_close(&schema);
}

TEST_F(LiveGrammarTest, RebindsLanguageAndRecoversWhenFileAppears) {
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  ExpectPair(id, "甲乙");
  api_->clear_composition(id);
  Save(user_ / "pair.custom.yaml", "patch: {grammar/language: right}\n");
  ASSERT_TRUE(Wait(false));
  ExpectPair(api_->create_session(), "甲乙");
  Save(user_ / "right.gram", Model(kSecond));
  ASSERT_TRUE(Wait());
  ExpectPair(id, "甲丙");
  api_->clear_composition(id);
  Save(user_ / "pair.custom.yaml", "patch: {grammar/language: ''}\n");
  ASSERT_TRUE(Wait());
  ExpectPair(id, "甲丙");
  api_->clear_composition(id);
  ASSERT_TRUE(fs::remove(user_ / "pair.custom.yaml"));
  ASSERT_TRUE(Wait());
  ExpectPair(id, "甲乙");
}

TEST_F(LiveGrammarTest, WorksWithoutOptionalGrammarPlugin) {
  ASSERT_TRUE(fs::remove(shared_ / "left.gram"));
  Start(false);
  ASSERT_TRUE(Wait());
  ExpectPair(api_->create_session(), "甲丙");
  Save(user_ / "pair.custom.yaml", "patch: {grammar/language: right}\n");
  ASSERT_TRUE(Wait());
  ExpectPair(api_->create_session(), "甲丙");
}

TEST_F(LiveGrammarTest, RequiresModelOnlyForTranslatorsThatConstructPoet) {
  ASSERT_TRUE(fs::remove(shared_ / "left.gram"));
  const auto patch = user_ / "pair.custom.yaml";
  Save(patch, "patch: {translator/enable_sentence: false}\n");
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  ASSERT_NE(0u, id);
  ASSERT_TRUE(api_->process_key(id, 'a', 0));
  Commit(id, "甲");

  // 三种开关都能单独让码表翻译器使用模型。脚本翻译器即使与码表
  // 翻译器共用命名空间且禁用组句，也会构造 Poet。
  for (const char* setting :
       {"translator/sentence_over_completion: true",
        "translator/contextual_suggestions: true",
        "engine/translators: [table_translator, script_translator]",
        "engine/translators: [r10n_translator]"}) {
    SCOPED_TRACE(setting);
    Save(patch, string("patch: {translator/enable_sentence: false, ") +
                    setting + "}\n");
    ASSERT_TRUE(Wait(false));
  }
  ASSERT_TRUE(fs::remove(patch));
  ASSERT_TRUE(Wait(false));
  Save(shared_ / "left.gram", Model(kFirst));
  ASSERT_TRUE(Wait());
  ExpectPair(id, "甲乙");
}

TEST_F(LiveGrammarTest, RestoresLastGoodVersionAndRejectsDamagedModels) {
  Start();
  ASSERT_TRUE(Wait());
  Save(user_ / "left.gram", Model(kSecond));
  ASSERT_TRUE(Wait());
  ExpectPair(api_->create_session(), "甲丙");
  Stop();

  Save(user_ / "left.gram", "Rime::Grammar/1.0");
  Start();
  ExpectPair(api_->create_session(), "甲丙");
  ASSERT_TRUE(Wait(false));
  auto bad = Model(kFirst);
  bad[0] = 'X';
  Save(user_ / "left.gram", bad);
  ASSERT_TRUE(Wait(false));
  bad = Model(kFirst);
  const int32_t bad_offset = -1;
  std::memcpy(bad.data() + offsetof(Header, offset), &bad_offset,
              sizeof(bad_offset));
  Save(user_ / "left.gram", bad);
  ASSERT_TRUE(Wait(false));
  bad = Model(kFirst);
  const uint32_t out_of_range = 0x7ffffc00;
  std::memcpy(bad.data() + sizeof(Header), &out_of_range, sizeof(out_of_range));
  Save(user_ / "left.gram", bad);
  ASSERT_TRUE(Wait(false));
  ExpectPair(api_->create_session(), "甲丙");
  ASSERT_TRUE(fs::remove(user_ / "left.gram"));
  ASSERT_TRUE(Wait());
  ExpectPair(api_->create_session(), "甲乙");
}

TEST_F(LiveGrammarTest, PreservesOldEngineWhenPluginCannotCreateModel) {
  Start();
  ASSERT_TRUE(Wait());
  auto id = api_->create_session();
  ExpectPair(id, "甲乙");
  api_->clear_composition(id);

  // 工厂只能在会话线程调用。即使文件通过后台校验，插件仍有可能拒绝模型。
  Save(user_ / "pair.custom.yaml", "patch: {grammar/reject: true}\n");
  ASSERT_TRUE(Wait());
  ExpectPair(id, "甲乙");
  EXPECT_EQ(0u, api_->create_session());
  ASSERT_TRUE(fs::remove(user_ / "pair.custom.yaml"));
  ASSERT_TRUE(Wait());
  ExpectPair(api_->create_session(), "甲乙");
}
}  // namespace
