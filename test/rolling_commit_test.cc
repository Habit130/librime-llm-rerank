//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>

#include <gtest/gtest.h>
#include <rime/candidate.h>
#include <rime/composition.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/dict/dictionary.h>
#include <rime/engine.h>
#include <rime/gear/translator_commons.h>
#include <rime/key_event.h>
#include <rime/key_table.h>
#include <rime/menu.h>
#include <rime/registry.h>
#include <rime/schema.h>
#include <rime/ticket.h>
#include <rime/translation.h>

#include "conversion_margin.h"
#include "rolling_commit_processor.h"

using namespace rime;

namespace {

class TestEngine : public Engine {};

class EmptyConfigComponent : public Config::Component {
 public:
  Config* Create(const string&) override { return new Config; }
};

struct Piece {
  string entry;
  string code;
  bool full = true;
  int uses = 0;
};

class RollingCommitTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!Registry::instance().Find("config")) {
      Registry::instance().Register("config", new EmptyConfigComponent);
      registered_ = true;
    }
    engine_ = std::make_unique<TestEngine>();
    engine_->sink().connect(
        [this](const string& text) { committed_.push_back(text); });
    context()->commit_notifier().connect([this](Context*) { ++notified_; });
    context()->property_update_notifier().connect(
        [this](Context* c, const string& name) {
          if (name == "rolling_commit")
            announced_.push_back(c->get_property(name));
        });
    context()->set_option("zh_hans", true);
    uses_ = {{"我们", {9, 0}}, {"今天", {9, 0}}, {"晚上", {9, 0}}};
    // The original history-based policy remains available to tuned schemas.
    Make({{"rolling_commit/min_uses", "3"}});
  }

  void TearDown() override {
    processor_.reset();
    engine_.reset();
    if (registered_)
      Registry::instance().Unregister("config");
  }

  void Make(const std::map<string, string>& settings,
            const string& schema_id = "luna_pinyin") {
    processor_.reset();
    auto* config = new Config;
    config->SetBool("rolling_commit/enabled", true);
    for (const auto& setting : settings)
      config->SetString(setting.first, setting.second);
    schema_ = std::make_unique<Schema>(schema_id, config);
    Ticket ticket;
    ticket.engine = engine_.get();
    ticket.schema = schema_.get();
    ticket.name_space = "processor";
    processor_ = std::make_unique<RollingCommitProcessor>(ticket);
    processor_->set_lookup(
        [this](const string& code, const string& word, const string&) {
          codes_.push_back(code);
          return uses_[word];
        });
    processor_->set_margins(
        [this](const string& input, const vector<string>& words) {
          measured_.push_back(input);
          vector<double> margins = margins_;
          margins.resize(words.size(), margins.empty() ? 9 : margins.back());
          return margins;
        });
  }

  Context* context() { return engine_->context(); }

  // Puts a sentence on screen the way the engine would. `shown` replaces the
  // text when a filter converted it.
  void Show(const vector<Piece>& pieces,
            const string& shown = "",
            bool prepare = true) {
    string input;
    auto sentence = New<Sentence>(nullptr);
    for (const auto& piece : pieces) {
      input += piece.code;
      DictEntry entry;
      entry.text = piece.entry;
      entry.commit_count = piece.uses;
      entry.quality_len = piece.full ? piece.code.size() : 0;
      sentence->Extend(entry, input.size(), 0.0);
    }
    context()->set_input(input);
    context()->composition().clear();
    Segment segment(0, static_cast<int>(input.size()));
    an<Candidate> candidate = sentence;
    if (!shown.empty())
      candidate = New<ShadowCandidate>(sentence, "simplified", shown);
    auto translation = New<FifoTranslation>();
    translation->Append(candidate);
    translation->Append(New<SimpleCandidate>("phrase", 0, 2, "我"));
    segment.menu = New<Menu>();
    segment.menu->AddTranslation(translation);
    if (prepare)
      segment.menu->Prepare(2);
    context()->composition().push_back(segment);
  }

  ProcessResult Press(int keycode, int modifier = 0) {
    return processor_->ProcessKeyEvent(KeyEvent(keycode, modifier));
  }

  // Model the actual letter that the speller appends on the next Show.
  ProcessResult PressNext(const string& code, size_t length) {
    return Press(length < code.size() ? code[length] : 'q');
  }

  // Types "women jintian wan..." one letter at a time. Each key finds the
  // composition that the previous one left.
  void TypeOn(int keys, const string& head = "我们") {
    static const string kTail = "wanshang";
    for (int i = 1; i <= keys; ++i) {
      Show({{head, "women"}, {"今天", "jintian"}, {"晚", kTail.substr(0, i)}});
      EXPECT_EQ(kNoop, PressNext(kTail, i));
      if (!committed_.empty())
        return;
    }
  }

  bool registered_ = false;
  std::unique_ptr<TestEngine> engine_;
  std::unique_ptr<Schema> schema_;
  std::unique_ptr<RollingCommitProcessor> processor_;
  std::map<string, WordUse> uses_;
  vector<string> codes_;
  vector<double> margins_;  // By word. The last one repeats.
  vector<string> measured_;
  vector<string> committed_;
  vector<string> announced_;
  int notified_ = 0;
};

TEST_F(RollingCommitTest, OnePriorChoiceAndAClearMarginAreEnough) {
  Make({});
  uses_["我们"] = {1, 0};
  TypeOn(2);
  EXPECT_EQ((vector<string>{"我们"}), committed_);
  EXPECT_EQ("jintianwa", context()->input());
  EXPECT_EQ(0, notified_);
}

TEST_F(RollingCommitTest, AWordNeverChosenStays) {
  Make({});
  uses_.clear();
  TypeOn(8);
  EXPECT_TRUE(committed_.empty());
  // The record can't change during the composition.
  EXPECT_EQ((vector<string>{"women"}), codes_);
  EXPECT_TRUE(measured_.empty());
}

