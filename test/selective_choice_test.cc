//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <thread>

#include <gtest/gtest.h>
#include <rime/candidate.h>
#include <rime/commit_history.h>
#include <rime/composition.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/deployer.h>
#include <rime/engine.h>
#include <rime/gear/translator_commons.h>
#include <rime/gear/uniquifier.h>
#include <rime/key_event.h>
#include <rime/key_table.h>
#include <rime/menu.h>
#include <rime/registry.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime/ticket.h>
#include <rime/translation.h>

#include "selective_choice_filter.h"
#include "selective_choice_scorer.h"

namespace fs = std::filesystem;
using namespace rime;
using namespace std::chrono_literals;
using Clock = SelectiveChoiceScorer::Clock;

namespace {

class FakeScorer : public SelectiveChoiceScorer {
 public:
  int Query(const string& frame,
            int words,
            Clock::time_point deadline,
            uint64_t* serial) override {
    frames.push_back(frame);
    word_count = words;
    if (late)
      std::this_thread::sleep_until(deadline + 1ms);
    if (choice >= 0)
      *serial = ++last;
    return std::max(choice, 0);
  }

  // The space-separated fields of the last frame.
  vector<string> Fields() const {
    std::istringstream in(frames.back());
    vector<string> fields;
    for (string field; in >> field;)
      fields.push_back(field);
    return fields;
  }

  int choice = 0;
  bool late = false;
  int word_count = 0;
  uint64_t last = 0;
  vector<string> frames;
};

class TestEngine : public Engine {};

// An engine loads the default schema, which needs a config component.
class EmptyConfigComponent : public Config::Component {
 public:
  Config* Create(const string&) override { return new Config; }
};

class ListTranslation : public Translation {
 public:
  explicit ListTranslation(vector<an<Candidate>> items)
      : items_(std::move(items)) {
    set_exhausted(items_.empty());
  }
  bool Next() override {
    if (exhausted())
      return false;
    set_exhausted(++index_ >= items_.size());
    return true;
  }
  an<Candidate> Peek() override {
    return exhausted() ? nullptr : items_[index_];
  }
  size_t index() const { return index_; }

