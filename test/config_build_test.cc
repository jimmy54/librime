//
// Copyright RIME Developers
// Distributed under the BSD License
//

#include <filesystem>
#include <fstream>

#include <gtest/gtest.h>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <rime/config.h>
#include <rime/config/config_data.h>
#include <rime/config/config_source.h>

namespace {

namespace fs = std::filesystem;
using namespace rime;

class RimeConfigBuildTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::current_path() /
           boost::uuids::to_string(boost::uuids::random_generator()());
    created_ = fs::create_directory(dir_);
    ASSERT_TRUE(created_);
    fs::create_directory(dir_ / "user");
    resolver_.set_root_path(dir_ / "user");
    resolver_.set_fallback_root_path(dir_);
  }

  void TearDown() override {
    if (created_)
      fs::remove_all(dir_);
  }

  void Write(const string& name, const string& bytes) {
    std::ofstream out((dir_ / name).c_str(), std::ios::binary);
    out << bytes;
    out.close();
    ASSERT_TRUE(out.good());
  }

  FallbackResourceResolver resolver_{{"config", "", ".yaml"}};
  path dir_;
  bool created_ = false;
};

TEST_F(RimeConfigBuildTest, IncludesPresetsPatchesAndMissingDependencies) {
  Write("demo.schema.yaml",
        "schema: {schema_id: demo}\n"
        "punctuator: {import_preset: symbols}\n");
  Write("symbols.yaml", "punctuator: {__include: 'extra:/values'}\n");
  Write("extra.yaml", "values: {key: original}\n");
  Write("user/extra.custom.yaml", "patch: {values/key: custom}\n");
  Write("default.yaml", "menu: {page_size: 5}\n");
  auto result = BuildConfigInMemory(&resolver_, "demo.schema.yaml");
  ASSERT_TRUE(result.data) << result.error;
  EXPECT_TRUE(result.error.empty());
  EXPECT_EQ(dir_ / "demo.schema.yaml", result.dependencies.at("demo.schema"));
  EXPECT_EQ(dir_ / "symbols.yaml", result.dependencies.at("symbols"));
  EXPECT_EQ(dir_ / "user" / "extra.custom.yaml",
            result.dependencies.at("extra.custom"));
  EXPECT_EQ(dir_ / "user" / "demo.custom.yaml",
            result.dependencies.at("demo.custom"));
  Config cfg(result.data);
  EXPECT_EQ(5, cfg["menu"]["page_size"].ToInt());
  EXPECT_EQ("custom", cfg["punctuator"]["key"].ToString());
  EXPECT_EQ("missing",
            cfg["__build_info"]["checksums"]["demo.custom"].ToString());
  EXPECT_EQ(ConfigSourceChecksum(dir_ / "extra.yaml"),
            cfg["__build_info"]["checksums"]["extra"].ToString());
  EXPECT_FALSE(fs::exists(dir_ / "user" / "demo.schema.yaml"));
}

TEST_F(RimeConfigBuildTest, ExplicitPatchSuppressesAutoPatch) {
  Write("demo.yaml", "__patch: {key: explicit}\n");
  Write("demo.custom.yaml", "patch: [\n");
  auto result = BuildConfigInMemory(&resolver_, "demo");
  ASSERT_TRUE(result.data) << result.error;
  EXPECT_EQ(0u, result.dependencies.count("demo.custom"));
  EXPECT_EQ("explicit", Config(result.data)["key"].ToString());
}

TEST_F(RimeConfigBuildTest, FreshMetadataExcludesPriorBuildInputs) {
  Write("demo.yaml", "__build_info: {checksums: {stale: 1}}\nkey: value\n");
  auto result = BuildConfigInMemory(&resolver_, "demo");
  ASSERT_TRUE(result.data) << result.error;
  auto hashes = Config(result.data).GetMap("__build_info/checksums");
  ASSERT_TRUE(hashes);
  EXPECT_FALSE(hashes->HasKey("stale"));
}