TEST_F(RollingCommitTest, CompetingChoicesHoldAWordBack) {
  Make({});
  uses_["我们"] = {3, 2};
  TypeOn(8);
  EXPECT_TRUE(committed_.empty());
  context()->Clear();
  uses_["我们"] = {4, 2};
  TypeOn(2);
  EXPECT_EQ((vector<string>{"我们"}), committed_);
}

TEST_F(RollingCommitTest, OtherReadingsHoldAWordBack) {
  Make({});
  margins_ = {3};
  TypeOn(4);
  EXPECT_TRUE(committed_.empty());
  // Every letter is new evidence about the words before it.
  EXPECT_LT(1u, measured_.size());
  margins_ = {3.5};
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wansh"}});
  Press('a');
  EXPECT_EQ((vector<string>{"我们"}), committed_);
}

TEST_F(RollingCommitTest, SendsOnlyUpToTheLastClearCut) {
  const vector<Piece> words = {
      {"我们", "women"}, {"今天", "jintian"}, {"晚上", "wanshang"}};
  for (const double second : {2., 9.}) {
    Make({});
    committed_.clear();
    margins_ = {9, second, 1};
    for (int i = 0; i < 2; ++i) {
      auto shown = words;
      shown.back().code = i ? "wanshang" : "wanshan";
      Show(shown);
      Press(i ? 'q' : 'g');
    }
    EXPECT_EQ((vector<string>{second < 3 ? "我们" : "我们今天"}), committed_);
  }
}

TEST_F(RollingCommitTest, ReadsTheMargin) {
  Make({{"rolling_commit/min_margin", "9.5"}});
  TypeOn(8);
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, WithoutEvidenceNothingGoes) {
  Make({});
  processor_->set_lookup({});
  TypeOn(8);
  EXPECT_TRUE(committed_.empty());
  Make({});
  processor_->set_margins({});
  TypeOn(8);
  EXPECT_TRUE(committed_.empty());
  Make({});
  processor_->set_margins(
      [](const string&, const vector<string>&) { return vector<double>{}; });
  TypeOn(8);
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, FirstCandidateRequiresFullSpellingAndALookahead) {
  Make({});
  for (int i = 1; i <= 5; ++i) {
    Show({{"我们", "wm", false}, {"今天", string("jintian").substr(0, i)}});
    PressNext("jintian", i);
  }
  EXPECT_TRUE(committed_.empty());
  uses_["我"] = {50, 0};
  uses_["想"] = {49, 0};
  const auto type = [&] {
    for (int i = 1; i <= 2; ++i) {
      Show({{"我", "wo"},
            {"想", "xiang"},
            {"今天", string("jintian").substr(0, i)}});
      PressNext("jintian", i);
    }
  };
  type();
  EXPECT_TRUE(committed_.empty()) << "one character needs a longer record";
  Press(XK_Escape);
  uses_["想"] = {50, 0};
  type();
  EXPECT_EQ((vector<string>{"我想"}), committed_);
  EXPECT_EQ("ji", context()->input());
}

TEST_F(RollingCommitTest, KeepsACompletePairOnBothSidesByDefault) {
  Make({});
  TypeOn(3);
  ASSERT_EQ((vector<string>{"我们"}), committed_);
  EXPECT_EQ("jintianwa", context()->input());
  committed_.clear();
  for (int i = 1; i <= 5; ++i) {
    Show({{"今天", "jintian"}, {"晚", string("wanshang").substr(0, i)}});
    PressNext("wanshang", i);
  }
  EXPECT_TRUE(committed_.empty());
  Make({{"rolling_commit/min_characters", "1"},
        {"rolling_commit/characters_ahead", "1"}});
  TypeOn(3);
  EXPECT_EQ((vector<string>{"我们今天"}), committed_);
}

TEST_F(RollingCommitTest, SendsASettledWordAndKeepsTheRest) {
  TypeOn(2);
  EXPECT_TRUE(committed_.empty()) << "two keys are not enough";
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wan"}});
  EXPECT_EQ(kNoop, Press('s'));
  EXPECT_EQ((vector<string>{"我们"}), committed_);
  EXPECT_EQ("jintianwan", context()->input());
  EXPECT_EQ("women", codes_.front());
}

TEST_F(RollingCommitTest, IsNotAChoiceByTheUser) {
  TypeOn(3);
  ASSERT_EQ(1u, committed_.size());
  EXPECT_EQ(0, notified_) << "learning and recording hang on this notification";
  EXPECT_EQ((vector<string>{"我们", ""}), announced_);
}

TEST_F(RollingCommitTest, SendsSeveralSettledWordsTogether) {
  for (int i = 1; i <= 3; ++i) {
    Show({{"我们", "women"}, {"今天", "jintian"},
          {"晚上", string("wanshang").substr(0, 5 + i)}});
    PressNext("wanshang", 5 + i);
  }
  EXPECT_EQ((vector<string>{"我们今天"}), committed_);
  EXPECT_EQ("wanshang", context()->input());
}

TEST_F(RollingCommitTest, SendsWhatWasDisplayed) {
  uses_["我們"] = {9, 0};
  for (int i = 1; i <= 3; ++i) {
    Show({{"我們", "women"}, {"今天", string("jintian").substr(0, 4 + i)}},
         "我们今天");
    PressNext("jintian", 4 + i);
  }
  EXPECT_EQ((vector<string>{"我们"}), committed_);
}

TEST_F(RollingCommitTest, AnUncertainWordStopsEverythingAfterIt) {
  for (WordUse use : {WordUse{2, 0}, WordUse{19, 1}, WordUse{0, 0}}) {
    uses_["我们"] = use;
    TypeOn(8);
    EXPECT_TRUE(committed_.empty()) << use.chosen << " " << use.others;
  }
  uses_["我们"] = {20, 1};
  TypeOn(8);
  EXPECT_EQ(1u, committed_.size());
}

