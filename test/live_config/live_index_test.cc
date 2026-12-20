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
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Page = std::vector<std::pair<std::string, std::string>>;

// 两个方案共用主码表、反查库和扩展包，但各自的 Prism 对同一个音节有不同的拼写。
std::string SchemaSource(const std::string& id) {
  return "schema: {schema_id: " + id + ", name: " + id +
         ", version: '1'}\n"
         "engine:\n"
         "  processors: [speller, selector, express_editor]\n"
         "  segmentors: [abc_segmentor, fallback_segmentor]\n"
         "  translators: [table_translator]\n"
         "  filters: [reverse_lookup_filter@codes]\n"
         "translator:\n"
         "  dictionary: base\n"
         "  prism: " +
         id +
         "\n"
         "  packs: [addon]\n"
         "  enable_completion: false\n"
         "  enable_sentence: false\n"
         "  enable_user_dict: false\n"
         "codes: {dictionary: base, tags: [abc], overwrite_comment: true}\n"
         "speller:\n"
         "  alphabet: abcdefghijklmnopqrstuvwxyz\n" +
         (id == "beta" ? "  algebra: ['xform/^m$/n/']\n" : "");
}

std::string DictSource(const std::string& first = "旧") {
  return "---\nname: base\nversion: '1'\n"
         "import_tables: [parts]\nvocabulary: weights\n...\n" +
         first +
         "\tm\t90\n"
         "乙\tm\t80\n丙\tm\t70\n丁\tm\t60\n戊\tm\t50\n"
         "素\tp\n朴\tp\n基\tf\t1\n";
}

std::string ExtraSource(const std::string& name, const std::string& row) {
  return "---\nname: " + name + "\nversion: '1'\n...\n" + row + "\n";
}