TEST_F(RimeConfigBuildTest, RejectsNonMapBeforeAddingDefaultsAndMetadata) {
  Write("default.yaml", "menu: {page_size: 5}\n");
  Write("demo.yaml", "invalid scalar\n");
  Write("demo.schema.yaml", "[invalid sequence]\n");
  for (const string id : {"demo", "demo.schema"}) {
    auto result = BuildConfigInMemory(&resolver_, id);
    EXPECT_FALSE(result.data);
    EXPECT_NE(string::npos, result.error.find(id));
  }
}

TEST_F(RimeConfigBuildTest, AllowsEmptyRootsAndListDependencies) {
  Write("empty.yaml", "# empty config\n");
  EXPECT_TRUE(BuildConfigInMemory(&resolver_, "empty").data);
  Write("demo.yaml",
        "values: {__include: 'items:/'}\n"
        "more: {__include: 'list.custom:/'}\n");
  Write("items.yaml", "[one, two]\n");
  Write("list.custom.yaml", "[three]\n");
  auto result = BuildConfigInMemory(&resolver_, "demo");
  ASSERT_TRUE(result.data) << result.error;
  EXPECT_EQ("two", Config(result.data)["values"][1].ToString());
  EXPECT_EQ("three", Config(result.data)["more"][0].ToString());
}

TEST_F(RimeConfigBuildTest, DistinguishesMissingEmptyAndUnreadablePatch) {
  Write("demo.yaml", "key: original\n");
  auto patch = dir_ / "demo.custom.yaml";
  EXPECT_EQ("missing", ConfigSourceChecksum(patch));
  ASSERT_TRUE(fs::create_directory(patch));
  EXPECT_TRUE(ConfigSourceChecksum(patch).empty());
  auto broken = BuildConfigInMemory(&resolver_, "demo");
  EXPECT_FALSE(broken.data);
  EXPECT_NE(string::npos, broken.error.find("demo.custom"));
  ASSERT_TRUE(fs::remove(patch));
  Write("demo.custom.yaml", "");
  auto recovered = BuildConfigInMemory(&resolver_, "demo");
  ASSERT_TRUE(recovered.data) << recovered.error;
  EXPECT_FALSE(recovered.checksums.at("demo.custom").empty());
  EXPECT_NE("missing", recovered.checksums.at("demo.custom"));
  EXPECT_EQ("original", Config(recovered.data)["key"].ToString());
}

TEST_F(RimeConfigBuildTest, FailsForBrokenOptionalPatchAndRecovers) {
  Write("demo.yaml", "key: original\n");
  Write("demo.custom.yaml", "patch: [\n");
  auto broken = BuildConfigInMemory(&resolver_, "demo");
  EXPECT_FALSE(broken.data);
  EXPECT_NE(string::npos, broken.error.find("demo.custom"));
  EXPECT_EQ(dir_ / "demo.custom.yaml", broken.dependencies.at("demo.custom"));
  EXPECT_EQ(ConfigSourceChecksum(dir_ / "demo.custom.yaml"),
            broken.checksums.at("demo.custom"));
  Write("demo.custom.yaml", "patch: {key: recovered}\n");
  auto recovered = BuildConfigInMemory(&resolver_, "demo");
  ASSERT_TRUE(recovered.data) << recovered.error;
  EXPECT_EQ("recovered", Config(recovered.data)["key"].ToString());
}

TEST_F(RimeConfigBuildTest, RejectsRecursiveAliasesButAllowsSharedNodes) {
  Write("demo.yaml", "key: original\n");
  Write("demo.custom.yaml", "patch: &loop {recursive: [*loop]}\n");
  auto failed = BuildConfigInMemory(&resolver_, "demo");
  EXPECT_FALSE(failed.data);
  EXPECT_NE(string::npos, failed.error.find("demo.custom"));
  EXPECT_EQ(ConfigSourceChecksum(dir_ / "demo.custom.yaml"),
            failed.checksums.at("demo.custom"));
  Config plain;
  Write("loop.yaml", "seq: &loop [*loop]\n");
  EXPECT_FALSE(plain.LoadFromFile(dir_ / "loop.yaml"));
  Write("demo.custom.yaml", "patch: {left: &value {key: ok}, right: *value}\n");
  auto valid = BuildConfigInMemory(&resolver_, "demo");
  ASSERT_TRUE(valid.data) << valid.error;
  Config cfg(valid.data);
  EXPECT_EQ("ok", cfg["left"]["key"].ToString());
  EXPECT_EQ("ok", cfg["right"]["key"].ToString());
}

