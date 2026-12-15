#include <gtest/gtest.h>
#include <rime/gear/contextual_translation.h>
#include <rime/gear/grammar.h>
#include <rime/gear/translator_commons.h>

#if !defined(_WIN32) || !defined(RIME_IMPORTS)
namespace rime {
namespace {

struct TestGrammar : Grammar {
  double Query(const string&, const string& word, bool) override {
    ++calls;
    return word == "庭" ? system_score : word == "听" ? user_score : -18;
  }
  int calls = 0;
  double system_score = 5;
  double user_score = -18;
};

class ContextualTranslationTest : public ::testing::Test {
 protected:
  an<DictEntry> Add(const string& type,
                    const string& word,
                    double weight = -6,
                    size_t start = 0,
                    size_t end = 4) {
    auto entry = New<DictEntry>();
    entry->text = word;
    entry->weight = weight;
    entry->code.push_back(1);
    entry->quality_len = end - start;
    source->Append(New<Phrase>(nullptr, type, start, end, entry));
    return entry;
  }

  string Rank(bool grouped = true) {
    ContextualTranslation translation(source, "ting", "家", &grammar, grouped);
    string result;
    while (!translation.exhausted()) {
      result += translation.Peek()->text();
      translation.Next();
    }
    return result;
  }

  an<FifoTranslation> source = New<FifoTranslation>();
  TestGrammar grammar;
};

TEST_F(ContextualTranslationTest, PromoteOnlyBestSystemMatch) {
  Add("user_phrase", "听", -6);
  Add("user_phrase", "挺", -7);
  Add("phrase", "停", -4);
  Add("phrase", "庭", -6.16);
  Add("phrase", "厅", -5);
  EXPECT_EQ("庭听挺停厅", Rank());
  EXPECT_EQ(5, grammar.calls);
}

TEST_F(ContextualTranslationTest, KeepUserWithContextMatch) {
  grammar.user_score = 1;
  Add("user_phrase", "听");
  Add("phrase", "庭");
  EXPECT_EQ("听庭", Rank());
}

TEST_F(ContextualTranslationTest, NoBonusDoesNotDefeatPersonalization) {
  grammar.system_score = 0;
  Add("user_phrase", "听");
  Add("phrase", "庭");
  EXPECT_EQ("听庭", Rank());
}

TEST_F(ContextualTranslationTest, TiePrefersUser) {
  Add("user_phrase", "听", -1);
  Add("phrase", "庭", -24);
  EXPECT_EQ("听庭", Rank());
}

TEST_F(ContextualTranslationTest, DifferentCode) {
  Add("user_phrase", "听");
  Add("phrase", "庭")->code.front() = 2;
  EXPECT_EQ("听庭", Rank());
}

TEST_F(ContextualTranslationTest, Abbreviation) {
  Add("user_phrase", "听")->quality_len = 0;
  Add("phrase", "庭")->quality_len = 0;
  EXPECT_EQ("听庭", Rank());
}

TEST_F(ContextualTranslationTest, MultipleSyllables) {
  Add("user_phrase", "听")->code.push_back(2);
  Add("phrase", "庭")->code.push_back(2);
  EXPECT_EQ("听庭", Rank());
}

TEST_F(ContextualTranslationTest, PartialInput) {
  Add("user_phrase", "听", -6, 0, 3);
  Add("phrase", "庭", -6, 0, 3);
  EXPECT_EQ("听庭", Rank());
}

TEST_F(ContextualTranslationTest, NoCrossingCompletion) {
  Add("user_phrase", "听");
  Add("completion", "听见");
  Add("phrase", "庭");
  EXPECT_EQ("听听见庭", Rank());
}

TEST_F(ContextualTranslationTest, TableUnchanged) {
  Add("user_table", "听");
  Add("table", "庭");
  EXPECT_EQ("听庭", Rank());
}

TEST_F(ContextualTranslationTest, UngroupedStillSortsByWeight) {
  grammar.system_score = 0;
  Add("user_phrase", "听");
  Add("phrase", "庭");
  EXPECT_EQ("庭听", Rank(false));
}

TEST_F(ContextualTranslationTest, LaterBatchIsNotTheFirstChoice) {
  for (int i = 0; i < 32; ++i)
    Add("phrase", "甲");
  Add("user_phrase", "听");
  Add("phrase", "庭");
  EXPECT_EQ("听庭", Rank().substr(32 * string("甲").size()));
}

}  // namespace
}  // namespace rime
#endif