class LiveIndexTest : public testing::Test {
 protected:
  void SetUp() override {
    auto root =
        fs::temp_directory_path() /
        ("rime-index-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(root));
    root_ = root;
    dir_ = root_ / "user";
    ASSERT_TRUE(fs::create_directory(dir_));
    ASSERT_TRUE(fs::create_directory(root_ / "shared"));
    shared_ = (root_ / "shared").u8string();
    Save("default.yaml",
         "config_version: '1'\nmenu: {page_size: 2}\n"
         "schema_list: [{schema: alpha}, {schema: beta}]\n");
    Save("alpha.schema.yaml", SchemaSource("alpha"));
    Save("beta.schema.yaml", SchemaSource("beta"));
    Save("base.dict.yaml", DictSource());
    Save("addon.dict.yaml", ExtraSource("addon", "扩\tf\t90"));
    Save("weights.txt", "素\t90\n朴\t10\n");
    Save("parts.dict.yaml", ExtraSource("parts", "辅\tt\t10"));
    fs::rename(dir_ / "parts.dict.yaml", root_ / "shared" / "parts.dict.yaml");

    RIME_STRUCT_INIT(RimeTraits, traits_);
    traits_.app_name = "rime.live_config_test";
    traits_.log_dir = "";
    traits_.min_log_level = 2;
    traits_.shared_data_dir = shared_.c_str();
    Deploy(true);
    ASSERT_TRUE(Wait());
  }

  void TearDown() override {
    api_->finalize();
    if (!root_.empty())
      fs::remove_all(root_);
  }

  void Deploy(bool live) {
    user_ = dir_.u8string();
    traits_.user_data_dir = user_.c_str();
    traits_.enable_live_config = RIME_LIVE_CONFIG_DISABLED;
    api_->setup(&traits_);
    api_->deployer_initialize(&traits_);
    ASSERT_TRUE(api_->run_task("workspace_update"));
    api_->finalize();
    traits_.enable_live_config =
        live ? RIME_LIVE_CONFIG_DEFAULT : RIME_LIVE_CONFIG_DISABLED;
    api_->initialize(&traits_);
  }

  void CopySources(const fs::path& target) {
    ASSERT_TRUE(fs::create_directory(target));
    for (const auto& file : fs::directory_iterator(dir_)) {
      if (file.is_regular_file() && file.path().filename() != "user.yaml")
        fs::copy_file(file, target / file.path().filename());
    }
    dir_ = target;
  }

  void StartLive() {
    user_ = dir_.u8string();
    traits_.user_data_dir = user_.c_str();
    traits_.enable_live_config = True;
    api_->initialize(&traits_);
    revision_ = 0;
  }

  // 每次保存都使用同一个修改时间，包括用户目录替换共享目录同名文件。
  void Save(const char* file, const std::string& data) {
    auto temporary = dir_ / "edit.tmp";
    std::ofstream stream(temporary, std::ios::binary);
    stream << data;
    stream.close();
    ASSERT_TRUE(stream.good());
    fs::last_write_time(temporary, timestamp_);
    fs::rename(temporary, dir_ / file);
  }

  testing::AssertionResult Wait(bool success = true) {
    RIME_STRUCT(RimeLiveConfigStatus, status);
    auto until = std::chrono::steady_clock::now() + 10s;
    do {
      if (api_->get_live_config_status(&status) &&
          status.revision > revision_) {
        revision_ = status.revision;
        if (success != (status.error[0] == '\0'))
          return testing::AssertionFailure()
                 << "第 " << revision_ << " 批期望成功状态 " << success
                 << "，实际错误 " << status.error;
        return testing::AssertionSuccess();
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < until);
    return testing::AssertionFailure()
           << "未观察到第 " << revision_ + 1 << " 批索引检查结果";
  }

  RimeSessionId Session(const char* schema = "alpha") {
    auto id = api_->create_session();
    EXPECT_NE(0u, id);
    char current[32]{};
    EXPECT_TRUE(api_->get_current_schema(id, current, sizeof(current)));
    if (std::string(current) != schema)
      EXPECT_TRUE(api_->select_schema(id, schema));
    api_->set_option(id, "private_mode", True);
    return id;
  }

  Page Read(RimeSessionId id, int page = 0) {
    RIME_STRUCT(RimeContext, ctx);
    Page result;
    if (!api_->get_context(id, &ctx)) {
      ADD_FAILURE() << "读取候选失败";
      return result;
    }
    EXPECT_EQ(page, ctx.menu.page_no);
    for (int i = 0; i < ctx.menu.num_candidates; ++i) {
      const auto& item = ctx.menu.candidates[i];
      result.emplace_back(item.text, item.comment ? item.comment : "");
    }
    api_->free_context(&ctx);
    return result;
  }

  Page Type(RimeSessionId id, char key) {
    api_->clear_composition(id);
    EXPECT_TRUE(api_->process_key(id, key, 0));
    return Read(id);
  }

  void ExpectTop(RimeSessionId id, char key, const std::string& text) {
    SCOPED_TRACE(std::string(1, key));
    auto page = Type(id, key);
    ASSERT_FALSE(page.empty());
    EXPECT_EQ(text, page.front().first);
  }

  void ExpectSelection(RimeSessionId id, const std::string& text) {
    ASSERT_TRUE(api_->select_candidate_on_current_page(id, 0));
    RIME_STRUCT(RimeCommit, commit);
    ASSERT_TRUE(api_->get_commit(id, &commit));
    EXPECT_EQ(text, commit.text);
    api_->free_commit(&commit);
    EXPECT_FALSE(api_->get_commit(id, &commit));
  }

  // 禁止动态更新覆盖或删除显式部署生成的二进制文件。
  std::map<fs::path, std::string> Baseline() {
    std::map<fs::path, std::string> result;
    for (const auto& file : fs::directory_iterator(dir_ / "build")) {
      if (file.path().extension() == ".bin") {
        std::ifstream stream(file.path(), std::ios::binary);
        result[file.path()] =
            std::string(std::istreambuf_iterator<char>(stream), {});
      }
    }
    return result;
  }

  // 按清单中的实际引用判定资源是否复用，避免依赖文件系统时间精度。
  fs::path Published(const std::string& name) {
    std::ifstream in(dir_ / "build" / ".live-config");
    const std::string yaml((std::istreambuf_iterator<char>(in)), {});
    auto pos = yaml.find("/" + name + "\"");
    if (pos != std::string::npos) {
      auto start = yaml.rfind('"', pos);
      if (start != std::string::npos) {
        auto version = yaml.substr(start + 1, pos - start - 1);
        if (!version.empty() && version.front() != '.' &&
            !fs::path(version).has_parent_path()) {
          auto file = dir_ / "build" / ".live-index" / version / name;
          if (fs::is_regular_file(file))
            return file;
        }
      }
    }
    ADD_FAILURE() << "清单中未找到 " << name;
    return {};
  }

  RimeApi* api_ = rime_get_api();
  RimeTraits traits_{};
  fs::path root_;
  fs::path dir_;
  std::string user_;
  std::string shared_;
  fs::file_time_type timestamp_ = fs::file_time_type::clock::now();
  uint64_t revision_ = 0;
};

TEST_F(LiveIndexTest, ReplacesOneSpellingAndRestoresItOnDeletion) {
  const auto before = Baseline();
  ASSERT_EQ(5u, before.size());
  auto alpha = Session();
  auto beta = Session("beta");
  const auto original = Type(alpha, 'm');
  ASSERT_EQ(2u, original.size());
  EXPECT_EQ(original, Type(beta, 'n'));
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/^m$/x/']}\n");
  ASSERT_TRUE(Wait());
  EXPECT_EQ(original, Read(alpha));
  EXPECT_EQ(original, Type(Session(), 'x'));
  EXPECT_TRUE(Type(alpha, 'm').empty());
  EXPECT_EQ(original, Type(alpha, 'x'));
  EXPECT_EQ(original, Type(beta, 'n'));
  EXPECT_TRUE(Type(beta, 'x').empty());
  ASSERT_TRUE(fs::remove(dir_ / "alpha.custom.yaml"));
  ASSERT_TRUE(Wait());
  EXPECT_TRUE(Type(alpha, 'x').empty());
  EXPECT_EQ(original, Type(alpha, 'm'));
  EXPECT_EQ(before, Baseline());
}

TEST_F(LiveIndexTest, RefreshesBothPrismsWhileOldReadersKeepTheirPages) {
  const auto before = Baseline();
  auto old = Session();
  auto beta = Session("beta");
  auto idle = Session();
  ExpectTop(old, 'm', "旧");
  ExpectTop(beta, 'n', "旧");
  ASSERT_TRUE(api_->change_page(old, False));
  const auto second = Read(old, 1);
  ASSERT_EQ(2u, second.size());
  EXPECT_EQ("丙", second[0].first);

  // 加入排在原音节前的新码，旧 Prism 若配上新表会读到错误的词。
  Save("base.dict.yaml", DictSource("新") + "首\ta\t80\n");
  ASSERT_TRUE(Wait());
  ExpectTop(idle, 'a', "首");
  ExpectTop(idle, 'm', "新");
  ExpectTop(Session("beta"), 'n', "新");
  ExpectTop(Session("beta"), 'a', "首");
  ExpectTop(idle, 'f', "扩");
  EXPECT_EQ(second, Read(old, 1));
  ExpectSelection(old, "丙");
  ExpectTop(old, 'm', "新");
  EXPECT_TRUE(api_->get_option(old, "private_mode"));
  ExpectSelection(beta, "旧");
  ExpectTop(beta, 'n', "新");
  EXPECT_EQ(before, Baseline());
}

TEST_F(LiveIndexTest, TracksOverlaysWeightsPacksAndSameStampDictionaryEdits) {
  const auto before = Baseline();
  auto id = Session();
  auto beta = Session("beta");
  ExpectTop(id, 'p', "素");
  ExpectTop(id, 'f', "扩");
  ExpectTop(id, 't', "辅");
  Save("base.dict.yaml", DictSource("新"));
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'm', "新");
  ExpectTop(beta, 'n', "新");

  Save("weights.txt", "素\t10\n朴\t90\n");
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'p', "朴");
  Save("addon.dict.yaml", ExtraSource("addon", "增\tf\t90"));
  ASSERT_TRUE(Wait());
  ExpectTop(beta, 'f', "增");
  Save("parts.dict.yaml", ExtraSource("parts", "补\tt\t10"));
  ASSERT_TRUE(Wait());
  ExpectTop(id, 't', "补");
  ASSERT_TRUE(fs::remove(dir_ / "parts.dict.yaml"));
  ASSERT_TRUE(Wait());
  ExpectTop(beta, 't', "辅");
  ExpectTop(id, 'm', "新");
  EXPECT_EQ(before, Baseline());
}