 private:
  vector<an<Candidate>> items_;
  size_t index_ = 0;
};

an<Candidate> Word(const string& text,
                   size_t end,
                   const string& type = "phrase") {
  auto entry = New<DictEntry>();
  entry->text = text;
  return New<Phrase>(nullptr, type, 0, end, entry);
}

vector<an<Candidate>> Words(const vector<string>& texts, size_t end) {
  vector<an<Candidate>> items;
  for (const auto& text : texts)
    items.push_back(Word(text, end));
  return items;
}

// Different single characters, from U+4E00 on.
vector<string> HanWords(int count) {
  vector<string> texts;
  for (int i = 0; i < count; ++i) {
    const int code = 0x4e00 + i;
    texts.push_back({char(0xe0 | code >> 12), char(0x80 | (code >> 6 & 63)),
                     char(0x80 | (code & 63))});
  }
  return texts;
}

vector<string> Texts(const an<Translation>& translation) {
  vector<string> texts;
  while (!translation->exhausted()) {
    auto candidate = translation->Peek();
    if (!candidate)
      break;
    texts.push_back(candidate->text());
    translation->Next();
  }
  return texts;
}

class SelectiveChoiceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    app_name_ = Service::instance().deployer().app_name;
    Service::instance().deployer().app_name = "rime.squirrel";
    if (!Registry::instance().Find("config")) {
      Registry::instance().Register("config", new EmptyConfigComponent);
      registered_ = true;
    }
    engine_ = std::make_unique<TestEngine>();
    config_ = std::make_unique<Config>();
    config_->SetBool("selective_choice/enabled", true);
    config_->SetBool("llm_rerank/reranking_enabled", false);
    MakeFilter();
    context()->set_option("zh_hans", true);
    context()->set_property("client_app", "editor");
  }

  void TearDown() override {
    filter_.reset();
    engine_.reset();
    if (registered_)
      Registry::instance().Unregister("config");
    Service::instance().deployer().app_name = app_name_;
  }

  void MakeFilter(const string& schema_id = "luna_pinyin") {
    filter_.reset();
    auto* copy = new Config;
    bool value = false;
    for (const char* key :
         {"selective_choice/enabled", "llm_rerank/reranking_enabled"}) {
      if (config_->GetBool(key, &value))
        copy->SetBool(key, value);
    }
    schema_ = std::make_unique<Schema>(schema_id, copy);
    Ticket ticket;
    ticket.engine = engine_.get();
    ticket.schema = schema_.get();
    ticket.name_space = "filter";
    filter_ = std::make_unique<SelectiveChoiceFilter>(ticket);
    filter_->set_scorer(scorer_);
  }

  Context* context() { return engine_->context(); }

  void Press(int keycode, int modifier = 0) {
    context()->unhandled_key_notifier()(context(),
                                        KeyEvent(keycode, modifier));
  }

  // Types and commits one of 里 and 力.
  void Type(const string& input, size_t index) {
    Show(input, Words({"里", "力"}, input.size()));
    Select(index);
  }

  // Commits something that is no choice among words, as punctuation is.
  void CommitOther(const string& input, const string& text) {
    context()->set_input(input);
    context()->composition().clear();
    Segment segment(0, static_cast<int>(input.size()));
    segment.tags.insert("punct");
    segment.status = Segment::kSelected;
    segment.menu = New<Menu>();
    segment.menu->AddTranslation(New<ListTranslation>(
        vector<an<Candidate>>{New<SimpleCandidate>("punct", 0, input.size(), text)}));
    segment.menu->Prepare(1);
    context()->composition().push_back(segment);
    context()->Commit();
  }

  // What the user sees for this input, with the menu left open for a commit.
  vector<string> Show(const string& input, vector<an<Candidate>> items) {
    context()->set_input(input);
    context()->composition().clear();
    Segment segment(0, static_cast<int>(input.size()));
    segment.tags.insert("abc");
    context()->composition().push_back(segment);
    auto shown = Texts(
        filter_->Apply(New<ListTranslation>(std::move(items)), nullptr));
    vector<an<Candidate>> menu_items;
    for (const auto& text : shown)
      menu_items.push_back(Word(text, input.size()));
    auto menu = New<Menu>();
    menu->AddTranslation(New<ListTranslation>(menu_items));
    menu->Prepare(menu_items.size());
    context()->composition().back().menu = menu;
    return shown;
  }

  void Select(size_t index) {
    auto& segment = context()->composition().back();
    segment.selected_index = index;
    segment.status = Segment::kSelected;
    context()->commit_history().Push(CommitRecord(
        "phrase", segment.GetSelectedCandidate()->text()));
    context()->commit_notifier()(context());
    context()->Clear();
  }

  string app_name_;
  bool registered_ = false;
  std::unique_ptr<Config> config_;
  std::unique_ptr<TestEngine> engine_;
  std::unique_ptr<Schema> schema_;
  std::shared_ptr<FakeScorer> scorer_ = std::make_shared<FakeScorer>();
  std::unique_ptr<SelectiveChoiceFilter> filter_;
};

const vector<string> kWords{"公元", "公园", "宫苑", "功元"};

TEST_F(SelectiveChoiceTest, MovesOneWordAndKeepsTheRestInOrder) {
  scorer_->choice = 2;
  EXPECT_EQ((vector<string>{"宫苑", "公元", "公园", "功元"}),
            Show("gongyuan", Words(kWords, 8)));
  EXPECT_EQ(4, scorer_->word_count);
}

TEST_F(SelectiveChoiceTest, KeepsTheOrderWithoutAnAnswer) {
  for (int choice : {-1, 0, 4, 9}) {
    scorer_->choice = choice;
    EXPECT_EQ(kWords, Show("gongyuan", Words(kWords, 8))) << choice;
    context()->Clear();
  }
  scorer_->choice = 1;
  scorer_->late = true;
  EXPECT_EQ(kWords, Show("gongyuan", Words(kWords, 8)));
}