TEST_F(RollingCommitTest, ASingleCharacterNeedsALongerRecordAndMoreText) {
  auto type_on = [this](int uses, const vector<Piece>& rest) {
    uses_["我"] = {uses, 0};
    for (int i = 0; i < 6; ++i) {
      vector<Piece> pieces{{"我", "wo"}};
      pieces.insert(pieces.end(), rest.begin(), rest.end());
      pieces.back().code = pieces.back().code.substr(0, 3 + i);
      Show(pieces);
      PressNext(rest.back().code, 3 + i);
      if (!committed_.empty())
        return;
    }
    Press(XK_Escape);
  };
  uses_["今天"] = uses_["晚上"] = {0, 0};
  type_on(49, {{"今天", "jintian"}, {"晚上", "wanshang"}});
  type_on(50, {{"今天", "jintian"}, {"晚", "wanshang"}});
  EXPECT_TRUE(committed_.empty());
  type_on(50, {{"今天", "jintian"}, {"晚上", "wanshang"}});
  EXPECT_EQ((vector<string>{"我"}), committed_);
}

TEST_F(RollingCommitTest, WaitsForTextAhead) {
  for (int i = 0; i < 6; ++i) {
    Show({{"我们", "women"}, {"今", string("jintian").substr(0, 1 + i)}});
    PressNext("jintian", 1 + i);
  }
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, AChangedWordStartsOver) {
  TypeOn(2, "窝们");
  uses_["窝们"] = {9, 0};
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wan"}});
  Press('s');
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wans"}});
  Press('h');
  EXPECT_TRUE(committed_.empty());
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wansh"}});
  Press('a');
  EXPECT_EQ(1u, committed_.size());
}

TEST_F(RollingCommitTest, AnyOtherKeyStartsOver) {
  const vector<std::pair<int, int>> keys{
      {XK_BackSpace, 0}, {XK_space, 0},        {'2', 0},
      {XK_Down, 0},      {'a', kControlMask}, {'A', kShiftMask}};
  for (const auto& key : keys) {
    TypeOn(2);
    EXPECT_EQ(kNoop, Press(key.first, key.second));
    Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wan"}});
    Press('s');
    EXPECT_TRUE(committed_.empty()) << key.first;
    Press(XK_Escape);
  }
}

TEST_F(RollingCommitTest, ReleasesChangeNothing) {
  TypeOn(2);
  Press('a', kReleaseMask);
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wan"}});
  Press('s');
  EXPECT_EQ(1u, committed_.size());
}

TEST_F(RollingCommitTest, LeavesATouchedCompositionAlone) {
  for (int i = 1; i <= 6; ++i) {
    Show({{"我们", "women"}, {"今天", "jintian"},
          {"晚", string("wanshang").substr(0, i)}});
    if (i % 2)
      context()->composition().back().selected_index = 1;
    else
      context()->set_caret_pos(5);
    PressNext("wanshang", i);
  }
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, NeverCutsAnAbbreviatedWord) {
  for (int i = 1; i <= 6; ++i) {
    Show({{"我们", "wm", false}, {"今天", "jintian"},
          {"晚", string("wanshang").substr(0, i)}});
    PressNext("wanshang", i);
  }
  EXPECT_TRUE(committed_.empty());
  EXPECT_TRUE(codes_.empty());
}

TEST_F(RollingCommitTest, ShortHistoryNeedsAnUnambiguousBoundary) {
  uses_["我们"] = {19, 0, true};
  TypeOn(6);
  EXPECT_TRUE(committed_.empty());
  Press(XK_Escape);
  uses_["我们"] = {20, 0, true};
  TypeOn(3);
  EXPECT_EQ((vector<string>{"我们"}), committed_);
}

TEST_F(RollingCommitTest, WaitsForAnUnfamiliarSuffixToFillIn) {
  for (int i = 2; i <= 7; ++i) {
    Show({{"我们", "women"}, {"今天", string("jintian").substr(0, i), i == 7}});
    EXPECT_TRUE(committed_.empty());
    EXPECT_EQ(kNoop, PressNext("jintian", i));
  }
  EXPECT_EQ((vector<string>{"我们"}), committed_);
  EXPECT_EQ("jintian", context()->input());
}

TEST_F(RollingCommitTest, FamiliarSuffixCanStayAbbreviatedButCannotGo) {
  for (int i = 1; i <= 3; ++i) {
    Show({{"我们", "women"}, {"今天", "jt", false, 3},
          {"晚上", string("wanshang").substr(0, i)}});
    PressNext("wanshang", i);
  }
  EXPECT_EQ((vector<string>{"我们"}), committed_);
  EXPECT_EQ("jtwan", context()->input());
}

TEST_F(RollingCommitTest, DoesNotSplitARepeatedWord) {
  for (int i = 1; i <= 6; ++i) {
    Show({{"我们", "women"}, {"我们", "women"},
          {"晚", string("wanshang").substr(0, i)}});
    PressNext("wanshang", i);
  }
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, LargeCompetingCountsCannotWrapIntoApproval) {
  uses_["我们"] = {100, 1 << 30};
  TypeOn(6);
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, DoesNotPullAnUnseenCandidate) {
  TypeOn(2);
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wan"}}, "", false);
  auto menu = context()->composition().back().menu;
  EXPECT_EQ(kNoop, Press('s'));
  EXPECT_EQ(0u, menu->candidate_count());
  EXPECT_TRUE(committed_.empty());
  EXPECT_TRUE(codes_.empty());
}

TEST_F(RollingCommitTest, PagingBackToTheFirstCandidateCancelsStability) {
  TypeOn(2);
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wan"}});
  context()->composition().back().tags.insert("paging");
  EXPECT_EQ(kNoop, Press('s'));
  EXPECT_EQ("womenjintianwan", context()->input());
  Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wans"}});
  Press('h');
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, ResetsAcrossChangesBetweenKeyEvents) {
  for (int change = 0; change < 4; ++change) {
    SCOPED_TRACE(change);
    TypeOn(2);
    switch (change) {
      case 0:
        context()->set_caret_pos(2);
        context()->set_caret_pos(context()->input().size());
        break;
      case 1:
        context()->set_property("client_app", "other");
        break;
      case 2:
        context()->set_option("rolling_commit_off", true);
        context()->set_option("rolling_commit_off", false);
        break;
      case 3:
        context()->Clear();
        break;
    }
    Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", "wan"}});
    Press('s');
    EXPECT_TRUE(committed_.empty());
  }
}

