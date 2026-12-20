//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>

#include <rime/algo/algebra.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/reverse_lookup_dictionary.h>

namespace {

using namespace rime;
namespace fs = std::filesystem;

class LiveIndexFormatTest : public testing::Test {
 protected:
  void SetUp() override {
    const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto dir =
        fs::temp_directory_path() / ("rime-index-format-" + std::to_string(id));
    ASSERT_TRUE(fs::create_directory(dir));
    root_ = dir;
    table_ = root_ / "test.table.bin";
    prism_ = root_ / "test.prism.bin";
    reverse_ = root_ / "test.reverse.bin";
    Syllabary syllables{"a", "b"};
    Vocabulary entries;
    const SyllableId code[] = {0, 1, 0, 1};
    ASSERT_TRUE(entries.AddEntry("甲", code, 1, 0));
    ASSERT_TRUE(entries.AddEntry("甲乙甲乙", code, 4, 0));
    ASSERT_TRUE(entries.AddEntry("乙", code + 1, 1, 0));
    Table table(table_);
    ASSERT_TRUE(table.Build(syllables, entries, entries.entries.size(), 42));
    ASSERT_TRUE(table.Save());
    Prism prism(prism_);
    ASSERT_TRUE(prism.Build(syllables, nullptr, 42));
    ASSERT_TRUE(prism.Save());
    ReverseDb reverse(reverse_);
    ASSERT_TRUE(reverse.Build(nullptr, syllables, entries, {}, 42));
    ASSERT_TRUE(reverse.Save());
  }

  void TearDown() override {
    if (!root_.empty())
      fs::remove_all(root_);
  }

  static void Overwrite(const path& file, size_t offset, uint32_t value) {
    std::fstream out(file.c_str(),
                     std::ios::binary | std::ios::in | std::ios::out);
    out.seekp(offset);
    out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    out.close();
    ASSERT_TRUE(out.good());
  }

  template <class Index>
  static void CheckTruncation(Index& index) {
    ASSERT_TRUE(index.Load());
    ASSERT_TRUE(index.Validate());
    const size_t size = index.file_size();
    index.Close();
    // 不在原映射尚未释放时截断文件。
    for (size_t bytes : {size - 1, size_t(1), size_t(0)}) {
      fs::resize_file(index.file_path(), bytes);
      EXPECT_FALSE(index.Load());
      EXPECT_FALSE(index.IsOpen());
      EXPECT_FALSE(index.Validate());
    }
  }