TEST_F(SelectiveChoiceTest, IsOffUnlessExplicitlyEnabled) {
  EXPECT_TRUE(filter_->active());
  MakeFilter("other_schema");
  EXPECT_FALSE(filter_->active());
  config_->SetBool("llm_rerank/reranking_enabled", true);
  MakeFilter();
  EXPECT_FALSE(filter_->active());
  config_ = std::make_unique<Config>();
  config_->SetBool("selective_choice/enabled", true);
  MakeFilter();
  EXPECT_FALSE(filter_->active()) << "reranking must be turned off explicitly";
  config_->SetBool("selective_choice/enabled", false);
  config_->SetBool("llm_rerank/reranking_enabled", false);
  MakeFilter();
  EXPECT_FALSE(filter_->active());
  config_->SetBool("selective_choice/enabled", true);
  Service::instance().deployer().app_name = "rime.console";
  MakeFilter();
  EXPECT_FALSE(filter_->active());
  auto source = New<ListTranslation>(Words(kWords, 8));
  EXPECT_EQ(source, filter_->Apply(source, nullptr));
}

TEST_F(SelectiveChoiceTest, PassesThroughWithoutAnInstalledRuntime) {
  const char* home = getenv("HOME");
  const string saved = home ? home : "";
  setenv("HOME", "/nonexistent", 1);
  scorer_ = nullptr;
  MakeFilter();
  EXPECT_TRUE(filter_->active());
  EXPECT_EQ(kWords, Show("gongyuan", Words(kWords, 8)));
  if (home)
    setenv("HOME", saved.c_str(), 1);
  else
    unsetenv("HOME");
}

TEST_F(SelectiveChoiceTest, AsksOnlyAboutPlainSimplifiedPinyin) {
  scorer_->choice = 1;
  Show("gong'yuan", Words(kWords, 9));
  Show(string(33, 'a'), Words(kWords, 33));
  for (const char* option : {"ascii_mode", "dumb", "selective_choice_off"}) {
    context()->set_option(option, true);
    EXPECT_EQ(kWords, Show("gongyuan", Words(kWords, 8))) << option;
    context()->set_option(option, false);
  }
  context()->set_option("zh_hans", false);
  EXPECT_EQ(kWords, Show("gongyuan", Words(kWords, 8)));
  EXPECT_TRUE(scorer_->frames.empty());
}

TEST_F(SelectiveChoiceTest, OffersOnlyLeadingWordsForTheWholeInput) {
  scorer_->choice = 1;
  auto items = Words({"公元", "公园"}, 8);
  items.insert(items.begin() + 1, New<SimpleCandidate>("punct", 0, 8, "，"));
  EXPECT_EQ((vector<string>{"公元", "，", "公园"}), Show("gongyuan", items));
  EXPECT_EQ(1, scorer_->word_count);
  context()->Clear();
  items = {Word("公元", 8), Word("公", 4), Word("公园", 8)};
  Show("gongyuan", items);
  EXPECT_EQ(1, scorer_->word_count);
  context()->Clear();
  items = {Word("公元", 8), Word("gong", 8), Word("公园", 8)};
  Show("gongyuan", items);
  EXPECT_EQ(1, scorer_->word_count);
}

TEST_F(SelectiveChoiceTest, KeepsTheOrderWhenTheGroupHasNoVisibleEnd) {
  scorer_->choice = 1;
  auto texts = HanWords(100);
  auto expected = texts;
  std::swap(expected[0], expected[1]);
  EXPECT_EQ(expected, Show("yi", Words(texts, 2)));
  context()->Clear();
  texts = HanWords(300);
  EXPECT_EQ(texts, Show("yi", Words(texts, 2)));
}

TEST_F(SelectiveChoiceTest, RepeatsNoWordPastItsBuffer) {
  // The uniquifier compares only with what the menu already shows, so a repeat
  // of a word that is still buffered here passes it.
  auto shown = [this](const vector<string>& texts, bool filtered) {
    context()->Clear();
    context()->set_input("li");
    Segment segment(0, 2);
    context()->composition().push_back(segment);
    Uniquifier uniquifier{Ticket()};
    Menu menu;
    menu.AddTranslation(New<ListTranslation>(Words(texts, 2)));
    menu.AddFilter(&uniquifier);
    if (filtered)
      menu.AddFilter(filter_.get());
    vector<string> result;
    for (size_t i = 0; auto candidate = menu.GetCandidateAt(i); ++i)
      result.push_back(candidate->text());
    return result;
  };
  for (int choice : {0, 1}) {
    scorer_->choice = choice;
    // Repeats right after the page, after each larger window, and at the end.
    for (size_t position : {5, 32, 64, 128, 200}) {
      auto texts = HanWords(200);
      for (const auto& repeat : {texts[4], texts[0], texts[4]})
        texts.insert(texts.begin() + position, repeat);
      auto expected = shown(texts, false);
      ASSERT_EQ(200, expected.size());
      if (choice)
        std::swap(expected[0], expected[1]);
      EXPECT_EQ(expected, shown(texts, true)) << choice << " " << position;
    }
  }
}