TEST_F(RollingCommitTest, UnscheduledEditsResetStabilityInBothModes) {
  for (bool history : {false, true}) {
    for (bool finish : {false, true}) {
      for (bool restore : {false, true}) {
        SCOPED_TRACE(testing::Message() << history << finish << restore);
        Make({{"rolling_commit/require_history", history ? "true" : "false"},
              {"rolling_commit/finish_word", finish ? "true" : "false"}});
        TypeOn(history ? 2 : 1);
        if (restore)
          context()->set_input("other");
        // An unexpected final letter must reset the count too.
        const string tail = history ? (restore ? "wan" : "wai")
                                    : (restore ? "wa" : "wo");
        Show({{"我们", "women"}, {"今天", "jintian"}, {"晚", tail}});
        Press('s');
        EXPECT_TRUE(committed_.empty());
      }
    }
  }
}

TEST_F(RollingCommitTest, KeepsSuffixStabilityAcrossItsOwnCut) {
  Make({});
  TypeOn(2);
  ASSERT_EQ((vector<string>{"我们"}), committed_);
  ASSERT_EQ("jintianwa", context()->input());
  Show({{"今天", "jintian"}, {"晚上", "wan"}});
  Press('s');
  EXPECT_EQ((vector<string>{"我们", "今天"}), committed_);
  EXPECT_EQ("wan", context()->input());
}

TEST_F(RollingCommitTest, HonorsUserDictionaryExclusions) {
  Make({{"translator/disable_user_dict_for_patterns/@0", "^women.*$"}});
  TypeOn(6);
  EXPECT_TRUE(committed_.empty());
  EXPECT_TRUE(codes_.empty());
}

TEST_F(RollingCommitTest, DoesNotRepeatARejectedLookupUntilAReset) {
  uses_["我们"] = {19, 1};
  TypeOn(8);
  EXPECT_TRUE(committed_.empty());
  EXPECT_EQ((vector<string>{"women"}), codes_);
  Press(XK_BackSpace);
  uses_["我们"] = {20, 1};
  TypeOn(3);
  EXPECT_EQ((vector<string>{"我们"}), committed_);
}

TEST_F(RollingCommitTest, AChangedDictionaryEntryNeedsFreshEvidence) {
  uses_["我們"] = {9, 0};
  TypeOn(2);
  Show({{"我們", "women"}, {"今天", "jintian"}, {"晚", "wan"}},
       "我们今天晚");
  Press('s');
  EXPECT_TRUE(committed_.empty());
  EXPECT_TRUE(codes_.empty());
}

TEST_F(RollingCommitTest, RejectsInvalidBoundariesAndUnsendableText) {
  for (int i = 1; i <= 5; ++i) {
    const auto tail = string("wanshang").substr(0, i);
    Show({{"我们", ""}, {"今天", "womenjintian"}, {"晚", tail}});
    PressNext("wanshang", i);
  }
  for (const auto& text : {string("我\0今天晚", sizeof("我\0今天晚") - 1),
                           string("我\xff今天晚")}) {
    for (int i = 1; i <= 5; ++i) {
      Show({{"我们", "women"}, {"今天", "jintian"},
            {"晚", string("wanshang").substr(0, i)}}, text);
      PressNext("wanshang", i);
    }
  }
  EXPECT_TRUE(codes_.empty());
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, ObeysTheOptions) {
  for (const char* option : {"rolling_commit_off", "ascii_mode", "dumb",
                             "_hide_candidate"}) {
    context()->set_option(option, true);
    TypeOn(6);
    EXPECT_TRUE(committed_.empty()) << option;
    context()->set_option(option, false);
  }
  context()->set_option("zh_hans", false);
  TypeOn(6);
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, IsOffUnlessEnabledForThisSchema) {
  EXPECT_TRUE(processor_->active());
  Make({{"rolling_commit/enabled", "false"}});
  EXPECT_FALSE(processor_->active());
  TypeOn(6);
  EXPECT_TRUE(committed_.empty());
  Make({}, "other_schema");
  EXPECT_FALSE(processor_->active());
}

TEST_F(RollingCommitTest, IsOffWhereverTheArchiveIsConfigured) {
  Make({{"llm_rerank/input_archive/socket", "/tmp/archive"}});
  EXPECT_FALSE(processor_->active()) << "the archive would miss these commits";
  Make({{"engine/filters/@0", "uniquifier"},
        {"engine/filters/@1", "llm_rerank@renamed"},
        {"renamed/input_archive/socket", "/tmp/archive"}});
  EXPECT_FALSE(processor_->active()) << "the filter can be renamed";
  Make({{"engine/filters/@0", "llm_rerank@renamed"}});
  EXPECT_TRUE(processor_->active()) << "no archive, no reason to stop";
}

TEST_F(RollingCommitTest, ReadsItsThresholds) {
  Make({{"rolling_commit/stable_keys", "5"}, {"rolling_commit/min_uses", "9"}});
  TypeOn(4);
  EXPECT_TRUE(committed_.empty());
  Press(XK_Escape);
  TypeOn(5);
  EXPECT_EQ(1u, committed_.size());
}

// Exercise the real script translator, user dictionary and key pipeline with
// only the words below. The fixture never opens a deployed user directory.
class RollingCommitEngineTest : public ::testing::Test {
 protected:
  virtual bool require_history() const { return true; }
  virtual string settings() const { return ""; }