  path root_;
  path table_;
  path prism_;
  path reverse_;
};

TEST_F(LiveIndexFormatTest, RejectsTruncatedIndexesAndClosesInvalidMappings) {
  Table table(table_);
  Prism prism(prism_);
  ReverseDb reverse(reverse_);
  CheckTruncation(table);
  CheckTruncation(prism);
  CheckTruncation(reverse);
}

TEST_F(LiveIndexFormatTest, RejectsInvalidOffsetsAndLengthsBeforeDereference) {
  Overwrite(table_, offsetof(table::Metadata, syllabary), 0x80000000);
  Overwrite(prism_, offsetof(prism::Metadata, double_array_size), 0xffffff00);
  Overwrite(reverse_, offsetof(reverse::Metadata, value_trie), 0x7fffffff);
  EXPECT_FALSE(Table(table_).Load());
  EXPECT_FALSE(Prism(prism_).Load());
  EXPECT_FALSE(ReverseDb(reverse_).Load());
}

TEST_F(LiveIndexFormatTest, RejectsMalformedVersions) {
  Overwrite(table_, sizeof("Rime::Table/") - 1, 0x78787878);
  Overwrite(prism_, sizeof("Rime::Prism/5.0") - 1, 0x78787878);
  Overwrite(reverse_, sizeof("Rime::Reverse/") - 1, 0x78787878);
  EXPECT_FALSE(Table(table_).Load());
  EXPECT_FALSE(Prism(prism_).Load());
  EXPECT_FALSE(ReverseDb(reverse_).Load());
}

TEST_F(LiveIndexFormatTest, RejectsCorruptNestedEntriesDuringInspection) {
  Table table(table_);
  Prism prism(prism_);
  ReverseDb reverse(reverse_);
  ASSERT_TRUE(table.Load());
  ASSERT_TRUE(prism.Load());
  ASSERT_TRUE(reverse.Load());
  auto* meta = table.metadata();
  const auto entry =
      reinterpret_cast<const char*>(&meta->index->at[0].entries.at) -
      reinterpret_cast<const char*>(meta);
  auto* header = prism.Find<prism::Metadata>(0);
  ASSERT_TRUE(header);
  const auto root =
      header->double_array.get() - reinterpret_cast<const char*>(header);
  auto* db = reverse.metadata();
  const auto value = reinterpret_cast<const char*>(db->index.at.get()) -
                     reinterpret_cast<const char*>(db);
  table.Close();
  prism.Close();
  reverse.Close();
  Overwrite(table_, entry, 0x7fffffff);
  Overwrite(prism_, root, 0x7ffffc00);
  Overwrite(reverse_, value, 0xffffffff);
  // 快速映射成功。耗时的逐条检查只在后台执行。
  ASSERT_TRUE(table.Load());
  ASSERT_TRUE(prism.Load());
  ASSERT_TRUE(reverse.Load());
  EXPECT_FALSE(table.Validate());
  EXPECT_FALSE(prism.Validate());
  EXPECT_FALSE(reverse.Validate());
  prism.Close();
  Overwrite(prism_, root, 1);
  ASSERT_TRUE(prism.Load());
  EXPECT_FALSE(prism.Validate());
}

TEST_F(LiveIndexFormatTest, RejectsReachablePrismCycleAndDuplicateSpelling) {
  Prism prism(prism_);
  ASSERT_TRUE(prism.Load());
  ASSERT_TRUE(prism.Validate());
  const auto* header = prism.Find<prism::Metadata>(0);
  ASSERT_TRUE(header);
  const auto array =
      header->double_array.get() - reinterpret_cast<const char*>(header);
  const auto* units =
      static_cast<const Darts::Details::DoubleArrayUnit*>(prism.trie().array());
  const auto a = units[0].offset() ^ 'a';
  const auto b = units[0].offset() ^ 'b';
  ASSERT_TRUE(units[a].has_leaf());
  ASSERT_TRUE(units[b].has_leaf());
  const auto leaf_a = a ^ units[a].offset();
  const auto leaf_b = b ^ units[b].offset();
  const auto first = static_cast<uint32_t>(units[leaf_a].value());
  const auto second = static_cast<uint32_t>(units[leaf_b].value());
  ASSERT_NE(first, second);
  prism.Close();
  // 两个叶子都引用同一编号，数组长度和所有偏移量仍然合法。
  Overwrite(prism_, array + leaf_b * sizeof(*units), 0x80000000u | first);
  ASSERT_TRUE(prism.Load());
  EXPECT_FALSE(prism.Validate());
  prism.Close();
  Overwrite(prism_, array + leaf_b * sizeof(*units), 0x80000000u | second);
  // Darts 的低八位是标签，位 10 起是短偏移。让 a 的基址与根相同，
  // 每次补全 a 都会回到自身。不能实际对坏索引调用 ExpandSearch。
  Overwrite(prism_, array + a * sizeof(*units), ('a' << 10) | 'a');
  ASSERT_TRUE(prism.Load());
  EXPECT_FALSE(prism.Validate());
}

TEST_F(LiveIndexFormatTest, ValidatesPrismPrefixesAcrossBlocksAndUtf8Bytes) {
  Syllabary syllables{"a", "aa", "abc", "字", "字母"};
  for (int i = 0; i < 600; ++i)
    syllables.insert("aa" + std::to_string(i));
  Prism prism(prism_);
  ASSERT_TRUE(prism.Build(syllables));
  ASSERT_TRUE(prism.Save());
  ASSERT_TRUE(prism.Load());
  ASSERT_TRUE(prism.Validate());
  vector<Prism::Match> matches;
  prism.ExpandSearch("a", &matches, 0);
  EXPECT_EQ(603u, matches.size());
  prism.ExpandSearch("字", &matches, 0);
  EXPECT_EQ(2u, matches.size());
  prism.Close();
  Overwrite(prism_, offsetof(prism::Metadata, max_key_length), 1);
  ASSERT_TRUE(prism.Load());
  EXPECT_FALSE(prism.Validate());
}

TEST_F(LiveIndexFormatTest, ChecksEmbeddedReverseEncoderRules) {
  auto check = [&](const char* yaml, bool valid) {
    SCOPED_TRACE(yaml);
    // 追加内嵌配置并重定向相对偏移，保留原反查库的两个有效字典树。
    const auto pos = offsetof(reverse::Metadata, dict_settings);
    const auto size = fs::file_size(reverse_);
    std::ofstream out(reverse_.c_str(), std::ios::binary | std::ios::app);
    out << yaml << '\0';
    out.close();
    ASSERT_TRUE(out.good());
    Overwrite(reverse_, pos, static_cast<uint32_t>(size - pos));
    ReverseDb db(reverse_);
    ASSERT_TRUE(db.Load());
    EXPECT_EQ(valid, db.Validate());
  };
  check("encoder: {rules: [{length_equal: 2, formula: AaBa}]}", true);
  check("encoder: {rules: [{length_equal: 2, formula: [AaBa]}]}", false);
  check("encoder: {rules: [{length_equal: 2, formula: {}}]}", false);
  check(
      "encoder: {rules: [{length_equal: 2, formula: AaBa}], "
      "exclude_patterns: ['[']}",
      false);
}

TEST_F(LiveIndexFormatTest, DoesNotReuseMappingsAcrossGenerations) {
  map<string, weak<Table>> pool;
  auto first = GetMappedFile(table_, pool);
  auto same = GetMappedFile(table_, pool);
  EXPECT_EQ(first, same);
  auto second = GetMappedFile(root_ / "g2" / "test.table.bin", pool);
  EXPECT_NE(first, second);
  first.reset();
  same.reset();
  auto third = GetMappedFile(root_ / "g3" / "test.table.bin", pool);
  EXPECT_NE(second, third);
  EXPECT_EQ(2u, pool.size());
}

TEST_F(LiveIndexFormatTest, IteratorKeepsTheReferencedTableAlive) {
  DictEntryIterator iter;
  weak<Table> owner;
  {
    auto table = New<Table>(table_);
    owner = table;
    Dictionary dict("test", {}, {table}, New<Prism>(prism_));
    ASSERT_TRUE(dict.Load());
    ASSERT_EQ(1u, dict.LookupWords(&iter, "a", false));
  }
  ASSERT_FALSE(owner.expired());
  ASSERT_TRUE(iter.Peek());
  EXPECT_EQ("甲", iter.Peek()->text);
  iter = DictEntryIterator();
  EXPECT_TRUE(owner.expired());
}

TEST_F(LiveIndexFormatTest, SupportsLongTipsWithoutInvalidatingPointers) {
  Script script;
  ASSERT_TRUE(script.AddSyllable("abc"));
  script["abc"].front().properties.tips.assign(32768, 'x');
  Prism prism(prism_);
  ASSERT_TRUE(prism.Build({"abc"}, &script, 42));
  ASSERT_TRUE(prism.Save());
  ASSERT_TRUE(prism.Load());
  ASSERT_TRUE(prism.Validate());
  EXPECT_EQ(1u, prism.num_syllables());
  EXPECT_TRUE(prism.HasKey("abc"));
}

TEST_F(LiveIndexFormatTest, ReportsUnwritableOutputWithoutOpeningMapping) {
  Prism prism(root_ / "absent" / "test.prism.bin");
  EXPECT_FALSE(prism.Build({"a"}));
  EXPECT_FALSE(prism.IsOpen());
  EXPECT_FALSE(prism.Save());
}

}  // namespace