TEST_F(LiveIndexTest, PinsIteratorAndReverseLookupAcrossMultipleVersions) {
  // 保留一个已发布的动态版本，越过后续两个版本后仍能读取旧菜单和注释。
  Save("base.dict.yaml", DictSource("初") + "乙\tz\t80\n");
  ASSERT_TRUE(Wait());
  auto id = Session();
  auto page = Type(id, 'm');
  ASSERT_EQ(2u, page.size());
  EXPECT_EQ("初", page.front().first);
  EXPECT_NE(std::string::npos, page[1].second.find('z'));
  RimeCandidateListIterator it{};
  ASSERT_TRUE(api_->candidate_list_begin(id, &it));
  EXPECT_TRUE(api_->candidate_list_next(&it));
  EXPECT_STREQ("初", it.candidate.text);
  Save("base.dict.yaml", DictSource("中"));
  auto middle = Wait();
  ExpectTop(Session(), 'm', "中");
  Save("base.dict.yaml", DictSource("末") + "甲\ta\t10\n");
  auto last = Wait();
  auto latest = Type(Session(), 'm');
  EXPECT_EQ(page, Read(id));
  EXPECT_TRUE(api_->candidate_list_next(&it));
  EXPECT_STREQ("乙", it.candidate.text);
  EXPECT_TRUE(api_->candidate_list_next(&it));
  EXPECT_STREQ("丙", it.candidate.text);
  EXPECT_STREQ("m", it.candidate.comment);
  api_->candidate_list_end(&it);
  ASSERT_TRUE(middle);
  ASSERT_TRUE(last);
  ASSERT_EQ(2u, latest.size());
  EXPECT_EQ("末", latest.front().first);
  EXPECT_EQ("m", latest[1].second);
  ExpectTop(id, 'm', "末");
}