  void SetUp() override {
    char path[] = "/tmp/rolling-commit-XXXXXX";
    ASSERT_NE(nullptr, mkdtemp(path));
    root_ = path;
    std::ofstream(root_ + "/default.yaml")
        << "schema_list:\n  - schema: luna_pinyin\n";
    std::ofstream(root_ + "/luna_pinyin.schema.yaml") << R"(
schema:
  schema_id: luna_pinyin
  name: Rolling commit test
  version: "1.0"
engine:
  processors: [rolling_commit, speller, selector, express_editor]
  segmentors: [abc_segmentor, fallback_segmentor]
  translators: [script_translator]
speller:
  alphabet: abcdefghijklmnopqrstuvwxyz
  algebra:
    - "abbrev/^([a-z]).+$/$1/"
translator:
  dictionary: rolling
  disable_user_dict_for_patterns: ["^anpai$"]
rolling_commit:
  enabled: true
)" << (require_history() ? "  min_uses: 3\n" : "") << settings();
    std::ofstream(root_ + "/rolling.dict.yaml")
        << "---\nname: rolling\nversion: '1.0'\nsort: original\n...\n"
        << "我们\two men\t100\n今天\tjin tian\t100\n晚上\twan shang\t100\n"
        << "开发\tkai fa\t100\n年轻\tnian qing\t100\n饭\tfan\t100\n"
        << "必须\tbi xu\t100\n安排\tan pai\t100\n选\txuan\t100\n"
        << "先\txian\t100\n香\txiang\t100\n"
        << "我\two\t100\n优先\tyou xian\t100\n邮箱\tyou xiang\t100\n"
        << "有限\tyou xian\t1\n"
        << "屈服\tqu fu\t300\n去\tqu\t300\n附近\tfu jin\t300\n"
        << "的\tde\t900\n书店\tshu dian\t100\n"
        << "春夏秋冬\tchun xia qiu dong\t500\n"
        << "晚\twan\t1\n瓦\twa\t1\n";
    api_ = rime_get_api();
    ASSERT_NE(nullptr, api_);
    const string build = root_ + "/build";
    RIME_STRUCT(RimeTraits, traits);
    traits.app_name = "rime.rolling_test";
    traits.user_data_dir = traits.shared_data_dir = root_.c_str();
    traits.staging_dir = traits.prebuilt_data_dir = build.c_str();
    api_->setup(&traits);
    api_->deployer_initialize(&traits);
    ASSERT_TRUE(api_->prebuild());
    ASSERT_TRUE(api_->deploy());
    api_->initialize(&traits);
    id_ = api_->create_session();
    ASSERT_NE(0u, id_);
    ASSERT_TRUE(api_->select_schema(id_, "luna_pinyin"));
    api_->set_option(id_, "ascii_mode", False);
    api_->set_option(id_, "zh_hans", True);
  }

  void TearDown() override {
    if (api_)
      api_->finalize();
    if (!root_.empty())
      std::filesystem::remove_all(root_);
  }

  string Type(const string& keys) {
    string sent;
    for (char key : keys) {
      EXPECT_TRUE(api_->process_key(id_, key, 0));
      RIME_STRUCT(RimeCommit, commit);
      if (api_->get_commit(id_, &commit)) {
        sent += commit.text;
        api_->free_commit(&commit);
      }
      RIME_STRUCT(RimeContext, context);
      if (api_->get_context(id_, &context))
        api_->free_context(&context);
    }
    return sent;
  }

  string root_;
  RimeApi* api_ = nullptr;
  RimeSessionId id_ = 0;
};

class RollingCommitFirstTest : public RollingCommitEngineTest {
 protected:
  bool require_history() const override { return false; }

  // Each code is a word that the user confirms once.
  void Choose(const vector<string>& codes, int times = 1) {
    for (const auto& code : codes) {
      for (int i = 0; i < times; ++i)
        EXPECT_NE("", Type(code + " "));
    }
  }

  bool Offers(const string& ticket) {
    api_->set_property(id_, "rolling_commit_request", ticket.c_str());
    return !ticket.empty() && (ticket == Ticket("rolling_commit_open") ||
                               ticket == Ticket("rolling_commit_check"));
  }

  string Ticket(const char* name = "rolling_commit_offer") {
    char ticket[64] = {};
    if (!api_->get_property(id_, name, ticket, sizeof(ticket)))
      return "";
    return ticket;
  }

  string Deliver(const string& ticket) {
    api_->set_property(id_, "rolling_commit_finish", ticket.c_str());
    RIME_STRUCT(RimeCommit, commit);
    if (!api_->get_commit(id_, &commit))
      return "";
    string sent = commit.text;
    api_->free_commit(&commit);
    return sent;
  }

  string Finish(const string& ticket) {
    api_->set_property(id_, "rolling_commit_request", ticket.c_str());
    EXPECT_EQ("", Deliver(ticket)) << "no commit before the reader finishes";
    api_->set_property(id_, "rolling_commit_project", ticket.c_str());
    api_->set_property(id_, "rolling_commit_result", ticket.c_str());
    return Deliver(ticket);
  }
};

TEST_F(RollingCommitFirstTest, TypesAWayThroughTheLastWordWithoutASpace) {
  Choose({"women", "jintian", "wanshang"});
  EXPECT_EQ("我们今天", Type("womenjintianwanshang"));
  ASSERT_STREQ("wanshang", api_->get_input(id_));
  const string ticket = Ticket();
  ASSERT_EQ(0u, ticket.find("1 "));
  EXPECT_EQ("晚上", Finish(ticket));
  EXPECT_STREQ("", api_->get_input(id_));
  EXPECT_EQ("", Finish(ticket));
}

TEST_F(RollingCommitFirstTest, KeepsTheMenuForExcludedSpellings) {
  EXPECT_EQ("", Type("anpa"));
  const string ticket = Ticket();
  ASSERT_FALSE(ticket.empty());
  EXPECT_EQ("", Type("i"));
  EXPECT_EQ("", Ticket());
  EXPECT_EQ("", Finish(ticket));
  EXPECT_STREQ("anpai", api_->get_input(id_));
  EXPECT_EQ("安排", Type(" "));
}