TEST_F(SelectiveChoiceTest, ReadsNothingBeforeTheMenuAsks) {
  context()->set_input("gongyuan");
  context()->composition().push_back(Segment(0, 8));
  auto source = New<ListTranslation>(Words(kWords, 8));
  auto filtered = filter_->Apply(source, nullptr);
  EXPECT_EQ(0, source->index());
  EXPECT_TRUE(scorer_->frames.empty());
  filtered->Peek();
  filtered->Peek();
  EXPECT_EQ(1, scorer_->frames.size());
}

TEST_F(SelectiveChoiceTest, SendsSessionTextAndTheOriginalRank) {
  scorer_->choice = 1;
  Show("gongyuan", Words(kWords, 8));
  auto first = scorer_->Fields();
  ASSERT_EQ(11, first.size());
  EXPECT_EQ("-", first[5]);
  EXPECT_EQ("gongyuan", first[6]);
  EXPECT_EQ("e585ace58583,phrase,0", first[7]);
  // The screen reads 公园 公元 宫苑: the third item was third for the engine too,
  // the second one was its first.
  Select(1);
  scorer_->choice = 0;
  Show("li", Words({"里", "力"}, 2));
  auto next = scorer_->Fields();
  EXPECT_EQ(first[0], next[0]) << "same session";
  EXPECT_NE(first[1], next[1]) << "new attempt";
  EXPECT_EQ("1", next[2]);
  EXPECT_EQ("0", next[3]);
  EXPECT_EQ("0", next[4]);
  EXPECT_EQ("e585ace58583", next[5]);
  Show("lian", Words({"连", "脸"}, 4));
  EXPECT_EQ("0", scorer_->Fields()[2]) << "reported once";
}

TEST_F(SelectiveChoiceTest, RollingCommitsAreContextButNotEvidence) {
  Show("zhoumo", Words({"周末", "周默"}, 6));
  context()->set_property("rolling_commit", "周末");
  context()->set_property("rolling_commit", "");
  Show("gongyuan", Words(kWords, 8));
  const auto fields = scorer_->Fields();
  EXPECT_EQ("0", fields[2]) << "no earlier frame is settled by it";
  EXPECT_EQ("-1", fields[3]);
  EXPECT_EQ("e591a8e69cab", fields[5]);
}

TEST_F(SelectiveChoiceTest, PunctuationAndTypedCharactersStayInTheText) {
  Show("li", Words({"里", "力"}, 2));
  Select(1);
  Show("li", Words({"里", "力"}, 2));
  const auto word = scorer_->Fields();
  context()->Clear();
  context()->update_notifier()(context());
  Type("li", 1);
  CommitOther(",", "，");
  Press(XK_Shift_L);
  Press('?', kShiftMask);
  Press(XK_Return);
  Press('8');
  const auto frames = scorer_->frames.size();
  Show("li", Words({"里", "力"}, 2));
  ASSERT_EQ(frames + 1, scorer_->frames.size());
  const auto fields = scorer_->Fields();
  EXPECT_EQ(word[0], fields[0]) << "same session";
  EXPECT_EQ("e58a9be58a9befbc8c3f38", fields[5]);
  EXPECT_EQ("1", fields[3]) << "the word before them still counts";
}

TEST_F(SelectiveChoiceTest, KeepsAtMost64WholeCharacters) {
  for (int i = 0; i < 40; ++i) {
    Type("li", 0);
    CommitOther(",", "，");
  }
  CommitOther("x", "😀");
  Show("li", Words({"里", "力"}, 2));
  const string text = scorer_->Fields()[5];
  EXPECT_EQ(63 * 6 + 8, text.size());
  EXPECT_EQ("efbc8c", text.substr(0, 6));
  EXPECT_EQ("f09f9880", text.substr(text.size() - 8));
}

