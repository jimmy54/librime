//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <gtest/gtest.h>

#include <rime/config.h>
#include <rime/config/live_config_validation.h>
#include <rime_api.h>

namespace {
using namespace rime;

class LiveConfigValidationTest : public testing::Test {
 protected:
  void Load(Config& config, const char* yaml) {
    RimeConfig handle{&config};
    ASSERT_TRUE(rime_get_api()->config_load_string(&handle, yaml));
  }

  void Reject(const string& expected) {
    EXPECT_FALSE(ValidateLiveConfig("test.schema", base, candidate, &error));
    EXPECT_NE(string::npos, error.find("test.schema"));
    EXPECT_NE(string::npos, error.find(expected)) << error;
  }

  Config base;
  Config candidate;
  string error;
};

TEST_F(LiveConfigValidationTest, RequiresOnlyBoundPrimaryIndexes) {
  Load(candidate, R"(
engine:
  translators:
    - script_translator
    - {name: table_translator@extra/nested, when: override}
    - r10n_translator@alias
    - table_translator@user_only
  filters: [simplifier]
translator: {dictionary: main, prism: spelling, packs: [optional], enable_correction: true}
extra: {nested: {dictionary: table}}
alias: {dictionary: phonetic}
user_only: {dictionary: '', user_dict: phrases}
unused: {dictionary: unused}
reverse_lookup: {dictionary: unused_reverse}
simplifier: {opencc_config: t2s.json}
)");
  const set<string> expected = {"main.table.bin",     "spelling.prism.bin",
                                "table.table.bin",    "table.prism.bin",
                                "phonetic.table.bin", "phonetic.prism.bin"};
  EXPECT_EQ(expected, RequiredLiveIndexes(candidate));
}

TEST_F(LiveConfigValidationTest, ResolvesReverseLookupSourceAndTarget) {
  Load(candidate, R"(
engine:
  translators: [reverse_lookup_translator, reverse_lookup_translator@aux]
  filters: [reverse_lookup_filter@notes]
translator: {dictionary: default_target}
reverse_lookup: {dictionary: code, prism: code_variant}
aux: {dictionary: alt_code, target: extra/nested}
extra: {nested: {dictionary: alt_target}}
notes: {dictionary: annotation, prism: unused}
)");
  const set<string> expected = {"code.table.bin",
                                "code_variant.prism.bin",
                                "default_target.reverse.bin",
                                "alt_code.table.bin",
                                "alt_code.prism.bin",
                                "alt_target.reverse.bin",
                                "annotation.reverse.bin"};
  EXPECT_EQ(expected, RequiredLiveIndexes(candidate));
  Load(candidate, R"(
engine: {filters: [reverse_lookup_filter]}
reverse_lookup: {dictionary: code}
)");
  EXPECT_EQ(set<string>{"code.reverse.bin"}, RequiredLiveIndexes(candidate));
}

TEST_F(LiveConfigValidationTest, RequiresReverseIndexForActiveTableEncoder) {
  Load(candidate, R"(
engine:
  translators: [table_translator, table_translator@no_user, script_translator@script]
translator: {dictionary: main, enable_encoder: true}
no_user: {dictionary: secondary, enable_encoder: true, enable_user_dict: false}
script: {dictionary: script, enable_encoder: true}
)");
  const set<string> expected = {"main.table.bin",      "main.prism.bin",
                                "main.reverse.bin",    "secondary.table.bin",
                                "secondary.prism.bin", "script.table.bin",
                                "script.prism.bin"};
  EXPECT_EQ(expected, RequiredLiveIndexes(candidate));
}

TEST_F(LiveConfigValidationTest, AllowsRuntimeSettingsAndComponentConditions) {
  Load(base, R"(
engine:
  translators: [script_translator, table_translator@extra]
  filters: [simplifier]
translator: {dictionary: pinyin, packs: [a, b]}
extra: {dictionary: alt}
)");
  Load(candidate, R"(
engine:
  translators:
    - table_translator@extra
    - name: script_translator
      when: {all_of: ['!ascii_mode', {option: enabled, value: true}]}
    - echo_translator
  filters: [uniquifier]
translator: {dictionary: pinyin, packs: [a, b], enable_completion: false}
extra: {dictionary: alt, initial_quality: 0.4}
speller: {max_code_length: 5}
ascii_composer: {switch_key: {Shift_L: inline_ascii, Control_L: noop}}
switches:
  - {name: ascii_mode}
  - {options: [one, two], states: [一, 二], abbrev: [壹, 贰]}
key_binder:
  bindings:
    - {when: composing, accept: Control+x, send_sequence: '{End}{BackSpace}'}
    - {when: always, accept: F3, toggle: ascii_mode}
punctuator:
  half_shape:
    ',': {commit: ，}
    '.': [。, ．]
    '"': {pair: [“,”]}
    '?': ？
)");
  EXPECT_TRUE(ValidateLiveConfig("test.schema", base, candidate, &error))
      << error;
}

TEST_F(LiveConfigValidationTest,
       RejectsIndexAndResourceChangesIncludingDeletion) {
  for (const string key :
       {"schema/schema_id", "speller/alphabet", "translator/dictionary",
        "extra/prism", "reverse_lookup/target", "aux/user_dict", "aux/db_class",
        "zh_tw/opencc_config"}) {
    SCOPED_TRACE(key);
    Load(base, "{}");
    Load(candidate, "{}");
    ASSERT_TRUE(candidate.SetString(key, "new"));
    Reject(key);
    ASSERT_TRUE(base.SetString(key, "old"));
    Reject(key);
    Load(candidate, "{}");
    Reject(key);
  }
  for (const string key :
       {"speller/algebra", "translator/packs", "schema/dependencies"}) {
    SCOPED_TRACE(key);
    Load(base, "{}");
    Load(candidate, "{}");
    auto old_list = New<ConfigList>();
    auto new_list = New<ConfigList>();
    for (auto value : {"a", "b"})
      old_list->Append(New<ConfigValue>(value));
    for (auto value : {"b", "a"})
      new_list->Append(New<ConfigValue>(value));
    ASSERT_TRUE(base.SetItem(key, old_list));
    ASSERT_TRUE(candidate.SetItem(key, new_list));
    Reject(key);
  }
}

TEST_F(LiveConfigValidationTest, AllowsResourceBindingsWithSnapshotSupport) {
  Load(base, R"(
engine: {translators: [table_translator], filters: [simplifier]}
translator: {dictionary: base, user_dict: old}
simplifier: {opencc_config: t2s.json}
grammar: {language: old}
)");
  Load(candidate, R"(
schema: {dependencies: [other]}
engine: {translators: [table_translator, table_translator@aux/nested], filters: [simplifier@tw]}
translator: {dictionary: base, user_dict: new, db_class: plain_userdb}
aux: {nested: {dictionary: '', user_dict: phrases, db_class: stabledb}}
tw: {opencc_config: extra/tw.json}
grammar: {language: other}
)");
  EXPECT_TRUE(ValidateLiveConfig("test.schema", base, candidate, &error, true))
      << error;
  EXPECT_TRUE(ValidateLiveConfig("test.schema", candidate, base, &error, true))
      << error;
}

TEST_F(LiveConfigValidationTest, RejectsMalformedResourceBindings) {
  const char* settings =
      "engine: {translators: [script_translator], filters: [simplifier@tw]}\n"
      "translator: {dictionary: base}\n";
  Load(base, settings);
  for (const string key : {"translator/user_dict", "translator/db_class",
                           "tw/opencc_config", "grammar/language"}) {
    SCOPED_TRACE(key);
    Load(candidate, settings);
    ASSERT_TRUE(candidate.SetItem(key, New<ConfigList>()));
    EXPECT_FALSE(
        ValidateLiveConfig("test.schema", base, candidate, &error, true));
    EXPECT_NE(string::npos, error.find(key)) << error;
  }
}

TEST_F(LiveConfigValidationTest, RejectsReboundAndNestedDictionaries) {
  const char* config = R"(
engine: {translators: [table_translator@extra/nested]}
extra: {nested: {dictionary: old}, another: {dictionary: other}}
)";
  Load(base, config);
  Load(candidate, config);
  ASSERT_TRUE(candidate.SetString("extra/nested/dictionary", "other"));
  Reject("extra/nested/dictionary");
  Load(candidate, config);
  ASSERT_TRUE(candidate.SetString("engine/translators/@0",
                                  "table_translator@extra/another"));
  Reject("extra/another");

