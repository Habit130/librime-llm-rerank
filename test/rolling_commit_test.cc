//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <map>
#include <memory>

#include <gtest/gtest.h>
#include <rime/candidate.h>
#include <rime/composition.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/gear/translator_commons.h>
#include <rime/key_event.h>
#include <rime/key_table.h>
#include <rime/menu.h>
#include <rime/registry.h>
#include <rime/schema.h>
#include <rime/ticket.h>
#include <rime/translation.h>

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
    Make({});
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
    processor_->set_lookup([this](const string& code, const string& word) {
      codes_.push_back(code);
      return uses_[word];
    });
  }

  Context* context() { return engine_->context(); }

  // Puts a sentence on screen the way the engine would. `shown` replaces the
  // text when a filter converted it.
  void Show(const vector<Piece>& pieces, const string& shown = "") {
    string input;
    auto sentence = New<Sentence>(nullptr);
    for (const auto& piece : pieces) {
      input += piece.code;
      DictEntry entry;
      entry.text = piece.entry;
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
    segment.menu->Prepare(2);
    context()->composition().push_back(segment);
  }

  ProcessResult Press(int keycode, int modifier = 0) {
    return processor_->ProcessKeyEvent(KeyEvent(keycode, modifier));
  }

  // Types "women jintian wan..." one letter at a time. Each key finds the
  // composition that the previous one left.
  void TypeOn(int keys, const string& head = "我们") {
    static const string kTail = "wanshang";
    for (int i = 1; i <= keys; ++i) {
      Show({{head, "women"}, {"今天", "jintian"}, {"晚", kTail.substr(0, i)}});
      EXPECT_EQ(kNoop, Press('a'));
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
  vector<string> committed_;
  vector<string> announced_;
  int notified_ = 0;
};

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
    Press('q');
  }
  EXPECT_EQ((vector<string>{"我们今天"}), committed_);
  EXPECT_EQ("wanshang", context()->input());
}

TEST_F(RollingCommitTest, SendsWhatWasDisplayed) {
  uses_["我們"] = {9, 0};
  for (int i = 1; i <= 3; ++i) {
    Show({{"我們", "women"}, {"今天", string("jintian").substr(0, 4 + i)}},
         "我们今天");
    Press('q');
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
      Press('q');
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
    Press('q');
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
    Press('q');
  }
  EXPECT_TRUE(committed_.empty());
}

TEST_F(RollingCommitTest, ObeysTheOptions) {
  for (const char* option : {"rolling_commit_off", "ascii_mode"}) {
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

}  // namespace