TEST_F(SelectiveChoiceTest, ControlCharactersNeverReachTheScorer) {
  Type("li", 0);
  CommitOther("x", "a\tb");
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ("-", scorer_->Fields()[5]);
}

TEST_F(SelectiveChoiceTest, AcceptingItsOwnMoveIsNotEvidence) {
  scorer_->choice = 1;
  Show("gongyuan", Words(kWords, 8));
  Select(0);
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ("0", scorer_->Fields()[2]);
  EXPECT_EQ("e585ace59bad", scorer_->Fields()[5]);
}

TEST_F(SelectiveChoiceTest, PromptBackspaceWithdrawsOneCharacter) {
  const KeyEvent backspace(XK_BackSpace, 0);
  Show("li", Words({"里", "力"}, 2));
  Select(1);
  context()->unhandled_key_notifier()(context(), backspace);
  Show("li", Words({"里", "力"}, 2));
  auto fields = scorer_->Fields();
  EXPECT_EQ("1", fields[3]);
  EXPECT_EQ("1", fields[4]);
  EXPECT_EQ("-", fields[5]);
  const string session = fields[0];
  Select(1);
  context()->unhandled_key_notifier()(context(), backspace);
  context()->unhandled_key_notifier()(context(), backspace);
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ(session, scorer_->Fields()[0]);
  EXPECT_EQ("0", scorer_->Fields()[2]) << "deleting further settles nothing";
  EXPECT_EQ("-", scorer_->Fields()[5]);
}

TEST_F(SelectiveChoiceTest, BackspaceRemovesTheLastCharacter) {
  Show("gongyuan", Words(kWords, 8));
  Select(0);
  Press(XK_BackSpace);
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ("e585ac", scorer_->Fields()[5]);
  EXPECT_EQ("0", scorer_->Fields()[2]) << "a changed word is not a choice";
  Select(0);
  CommitOther(",", "，");
  Press(XK_BackSpace);
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ("e585ace9878c", scorer_->Fields()[5]);
  EXPECT_EQ("0", scorer_->Fields()[4]) << "only the comma was withdrawn";
}

TEST_F(SelectiveChoiceTest, BackspaceTakesANewLineAwayFirst) {
  Type("li", 0);
  Press(XK_Return);
  Press(XK_BackSpace);
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ("e9878c", scorer_->Fields()[5]);
  Select(1);
  CommitOther(",", "，");
  Press(XK_Return);
  Press(XK_BackSpace);
  Press(XK_BackSpace);
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ("e9878ce58a9b", scorer_->Fields()[5]);
}

TEST_F(SelectiveChoiceTest, FollowsNothingWhileTypingEnglish) {
  Type("li", 0);
  context()->set_option("ascii_mode", true);
  Press('a');
  CommitOther("x", "secret");
  context()->set_option("ascii_mode", false);
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ("-", scorer_->Fields()[5]);
}

TEST_F(SelectiveChoiceTest, ACancelledCompositionKeepsTheTextBeforeIt) {
  Type("li", 0);
  Show("gongyuan", Words(kWords, 8));
  context()->abort_notifier()(context());
  context()->Clear();
  Show("li", Words({"里", "力"}, 2));
  EXPECT_EQ("e9878c", scorer_->Fields()[5]);
  EXPECT_EQ("0", scorer_->Fields()[2]);
}

TEST_F(SelectiveChoiceTest, WithdrawsOneCharacterFromAFullHistory) {
  for (int i = 0; i < 70; ++i) {
    Show("li", Words({"里", "力"}, 2));
    Select(0);
  }
  Show("li", Words({"里", "力"}, 2));
  const auto full = scorer_->Fields();
  EXPECT_EQ(64 * 6, full[5].size());
  Select(1);
  context()->unhandled_key_notifier()(context(), KeyEvent(XK_BackSpace, 0));
  Show("li", Words({"里", "力"}, 2));
  const auto fields = scorer_->Fields();
  EXPECT_EQ("1", fields[4]);
  EXPECT_EQ(full[0], fields[0]) << "same session";
  EXPECT_EQ(full[5], fields[5]);
}