  const char* reverse_lookup = R"(
engine: {translators: [reverse_lookup_translator@reverse]}
reverse: {dictionary: reverse, target: extra/nested}
extra: {nested: {dictionary: old}}
)";
  Load(base, reverse_lookup);
  Load(candidate, reverse_lookup);
  ASSERT_TRUE(candidate.SetString("reverse/target", "translator"));
  Reject("reverse/target");
  Load(candidate, reverse_lookup);
  ASSERT_TRUE(candidate.SetString("extra/nested/dictionary", "new"));
  Reject("extra/nested/dictionary");
}

TEST_F(LiveConfigValidationTest, RejectsMalformedKeysAndComponents) {
  Load(base, "engine: {processors: [key_binder]}");
  for (auto processors : {"[]", "speller", "[{name: speller, when: {}}]",
                          "[{name: speller, when: {any_of: []}}]",
                          "[{name: speller, unless: foo}]", "['']"}) {
    SCOPED_TRACE(processors);
    Load(candidate,
         (string("engine: {processors: ") + processors + "}").c_str());
    Reject("engine/processors");
  }
  Load(base, "{}");
  for (auto binding : {"{accept: F4, when: always}",
                       "{accept: broken_key, when: always, toggle: test}",
                       "{accept: F4, when: sometimes, send: Escape}",
                       "{accept: F4, when: composing, send: bad_key}",
                       "{accept: F4, when: always, send_sequence: '{bad'}"}) {
    SCOPED_TRACE(binding);
    Load(candidate,
         (string("key_binder: {bindings: [") + binding + "]}").c_str());
    Reject("key_binder/bindings/@0");
  }
  Load(candidate, "switcher: {hotkeys: [InvalidKey]}");
  Reject("switcher/hotkeys/@0");
  Load(candidate, "ascii_composer: {switch_key: {Shift_L: invalid}}");
  Reject("ascii_composer/switch_key/Shift_L");
  Load(candidate, "ascii_composer: {switch_key: {Control+x: commit_text}}");
  Reject("ascii_composer/switch_key/Control+x");
}