TEST_F(RimeConfigBuildTest, FailsForMissingRequiredDependencies) {
  Write("demo.yaml", "__include: 'required:/section'\n");
  auto missing = BuildConfigInMemory(&resolver_, "demo");
  EXPECT_FALSE(missing.data);
  EXPECT_NE(string::npos, missing.error.find("required"));
  EXPECT_EQ(dir_ / "user" / "required.yaml",
            missing.dependencies.at("required"));
  auto no_root = BuildConfigInMemory(&resolver_, "absent");
  EXPECT_FALSE(no_root.data);
  EXPECT_NE(string::npos, no_root.error.find("absent"));
}

TEST_F(RimeConfigBuildTest, RejectsBadDirectivesAndInvalidPatchType) {
  Write("demo.yaml", "__include: [wrong]\n");
  EXPECT_FALSE(BuildConfigInMemory(&resolver_, "demo").data);
  Write("demo.yaml", "key: value\n");
  Write("demo.custom.yaml", "patch: [not_a_map]\n");
  auto bad_patch = BuildConfigInMemory(&resolver_, "demo");
  EXPECT_FALSE(bad_patch.data);
  EXPECT_NE(string::npos, bad_patch.error.find("demo.custom"));
  Write("demo.custom.yaml", "bad scalar\n");
  auto invalid = BuildConfigInMemory(&resolver_, "demo");
  EXPECT_FALSE(invalid.data);
  EXPECT_NE(string::npos, invalid.error.find("demo.custom"));
}

#if !defined(_WIN32) || !defined(RIME_IMPORTS)
TEST_F(RimeConfigBuildTest, AtomicSavePreservesStateOnFailure) {
  Write("demo.yaml", "key: first\n");
  auto result = BuildConfigInMemory(&resolver_, "demo");
  ASSERT_TRUE(result.data) << result.error;
  auto output = dir_ / "output.yaml";
  ASSERT_TRUE(result.data->SaveToFileAtomic(output));
  EXPECT_EQ(output, result.data->file_path());
  EXPECT_FALSE(result.data->modified());
  auto original = ConfigSourceChecksum(output);
  Config cfg(result.data);
  ASSERT_TRUE(cfg.SetString("key", "second"));
  EXPECT_FALSE(result.data->SaveToFileAtomic(dir_ / "user"));
  EXPECT_EQ(output, result.data->file_path());
  EXPECT_TRUE(result.data->modified());
  EXPECT_EQ(original, ConfigSourceChecksum(output));
  ASSERT_TRUE(result.data->SaveToFileAtomic(result.data->file_path()));
  EXPECT_EQ(output, result.data->file_path());
  EXPECT_FALSE(result.data->modified());
  EXPECT_NE(original, ConfigSourceChecksum(output));
  for (const auto& entry : fs::directory_iterator(dir_))
    EXPECT_NE(".tmp", entry.path().extension());
}
#endif

TEST_F(RimeConfigBuildTest, BuilderDoesNotReuseAPreviousLiveResult) {
  ConfigComponent<ConfigBuilder> builder;
  const string id = (dir_.filename() / "demo").generic_to_utf8_string();
  Write("demo.yaml", "key: first\n");
  the<Config> first(builder.Create(id));
  ASSERT_TRUE(first);
  Write("demo.yaml", "__include: 'nonexistent:/section'\n");
  the<Config> failed(builder.Create(id));
  EXPECT_FALSE(failed);
  EXPECT_EQ("first", (*first)["key"].ToString());
}

TEST_F(RimeConfigBuildTest, MissingLoaderInputCanStillBeInitialized) {
  ConfigComponent<ConfigLoader> loader;
  const string id = (dir_.filename() / "new").generic_to_utf8_string();
  the<Config> data(loader.Create(id));
  ASSERT_TRUE(data);
  EXPECT_TRUE(data->SetInt("key", 1));
}

}  // namespace