TEST_F(RollingCommitFirstTest, AnUnfamiliarWordWaitsForTheUser) {
  const string keys = "womenjintianwanshang";
  EXPECT_EQ("", Type(keys));
  const string ticket = Ticket();
  EXPECT_FALSE(Offers(ticket));
  EXPECT_EQ("", Finish(ticket));
  EXPECT_STREQ(keys.c_str(), api_->get_input(id_));
  EXPECT_EQ("我们今天晚上", Type(" "));
}

// Habit130/squirrel#234: 屈服 went out before 去附近 was fully typed.
TEST_F(RollingCommitFirstTest, AShorterWordCannotTakeTheStartOfAPhrase) {
  EXPECT_EQ("", Type("qufu"));
  EXPECT_FALSE(Offers(Ticket()));
  EXPECT_EQ("", Type("jindeshudian"));
  EXPECT_EQ("去附近的书店", Type(" "));
  // A real stop can finish 屈服 once it is the user's own word. Typing on
  // still takes it back.
  Choose({"qufu"});
  EXPECT_EQ("", Type("qufu"));
  const string ticket = Ticket();
  EXPECT_TRUE(Offers(ticket));
  EXPECT_EQ("", Type("j"));
  EXPECT_EQ("", Finish(ticket));
  EXPECT_EQ("", Type("indeshudian"));
  EXPECT_STREQ("qufujindeshudian", api_->get_input(id_));
}

TEST_F(RollingCommitFirstTest, ARivalWithTheSameSpellingHoldsTheLastWord) {
  Choose({"youxian"}, 2);
  EXPECT_EQ("", Type("youxian"));
  EXPECT_TRUE(Offers(Ticket()));
  api_->clear_composition(id_);
  for (int i = 0; i < 2; ++i)
    EXPECT_NE("", Type("youxian2"));
  EXPECT_EQ("", Type("youxian"));
  const string ticket = Ticket();
  EXPECT_FALSE(Offers(ticket));
  EXPECT_EQ("", Finish(ticket));
  EXPECT_STREQ("youxian", api_->get_input(id_));
}

// The record allows 优先, with twice as many uses as 有限. Only the margin
// between the two readings can hold it back.
TEST_F(RollingCommitFirstTest, AFamiliarWordStillNeedsTheMargin) {
  Choose({"jintian", "wanshang"});
  Choose({"youxian"}, 4);
  for (int i = 0; i < 2; ++i)
    EXPECT_EQ("有限", Type("youxian2"));
  EXPECT_EQ("", Type("youxian"));
  EXPECT_FALSE(Offers(Ticket()));
  EXPECT_EQ("", Type("jintianwanshang"));
  EXPECT_EQ("优先今天晚上", Type(" "));
}

TEST_F(RollingCommitFirstTest, MeasuresEveryOtherReading) {
  Schema schema("luna_pinyin");
  const rime::Ticket source(&schema, "translator");
  the<Dictionary> dictionary(
      Dictionary::Require("dictionary")->Create(source));
  ASSERT_TRUE(dictionary->Load());
  const ConversionMargin margin(dictionary.get(), nullptr, nullptr);
  const auto measure = [&](const string& input, const vector<string>& words) {
    return margin.Measure(input, words);
  };
  // 有限 is a hundred times rarer than 优先.
  const auto common = measure("youxian", {"优先"});
  const auto rare = measure("youxian", {"有限"});
  ASSERT_EQ(1u, common.size());
  ASSERT_EQ(1u, rare.size());
  EXPECT_GT(common[0], 0);
  EXPECT_LT(rare[0], 0);
  // The g settles the syllable, and nothing else is spelled like this.
  EXPECT_GT(measure("youxiang", {"邮箱"})[0], common[0]);
  // The last word is open to more readings than the first.
  const auto line = measure("womenyouxian", {"我们", "优先"});
  ASSERT_EQ(2u, line.size());
  EXPECT_GT(line[0], line[1]);
  // Text that the letters cannot spell has no chance.
  EXPECT_LT(measure("women", {"今天"})[0], -100);
  EXPECT_TRUE(measure("", {"我们"}).empty());
  EXPECT_TRUE(measure("women", {}).empty());
  EXPECT_TRUE(measure("women;", {"我们"}).empty());
}

TEST_F(RollingCommitFirstTest, FinishesOnlyAnExactCompletePhraseOrSentence) {
  Choose({"women", "jintian"});
  EXPECT_EQ("", Type("women"));
  EXPECT_EQ("我们", Finish(Ticket()));
  EXPECT_EQ("", Type("jin"));
  EXPECT_EQ("", Finish(Ticket()));
  EXPECT_STREQ("jin", api_->get_input(id_));
  api_->clear_composition(id_);
  EXPECT_EQ("", Type("wm"));
  EXPECT_EQ("", Finish(Ticket()));
  EXPECT_STREQ("wm", api_->get_input(id_));
  api_->clear_composition(id_);
  EXPECT_EQ("", Type("wmjintian"));
  EXPECT_EQ("", Finish(Ticket()));
  EXPECT_STREQ("wmjintian", api_->get_input(id_));
}

TEST_F(RollingCommitFirstTest, ChecksEverySyllableOfALongDictionaryPhrase) {
  Choose({"chunxiaqiudong", "wanshang"});
  EXPECT_EQ("", Type("chunxiaqiud"));
  EXPECT_EQ("", Finish(Ticket()));
  EXPECT_STREQ("chunxiaqiud", api_->get_input(id_));
  EXPECT_EQ("", Type("ong"));
  EXPECT_EQ("春夏秋冬", Finish(Ticket()));
  EXPECT_EQ("春夏秋冬", Type("chunxiaqiudongwanshang"));
  EXPECT_EQ("晚上", Finish(Ticket()));
}