TEST_F(LiveIndexTest, RejectsBrokenInputsAndRetriesWhenDependenciesAppear) {
  auto id = Session();
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/^m$/x/']}\n");
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'x', "旧");
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/[/x/']}\n");
  ASSERT_TRUE(Wait(false));
  ExpectTop(id, 'x', "旧");
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/^m$/y/']}\n");
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'y', "旧");

  Save("base.dict.yaml", "name: [\n...\n");
  ASSERT_TRUE(Wait(false));
  ExpectTop(id, 'y', "旧");
  auto missing = DictSource("新");
  missing.replace(missing.find("[parts]"), 7, "[future]");
  Save("base.dict.yaml", missing);
  ASSERT_TRUE(Wait(false));
  ExpectTop(Session("beta"), 'n', "旧");
  // 缺失的导入表修复之前，独立保存且合法的拼写变更也必须保留在待发布批次。
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/^m$/q/']}\n");
  ASSERT_TRUE(Wait(false));
  ExpectTop(id, 'y', "旧");
  EXPECT_TRUE(Type(id, 'q').empty());
  Save("future.dict.yaml", ExtraSource("future", "新引\tt\t10"));
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'q', "新");
  ExpectTop(id, 't', "新引");

  // 扩展表有独立的校验和，既不能静默丢词，也不能引入主表中没有的音节。
  for (const auto& bad_pack : {std::string("---\nname: addon\n...\n"),
                               ExtraSource("addon", "误\tf\tnan!"),
                               ExtraSource("addon", "误\tw\t100")}) {
    SCOPED_TRACE(bad_pack);
    Save("addon.dict.yaml", bad_pack);
    ASSERT_TRUE(Wait(false));
    ExpectTop(id, 'f', "扩");
  }
  Save("addon.dict.yaml", ExtraSource("addon", "修\tf\t90"));
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'f', "修");
  Save("weights.txt", "素\tbad\n朴\t90\n");
  ASSERT_TRUE(Wait(false));
  ExpectTop(id, 'p', "素");
  Save("weights.txt", "素\t10\n朴\t90\n");
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'p', "朴");
}