TEST_F(SelectiveChoiceTest, ForgetsTextOnAnyDiscontinuity) {
  const vector<std::function<void()>> breaks{
      [this] { context()->set_property("client_app", "browser"); },
      [this] { context()->set_option("ascii_mode", true);
               context()->set_option("ascii_mode", false); },
      [this] { context()->unhandled_key_notifier()(
                   context(), KeyEvent(XK_Left, 0)); },
      [this] { Press('a', kControlMask); },
  };
  for (size_t i = 0; i < breaks.size(); ++i) {
    Show("li", Words({"里", "力"}, 2));
    Select(0);
    Show("li", Words({"里", "力"}, 2));
    ASSERT_NE("-", scorer_->Fields()[5]) << i;
    context()->Clear();
    breaks[i]();
    Show("li", Words({"里", "力"}, 2));
    EXPECT_EQ("-", scorer_->Fields()[5]) << i;
    EXPECT_EQ("0", scorer_->Fields()[2]) << i;
    context()->Clear();
  }
}

TEST_F(SelectiveChoiceTest, AnEditedCompositionIsLeftAlone) {
  scorer_->choice = 1;
  Show("gongyuan", Words(kWords, 8));
  EXPECT_EQ(kWords, Show("gongyua", Words(kWords, 7)));
  EXPECT_EQ(kWords, Show("gongyuan", Words(kWords, 8)));
  EXPECT_EQ(1, scorer_->frames.size());
  context()->Clear();
  context()->update_notifier()(context());
  EXPECT_NE(kWords, Show("gongyuan", Words(kWords, 8)));
}

TEST_F(SelectiveChoiceTest, EditingOutsideThePlainInputCountsAsEditing) {
  scorer_->choice = 1;
  const auto show_at = [this](const string& input, size_t caret) {
    Show(input, Words(kWords, input.size()));
    context()->set_caret_pos(caret);
    return Texts(filter_->Apply(
        New<ListTranslation>(Words(kWords, input.size())), nullptr));
  };
  const vector<std::function<void()>> edits{
      [&] { show_at("gongyuan", 4); },
      [&] { Show("gongyuan'", Words(kWords, 8)); },
      [&] { Show(string(33, 'a'), Words(kWords, 33)); },
      [&] {
        context()->set_input("gongyuan");
        context()->composition().clear();
        for (int start : {0, 4})
          context()->composition().push_back(Segment(start, start + 4));
        Texts(filter_->Apply(New<ListTranslation>(Words({"元"}, 8)), nullptr));
      },
  };
  for (bool seen : {true, false}) {
    for (size_t i = 0; i < edits.size(); ++i) {
      Type("li", 0);
      if (seen)
        EXPECT_NE(kWords, Show("gongyuan", Words(kWords, 8))) << i;
      edits[i]();
      const auto frames = scorer_->frames.size();
      EXPECT_EQ(kWords, Show("gongyuan", Words(kWords, 8))) << i << seen;
      EXPECT_EQ(kWords, Show("gongyuang", Words(kWords, 9))) << i << seen;
      EXPECT_EQ(frames, scorer_->frames.size()) << i << seen;
      Select(1);
      EXPECT_NE(kWords, Show("gongyuan", Words(kWords, 8)))
          << "the next composition is new";
      EXPECT_EQ("0", scorer_->Fields()[2]) << "and learns nothing from it";
      EXPECT_NE("-", scorer_->Fields()[5]);
      context()->Clear();
      context()->update_notifier()(context());
    }
  }
}

class ProcessChoiceScorerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char name[] = "/tmp/selective_choice_XXXXXX";
    ASSERT_NE(nullptr, mkdtemp(name));
    directory_ = name;
  }
  void TearDown() override { fs::remove_all(directory_); }

  void Run(const string& script) {
    std::ofstream(directory_ / "scorer.sh") << script;
    scorer_ = std::make_unique<ProcessChoiceScorer>(
        vector<string>{"/bin/sh", (directory_ / "scorer.sh").string()},
        directory_.string());
  }

  // Asks until the child has started and answered, for at most five seconds.
  int Ask(int words = 5, std::chrono::milliseconds budget = 500ms) {
    serial_ = 0;
    for (int i = 0; i < 100 && !serial_; ++i) {
      choice_ = scorer_->Query("frame", words, Clock::now() + budget, &serial_);
      if (!serial_)
        std::this_thread::sleep_for(50ms);
    }
    return choice_;
  }

  fs::path directory_;
  std::unique_ptr<ProcessChoiceScorer> scorer_;
  uint64_t serial_ = 0;
  int choice_ = 0;
};