TEST_F(LiveConfigValidationTest, RejectsUnsafeSwitchesAndPunctuation) {
  Load(base, "{}");
  for (auto entry :
       {"{name: a, states: [one, {}]}", "{name: a, abbrev: [[invalid]]}",
        "{options: [a, {}], states: [one, two]}"}) {
    SCOPED_TRACE(entry);
    Load(candidate, (string("switches: [") + entry + "]").c_str());
    Reject("switches/@0");
  }
  Load(candidate, "punctuator: {half_shape: {'!': {pair: [one]}}}");
  Reject("punctuator/half_shape/!");
}

TEST_F(LiveConfigValidationTest, RejectsInvalidRegexBeforeEngineConstruction) {
  Load(base, "{}");
  Load(candidate, "speller: {auto_select_pattern: '['}");
  Reject("speller/auto_select_pattern");
  Load(candidate, "extra: {disable_user_dict_for_patterns: ['(']}");
  Reject("extra/disable_user_dict_for_patterns");
  Load(candidate, "recognizer: {patterns: {url: '('}}");
  Reject("recognizer/patterns/url");
  Load(candidate,
       "engine: {segmentors: [matcher@custom]}\n"
       "custom: {patterns: {email: '('}}");
  Reject("custom/patterns/email");
  Load(base, "custom: {patterns: {email: '('}}");
  Reject("custom/patterns/email");
}

}  // namespace