TEST_F(LiveIndexTest, MatchesCleanDeploymentAndRestartsWithLastGoodPair) {
  const std::string changed = DictSource("新") + "首\ta\t30\n";
  Save("base.dict.yaml", changed);
  ASSERT_TRUE(Wait());
  const auto alpha_prism = Published("alpha.prism.bin");
  std::map<std::string, fs::path> reused;
  for (const auto* file : {"base.table.bin", "base.reverse.bin",
                           "addon.table.bin", "beta.prism.bin"})
    reused[file] = Published(file);
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/^m$/x/']}\n");
  ASSERT_TRUE(Wait());
  EXPECT_NE(alpha_prism, Published("alpha.prism.bin"));
  for (const auto& [file, path] : reused)
    EXPECT_EQ(path, Published(file));
  auto id = Session();
  auto first = Type(id, 'x');
  ASSERT_EQ(2u, first.size());
  EXPECT_EQ("新", first.front().first);
  ASSERT_TRUE(api_->change_page(id, False));
  auto second = Read(id, 1);
  ASSERT_EQ(2u, second.size());
  ExpectSelection(id, "丙");
  auto beta = Type(Session("beta"), 'n');

  api_->finalize();
  Save("base.dict.yaml", "name: [\n...\n");
  StartLive();
  ASSERT_TRUE(Wait(false));
  EXPECT_EQ(first, Type(Session(), 'x'));
  EXPECT_EQ(beta, Type(Session("beta"), 'n'));

  api_->finalize();
  Save("base.dict.yaml", changed);
  CopySources(root_ / "clean");
  Deploy(false);
  id = Session();
  EXPECT_EQ(first, Type(id, 'x'));
  ASSERT_TRUE(api_->change_page(id, False));
  EXPECT_EQ(second, Read(id, 1));
  ExpectSelection(id, "丙");
  EXPECT_EQ(beta, Type(Session("beta"), 'n'));
}

TEST_F(LiveIndexTest, FallsBackAsAGroupWhenPublishedPrismIsCorrupted) {
  Save("base.dict.yaml", DictSource("初"));
  ASSERT_TRUE(Wait());
  Save("base.dict.yaml", DictSource("末") + "首\ta\t80\n");
  ASSERT_TRUE(Wait());
  ExpectTop(Session("beta"), 'n', "末");
  const auto file = Published("beta.prism.bin");
  ASSERT_FALSE(file.empty());
  api_->finalize();
  // 只损坏第二个方案。第一个方案也应回退，禁止和当前表拼接。
  fs::resize_file(file, 8);
  Save("base.dict.yaml", "name: [\n...\n");
  StartLive();
  ASSERT_TRUE(Wait(false));
  ExpectTop(Session(), 'm', "初");
  ExpectTop(Session("beta"), 'n', "初");
  EXPECT_TRUE(Type(Session(), 'a').empty());
  Save("base.dict.yaml", DictSource("修"));
  ASSERT_TRUE(Wait());
  ExpectTop(Session(), 'm', "修");
}

TEST_F(LiveIndexTest, PublicationFailureKeepsOnlineTables) {
  const auto before = Baseline();
  auto generations = [&] {
    size_t count = 0;
    for (const auto& entry :
         fs::directory_iterator(dir_ / "build" / ".live-index"))
      count += entry.is_directory();
    return count;
  };
  const auto original = generations();
  auto id = Session();
  ExpectTop(id, 'm', "旧");
  // 用目录占住清单目标路径，无需依赖当前用户的文件权限。
  const auto manifest = dir_ / "build" / ".live-config";
  if (fs::is_regular_file(manifest))
    fs::rename(manifest, root_ / "saved");
  ASSERT_TRUE(fs::create_directory(manifest));
  Save("base.dict.yaml", DictSource("新"));
  ASSERT_TRUE(Wait(false));
  EXPECT_EQ(original, generations());
  ExpectTop(id, 'm', "旧");
  ExpectTop(Session("beta"), 'n', "旧");
  EXPECT_EQ(before, Baseline());
  ASSERT_TRUE(fs::remove(manifest));
  Save("base.dict.yaml", DictSource("终") + "首\ta\t80\n");
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'm', "终");
  EXPECT_EQ(before, Baseline());
}