TEST_F(RollingCommitFirstTest, AStandaloneCharacterStaysEditable) {
  EXPECT_EQ("", Type("xian"));
  EXPECT_EQ("", Finish(Ticket()));
  EXPECT_EQ("", Type("g"));
  EXPECT_EQ("", Finish(Ticket()));
  EXPECT_STREQ("xiang", api_->get_input(id_));
  EXPECT_EQ("香", Type(" "));
}

TEST_F(RollingCommitFirstTest, DistinguishesOpenSyllablesFromAClosedSpelling) {
  Choose({"youxian", "youxiang"});
  EXPECT_EQ("", Type("youxian"));
  const string first = Ticket();
  ASSERT_FALSE(first.empty());
  api_->set_property(id_, "rolling_commit_request", first.c_str());
  EXPECT_EQ(first, Ticket("rolling_commit_open"));
  EXPECT_NE(first, Ticket("rolling_commit_check"));
  api_->set_property(id_, "rolling_commit_result", first.c_str());
  EXPECT_EQ("", Deliver(first)) << "a result before capturing the mark";
  api_->set_property(id_, "rolling_commit_project", first.c_str());
  EXPECT_EQ("", Type("g"));
  api_->set_property(id_, "rolling_commit_result", first.c_str());
  EXPECT_EQ("", Deliver(first)) << "the g superseded xian";
  EXPECT_STREQ("youxiang", api_->get_input(id_));
  const string last = Ticket();
  api_->set_property(id_, "rolling_commit_request", last.c_str());
  EXPECT_EQ(last, Ticket("rolling_commit_check"));
  EXPECT_NE(last, Ticket("rolling_commit_open"));
  EXPECT_EQ("邮箱", Finish(last));
}

TEST_F(RollingCommitFirstTest, RefinementNeedsItsOwnMatchingResult) {
  Choose({"youxian", "youxiang"});
  EXPECT_EQ("", Type("youxian"));
  const string ticket = Ticket();
  api_->set_property(id_, "rolling_commit_request", ticket.c_str());
  ASSERT_EQ(ticket, Ticket("rolling_commit_open"));
  api_->set_property(id_, "rolling_commit_project", ticket.c_str());
  api_->set_property(id_, "rolling_commit_refined_result", ticket.c_str());
  EXPECT_EQ("", Deliver(ticket)) << "no primary result yet";
  api_->set_property(id_, "rolling_commit_result", ticket.c_str());
  api_->set_property(id_, "rolling_commit_refine", ticket.c_str());
  EXPECT_EQ("", Deliver(ticket)) << "the primary result was early";
  api_->set_property(id_, "rolling_commit_refined_result", "1 0");
  EXPECT_EQ("", Deliver(ticket));
  api_->set_property(id_, "rolling_commit_refined_result", ticket.c_str());
  EXPECT_EQ("优先", Deliver(ticket));
  api_->set_property(id_, "rolling_commit_refined_result", ticket.c_str());
  EXPECT_EQ("", Deliver(ticket));
  EXPECT_STREQ("", api_->get_input(id_));
}

TEST_F(RollingCommitFirstTest, TheNextLetterInvalidatesBothResults) {
  Choose({"youxian", "youxiang"});
  EXPECT_EQ("", Type("youxian"));
  const string ticket = Ticket();
  api_->set_property(id_, "rolling_commit_request", ticket.c_str());
  api_->set_property(id_, "rolling_commit_project", ticket.c_str());
  api_->set_property(id_, "rolling_commit_result", ticket.c_str());
  api_->set_property(id_, "rolling_commit_refine", ticket.c_str());
  EXPECT_EQ("", Type("g"));
  api_->set_property(id_, "rolling_commit_refined_result", ticket.c_str());
  EXPECT_EQ("", Deliver(ticket));
  EXPECT_STREQ("youxiang", api_->get_input(id_));
  EXPECT_EQ("邮箱", Finish(Ticket()));
}

TEST_F(RollingCommitFirstTest, APersonalWordCanStillGrowOneMoreLetter) {
  Choose({"youxian", "youxiang"});
  for (int i = 0; i < 3; ++i)
    EXPECT_EQ("优先", Type("youxian "));
  EXPECT_EQ("", Type("youxian"));
  const string ticket = Ticket();
  api_->set_property(id_, "rolling_commit_request", ticket.c_str());
  EXPECT_EQ(ticket, Ticket("rolling_commit_open"));
  EXPECT_EQ("", Type("g"));
  EXPECT_EQ("", Finish(ticket));
  EXPECT_EQ("邮箱", Finish(Ticket()));
}

// Look at the end of a spelling alone, whatever else the letters can mean.
class RollingCommitBoundaryTest : public RollingCommitFirstTest {
 protected:
  string settings() const override { return "  min_margin: -1000\n"; }
};

TEST_F(RollingCommitBoundaryTest, HomophonesShareOneSpellingBoundary) {
  Choose({"youxian"}, 4);
  for (int i = 0; i < 2; ++i)
    EXPECT_EQ("有限", Type("youxian2"));
  Choose({"youxiang"}, 5);
  // Neither word alone matches the five continuations. Together they do.
  EXPECT_EQ("", Type("youxian"));
  const string ticket = Ticket();
  ASSERT_TRUE(Offers(ticket));
  EXPECT_EQ(ticket, Ticket("rolling_commit_open"));
}

TEST_F(RollingCommitBoundaryTest, WithoutTheMarginTheRecordAloneLetsItGo) {
  Choose({"jintian", "wanshang"});
  Choose({"youxian"}, 4);
  for (int i = 0; i < 2; ++i)
    EXPECT_EQ("有限", Type("youxian2"));
  EXPECT_EQ("优先今天", Type("youxianjintianwanshang"));
}

TEST_F(RollingCommitBoundaryTest, CommonContinuationDoesNotVetoAWholeSentence) {
  Choose({"wo"}, 50);
  Choose({"youxian"});
  Choose({"youxiang"}, 3);
  EXPECT_EQ("", Type("woyouxian"));
  const string ticket = Ticket();
  ASSERT_TRUE(Offers(ticket));
  EXPECT_EQ(ticket, Ticket("rolling_commit_open"));
  EXPECT_EQ("我优先", Finish(ticket));
}