TEST_F(ProcessChoiceScorerTest, AnswersOnceTheChildIsReady) {
  Run("echo 'READY 3'\nwhile read n f; do echo \"$n 3\"; done\n");
  EXPECT_EQ(3, Ask());
  EXPECT_GT(serial_, 0);
  const auto before = serial_;
  EXPECT_EQ(3, Ask());
  EXPECT_GT(serial_, before);
}

TEST_F(ProcessChoiceScorerTest, NeverWaitsForAChildThatIsLoading) {
  Run("sleep 5\n");
  uint64_t serial = 0;
  const auto start = Clock::now();
  for (int i = 0; i < 20; ++i)
    EXPECT_EQ(0, scorer_->Query("frame", 5, Clock::now() + 200ms, &serial));
  EXPECT_LT(Clock::now() - start, 200ms);
  EXPECT_EQ(0, serial);
}

TEST_F(ProcessChoiceScorerTest, DropsALateAnswerAndRecovers) {
  Run("echo 'READY 3'\nread n f; sleep 0.3; echo \"$n 3\"\n"
      "while read n f; do echo \"$n 2\"; done\n");
  uint64_t serial = 0;
  // Reach the ready state, then send the frame that is answered late.
  for (int i = 0; i < 100 && !fs::exists(directory_ / "never"); ++i) {
    const auto start = Clock::now();
    EXPECT_EQ(0, scorer_->Query("frame", 5, Clock::now() + 30ms, &serial));
    if (Clock::now() - start >= 25ms)
      break;
    std::this_thread::sleep_for(20ms);
  }
  EXPECT_EQ(0, serial);
  EXPECT_EQ(2, Ask()) << "the late 3 must not answer the next frame";
}

TEST_F(ProcessChoiceScorerTest, RejectsAnotherProtocolAndBadAnswers) {
  for (const char* script :
       {"echo READY\nwhile read n f; do echo \"$n 1\"; done\n",
        "echo 'READY 3'\nwhile read n f; do echo \"$n 7\"; done\n",
        "echo 'READY 3'\nwhile read n f; do echo \"9$n 1\"; done\n",
        "exit 1\n"}) {
    Run(script);
    uint64_t serial = 0;
    for (int i = 0; i < 20; ++i) {
      EXPECT_EQ(0, scorer_->Query("frame", 5, Clock::now() + 100ms, &serial));
      std::this_thread::sleep_for(20ms);
    }
    EXPECT_EQ(0, serial) << script;
  }
}

TEST_F(ProcessChoiceScorerTest, NeedsAPrivateRuntime) {
  EXPECT_EQ(nullptr, ProcessChoiceScorer::ForRuntime(""));
  EXPECT_EQ(nullptr, ProcessChoiceScorer::ForRuntime("relative"));
  EXPECT_EQ(nullptr, ProcessChoiceScorer::ForRuntime(directory_.string()));
  for (const char* name : {"service.py", "manifest.json"}) {
    std::ofstream(directory_ / name) << "x";
    chmod((directory_ / name).c_str(), 0600);
  }
  auto scorer = ProcessChoiceScorer::ForRuntime(directory_.string());
  EXPECT_NE(nullptr, scorer);
  EXPECT_EQ(scorer, ProcessChoiceScorer::ForRuntime(directory_.string()));
  chmod(directory_.c_str(), 0770);
  EXPECT_EQ(nullptr, ProcessChoiceScorer::ForRuntime(directory_.string()));
  chmod(directory_.c_str(), 0700);
  EXPECT_NE(nullptr, ProcessChoiceScorer::ForRuntime(directory_.string()));
  chmod((directory_ / "service.py").c_str(), 0644);
  EXPECT_EQ(nullptr, ProcessChoiceScorer::ForRuntime(directory_.string()));
}

}  // namespace