TEST_F(LiveIndexTest, PublishesLatestSaveWithoutPausingTyping) {
  auto id = Session();
  auto old = Session();
  ExpectTop(old, 'm', "旧");
  for (int i = 0; i < 25; ++i) {
    Save("base.dict.yaml",
         i % 2 ? DictSource("甲") : DictSource("中") + "首\ta\t80\n");
    EXPECT_FALSE(api_->is_maintenance_mode());
    auto page = Type(id, 'm');
    ASSERT_EQ(2u, page.size());
    const auto& text = page.front().first;
    EXPECT_TRUE(text == "旧" || text == "中" || text == "甲") << text;
    EXPECT_EQ("m", page.front().second);
    std::this_thread::sleep_for(40ms);
  }
  Save("base.dict.yaml", DictSource("终") + "末\tz\t10\n");
  // 允许防抖窗口之间的中间版本。最后一个版本必须能被观察到。
  const auto until = std::chrono::steady_clock::now() + 10s;
  while (true) {
    ASSERT_TRUE(Wait());
    auto page = Type(id, 'm');
    ASSERT_EQ(2u, page.size());
    if (page.front().first == "终")
      break;
    ASSERT_LT(std::chrono::steady_clock::now(), until);
  }
  ExpectTop(id, 'z', "末");
  ExpectTop(Session("beta"), 'n', "终");
  ExpectSelection(old, "旧");
}

TEST_F(LiveIndexTest, RequiresMatchingPrebuiltTablesAndPrisms) {
  api_->finalize();
  // 事先在另一个工作区构建完整的一组新二进制。在线阶段没有任何词典源。
  const auto original = dir_;
  CopySources(root_ / "donor");
  Save("base.dict.yaml", DictSource("新") + "首\ta\t80\n");
  Deploy(false);
  api_->finalize();
  const auto donor = dir_ / "build";
  dir_ = original;
  ASSERT_TRUE(fs::remove(dir_ / "base.dict.yaml"));
  ASSERT_TRUE(fs::remove(dir_ / "addon.dict.yaml"));
  ASSERT_TRUE(fs::remove(root_ / "shared" / "parts.dict.yaml"));
  StartLive();
  ASSERT_TRUE(Wait());
  auto id = Session();
  ExpectTop(id, 'm', "旧");
  auto replace = [&](const char* name) {
    auto tmp = dir_ / "new.bin";
    fs::copy_file(donor / name, tmp);
    fs::rename(tmp, dir_ / "build" / name);
  };
  replace("alpha.prism.bin");
  ASSERT_TRUE(Wait(false));
  ExpectTop(Session(), 'm', "旧");
  replace("base.table.bin");
  ASSERT_TRUE(Wait(false));
  ExpectTop(Session(), 'm', "旧");
  for (const auto* file : {"base.reverse.bin", "addon.table.bin",
                           "alpha.prism.bin", "beta.prism.bin"})
    replace(file);
  ASSERT_TRUE(Wait());
  ExpectTop(Session("beta"), 'n', "新");
  ExpectSelection(id, "旧");
  ExpectTop(id, 'm', "新");
  ExpectTop(id, 'a', "首");
  ExpectTop(id, 'f', "扩");
}