TEST_F(RollingCommitFirstTest, APersonalContinuationStaysEditable) {
  for (int i = 0; i < 3; ++i)
    EXPECT_EQ("邮箱", Type("youxiang "));
  EXPECT_EQ("", Type("youxian"));
  const string ticket = Ticket();
  EXPECT_EQ("", Finish(ticket));
  EXPECT_NE(ticket, Ticket("rolling_commit_open"));
  EXPECT_NE(ticket, Ticket("rolling_commit_check"));
  EXPECT_STREQ("youxian", api_->get_input(id_));
  EXPECT_EQ("邮箱", Type("g "));
}

TEST_F(RollingCommitFirstTest, SelectionAndCancellationRetireOutstandingReads) {
  Choose({"women"});
  for (const auto& action : {" ", ""}) {
    EXPECT_EQ("", Type("women"));
    const string ticket = Ticket();
    api_->set_property(id_, "rolling_commit_request", ticket.c_str());
    api_->set_property(id_, "rolling_commit_project", ticket.c_str());
    if (*action)
      EXPECT_EQ("我们", Type(action));
    else
      api_->clear_composition(id_);
    EXPECT_EQ("", Ticket());
    api_->set_property(id_, "rolling_commit_result", ticket.c_str());
    EXPECT_EQ("", Deliver(ticket));
    EXPECT_STREQ("", api_->get_input(id_));
  }
}

TEST_F(RollingCommitFirstTest, TicketsDoNotSurviveChangesOrEdits) {
  Choose({"women"});
  EXPECT_EQ("", Type("women"));
  const string first = Ticket();
  ASSERT_FALSE(first.empty());
  api_->clear_composition(id_);
  EXPECT_EQ("", Type("women"));
  const string second = Ticket();
  EXPECT_NE(first, second);
  EXPECT_EQ("", Finish(first));
  EXPECT_STREQ("women", api_->get_input(id_));
  api_->set_property(id_, "client_app", "another");
  EXPECT_EQ("", Ticket());
  EXPECT_EQ("", Finish(second));
  EXPECT_STREQ("women", api_->get_input(id_));
  api_->clear_composition(id_);
  EXPECT_EQ("", Type("women"));
  const string third = Ticket();
  api_->set_option(id_, "rolling_commit_off", True);
  api_->set_option(id_, "rolling_commit_off", False);
  EXPECT_EQ("", Ticket());
  EXPECT_EQ("", Finish(third));
  EXPECT_STREQ("women", api_->get_input(id_));
  EXPECT_EQ("我们", Type(" "));
  EXPECT_EQ("", Finish(third));
  EXPECT_EQ("", Type("women"));
  const string last = Ticket();
  api_->process_key(id_, XK_BackSpace, 0);
  EXPECT_EQ("", Ticket());
  EXPECT_EQ("", Finish(last));
  EXPECT_STREQ("wome", api_->get_input(id_));
}

TEST_F(RollingCommitFirstTest, OnlyTheCurrentTypingMenuCanBeCollapsed) {
  Choose({"women"});
  EXPECT_EQ("", Type("wo"));
  const auto first = Ticket();
  ASSERT_FALSE(first.empty());
  api_->process_key(id_, XK_Down, 0);
  EXPECT_EQ("", Ticket()) << "manual navigation needs the menu";
  api_->clear_composition(id_);
  EXPECT_EQ("", Type("women"));
  const auto second = Ticket();
  ASSERT_FALSE(second.empty());
  EXPECT_NE(first, second);
  EXPECT_EQ("我们", Finish(second));
  EXPECT_EQ("", Ticket()) << "no menu after automatic delivery";
  api_->set_option(id_, "rolling_commit_off", True);
  EXPECT_EQ("", Type("women"));
  EXPECT_EQ("", Ticket());
}

TEST_F(RollingCommitEngineTest, KeepsTheTriggerKeyAndCommitsTheSuffixOnce) {
  const string keys = "womenjintianwanshang";
  EXPECT_EQ("", Type(keys));
  api_->clear_composition(id_);
  for (int i = 0; i < 3; ++i)
    ASSERT_EQ("我们", Type("women "));
  EXPECT_EQ("我们", Type(keys));
  EXPECT_STREQ("jintianwanshang", api_->get_input(id_));
  EXPECT_EQ("今天晚上", Type(" "));
  EXPECT_STREQ("", api_->get_input(id_));
}

TEST_F(RollingCommitEngineTest, KeepsAPossibleLongerSpellingEditable) {
  for (int i = 0; i < 3; ++i)
    ASSERT_EQ("开发", Type("kaifa "));
  // Both fa and fan exist, so leave the n in place for the user to resolve.
  const string keys = "kaifanianqingwanshang";
  EXPECT_EQ("", Type(keys));
  EXPECT_STREQ(keys.c_str(), api_->get_input(id_));
  EXPECT_EQ("开发年轻晚上", Type(" "));
}

TEST_F(RollingCommitEngineTest, FullSpellingHistoryCannotSendAbbreviations) {
  for (int i = 0; i < 3; ++i)
    ASSERT_EQ("我们", Type("women "));
  const string keys = "wmjintianwanshang";
  EXPECT_EQ("", Type(keys));
  EXPECT_STREQ(keys.c_str(), api_->get_input(id_));
  EXPECT_EQ("我们今天晚上", Type(" "));
}

TEST_F(RollingCommitEngineTest, ChecksMoreThanOneLetterAcrossTheBoundary) {
  for (int i = 0; i < 3; ++i)
    ASSERT_EQ("必须", Type("bixu "));
  // xu + a is absent from this dictionary, but xu + an is a syllable.
  const string keys = "bixuanpaiwanshang";
  EXPECT_EQ("", Type(keys));
  EXPECT_STREQ(keys.c_str(), api_->get_input(id_));
  EXPECT_EQ("必须安排晚上", Type(" "));
}

}  // namespace