TEST_F(LiveIndexTest, RejectsConflictingRulesForSharedPrism) {
  auto a = Session();
  auto b = Session("beta");
  const auto original = Published("alpha.prism.bin");
  Save("beta.custom.yaml", "patch: {translator/prism: alpha}\n");
  ASSERT_TRUE(Wait(false));
  RIME_STRUCT(RimeLiveConfigStatus, status);
  ASSERT_TRUE(api_->get_live_config_status(&status));
  EXPECT_NE(std::string::npos,
            std::string(status.error).find("alpha.prism.bin"));
  EXPECT_EQ(original, Published("alpha.prism.bin"));
  ExpectTop(a, 'm', "旧");
  ExpectTop(b, 'n', "旧");
  ExpectTop(Session("beta"), 'n', "旧");

  // 两个主翻译器对 m 采用相同规则后，可以共用同一个 Prism。
  Save("beta.custom.yaml",
       "patch: {translator/prism: alpha, speller/algebra: []}\n");
  ASSERT_TRUE(Wait());
  ExpectSelection(b, "旧");
  EXPECT_TRUE(Type(b, 'n').empty());
  EXPECT_EQ(Type(a, 'm'), Type(b, 'm'));
  ExpectTop(Session("beta"), 'm', "旧");
}

TEST_F(LiveIndexTest, RebindsPrismWithoutBorrowingUnrelatedRules) {
  Save("default.custom.yaml", "patch: {schema_list: [{schema: alpha}]}\n");
  Save("alpha.custom.yaml", "patch: {translator/prism: beta}\n");
  ASSERT_TRUE(Wait());
  auto id = Session();
  // beta 原来的二进制将 m 改写为 n，alpha 使用相同文件名也须按自己的规则生成。
  ExpectTop(id, 'm', "旧");
  EXPECT_TRUE(Type(id, 'n').empty());
  const auto prism = Published("beta.prism.bin");
  Save("alpha.custom.yaml",
       "patch: {translator/prism: beta, speller/alphabet: mn}\n");
  ASSERT_TRUE(Wait());
  EXPECT_EQ(prism, Published("beta.prism.bin"));
  ExpectTop(id, 'm', "旧");
}

TEST_F(LiveIndexTest, BuildsNewDictionaryBindingAndRestoresSharedGroup) {
  const auto before = Baseline();
  const auto base = Published("base.table.bin");
  auto id = Session();
  ExpectTop(id, 'm', "旧");
  Save("alpha.custom.yaml",
       "patch:\n"
       "  translator/dictionary: fresh\n"
       "  translator/prism: fresh\n"
       "  translator/packs: []\n"
       "  codes/dictionary: fresh\n");
  ASSERT_TRUE(Wait(false));
  ExpectTop(Session(), 'm', "旧");
  Save("fresh.dict.yaml", ExtraSource("fresh", "新\ta\t80"));
  ASSERT_TRUE(Wait());
  auto fresh = Type(Session(), 'a');
  ASSERT_EQ(1u, fresh.size());
  EXPECT_EQ("新", fresh[0].first);
  EXPECT_EQ("a", fresh[0].second);
  EXPECT_EQ(base, Published("base.table.bin"));
  ExpectTop(Session("beta"), 'n', "旧");
  ExpectSelection(id, "旧");
  ExpectTop(id, 'a', "新");
  ASSERT_TRUE(fs::remove(dir_ / "alpha.custom.yaml"));
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'm', "旧");
  ExpectTop(id, 'f', "扩");
  EXPECT_EQ(base, Published("base.table.bin"));
  EXPECT_EQ(before, Baseline());
}

TEST_F(LiveIndexTest, UsesSpellingFromDictionaryOnlyDependency) {
  api_->finalize();
  CopySources(root_ / "dependency");
  Save("default.yaml", "config_version: '1'\nschema_list: [{schema: alpha}]\n");
  Save("alpha.schema.yaml",
       "schema: {schema_id: alpha, name: alpha, version: '1', dependencies: "
       "[beta]}\n"
       "engine:\n"
       "  processors: [speller, selector, express_editor]\n"
       "  segmentors: [abc_segmentor, fallback_segmentor]\n"
       "  translators: [table_translator@aux]\n"
       "aux: {dictionary: base, prism: beta, enable_user_dict: false}\n"
       "speller: {alphabet: abcdefghijklmnopqrstuvwxyz}\n");
  Save("beta.schema.yaml",
       "schema: {schema_id: beta, name: beta, version: '1'}\n"
       "translator: {dictionary: base, prism: beta}\n"
       "speller: {algebra: ['xform/^m$/n/']}\n");
  revision_ = 0;
  Deploy(true);
  ASSERT_TRUE(Wait());
  auto id = Session();
  ExpectTop(id, 'n', "旧");
  Save("beta.custom.yaml", "patch: {speller/algebra: ['xform/^m$/q/']}\n");
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'q', "旧");
  EXPECT_TRUE(Type(id, 'n').empty());
  Save("base.dict.yaml", DictSource("新"));
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'q', "新");
}

TEST_F(LiveIndexTest, ReportsBadConfigWhileDictionaryIsAlsoDirty) {
  auto a = Session();
  auto b = Session("beta");
  // 同一批有配置解析失败和词典更新。即使没进入索引构建也必须结束该批检查。
  Save("alpha.custom.yaml", "patch: [\n");
  Save("base.dict.yaml", DictSource("新") + "首\ta\t90\n");
  ASSERT_TRUE(Wait(false));
  ExpectTop(a, 'm', "旧");
  ExpectTop(b, 'n', "旧");
  EXPECT_TRUE(Type(Session(), 'a').empty());

  // 只修复配置，之前未发布的词典变化也要生效。
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/^m$/x/']}\n");
  ASSERT_TRUE(Wait());
  ExpectTop(a, 'x', "新");
  ExpectTop(b, 'n', "新");
  ExpectTop(Session(), 'a', "首");
}

TEST_F(LiveIndexTest, IgnoresUnfinishedBuildAndCleansUpAfterRetry) {
  const auto baseline = Baseline();
  api_->finalize();
  const auto index = dir_ / "build" / ".live-index";
  const auto unfinished = index / "tmp-01234567-89ab-4cde-8012-3456789abcde";
  ASSERT_TRUE(fs::create_directories(unfinished / "out"));
  // 模拟写入中途退出，未封存的零散产物不能成为重启时的候选版本。
  std::ofstream(unfinished / "out" / "alpha.prism.bin") << "partial";
  StartLive();
  ASSERT_TRUE(Wait());
  auto id = Session();
  ExpectTop(id, 'm', "旧");
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/[/x/']}\n");
  ASSERT_TRUE(Wait(false));
  for (const auto& entry : fs::directory_iterator(index)) {
    if (entry.path() != unfinished)
      EXPECT_NE(0u, entry.path().filename().string().find("tmp-"));
  }
  ExpectTop(id, 'm', "旧");
  Save("alpha.custom.yaml", "patch: {speller/algebra: ['xform/^m$/x/']}\n");
  ASSERT_TRUE(Wait());
  ExpectTop(id, 'x', "旧");
  EXPECT_FALSE(fs::exists(unfinished));
  EXPECT_EQ(baseline, Baseline());
}

TEST_F(LiveIndexTest, ReclaimsRetiredFilesOnlyAfterLastReaderLeaves) {
  Save("base.dict.yaml", DictSource("初") + "首\ta\t90\n");
  ASSERT_TRUE(Wait());
  const auto held = Published("base.table.bin");
  ASSERT_FALSE(held.empty());
  auto first = Session();
  auto last = Session("beta");
  ExpectTop(first, 'm', "初");
  ExpectTop(last, 'n', "初");

  Save("base.dict.yaml", DictSource("中"));
  ASSERT_TRUE(Wait());
  ASSERT_TRUE(api_->destroy_session(first));
  Save("base.dict.yaml", DictSource("末") + "尾\tz\t40\n");
  ASSERT_TRUE(Wait());
  const auto previous = Published("base.table.bin");
  ASSERT_NE(held, previous);
  // 此时保留初版文件的只有第二个读者，当前及上一清单都已不再引用它。
  EXPECT_TRUE(fs::is_regular_file(held));
  ExpectSelection(last, "初");
  ASSERT_TRUE(api_->destroy_session(last));
  Save("base.dict.yaml", DictSource("终"));
  ASSERT_TRUE(Wait());
  EXPECT_FALSE(fs::exists(held.parent_path()));
  EXPECT_TRUE(fs::is_regular_file(previous));
  ExpectTop(Session("beta"), 'n', "终");
}

}  // namespace
