//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include "selective_choice_filter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <locale>
#include <sstream>

#include <rime/candidate.h>
#include <rime/common.h>
#include <rime/commit_history.h>
#include <rime/composition.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/deployer.h>
#include <rime/engine.h>
#include <rime/gear/translator_commons.h>
#include <rime/key_event.h>
#include <rime/key_table.h>
#include <rime/menu.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime/ticket.h>
#include <rime/translation.h>

#include "rerank_plan.h"

namespace rime {

using namespace std::chrono_literals;
using Clock = SelectiveChoiceScorer::Clock;

namespace {

constexpr size_t kPageWords = 5;
constexpr size_t kMaxCode = 32;
constexpr size_t kHanBytes = 3;
constexpr size_t kMaxHistory = 64 * kHanBytes;
constexpr size_t kMaxWord = 8 * kHanBytes;
constexpr size_t kMinWindow = 32;
constexpr size_t kMaxWindow = 256;
constexpr auto kBudget = 15ms;
constexpr auto kIdle = 90s;
constexpr auto kUndoTime = 1800ms;

// Identifies sessions and attempts to the scorer, which outlives both.
std::atomic<uint64_t> next_id{1};

bool IsWordType(const string& type) {
  return type == "phrase" || type == "user_phrase" || type == "table" ||
         type == "user_table";
}

// U+3400 to U+9FFF only, three UTF-8 bytes each, at most 64 characters.
bool IsHan(const string& text) {
  if (text.empty() || text.size() % kHanBytes || text.size() > kMaxHistory)
    return false;
  for (size_t i = 0; i < text.size(); i += kHanBytes) {
    const unsigned a = static_cast<unsigned char>(text[i]);
    const unsigned b = static_cast<unsigned char>(text[i + 1]);
    const unsigned c = static_cast<unsigned char>(text[i + 2]);
    if (a < 0xe3 || a > 0xe9 || (b & 0xc0) != 0x80 || (c & 0xc0) != 0x80 ||
        (a == 0xe3 && b < 0x90))
      return false;
  }
  return true;
}

string Hex(const string& text) {
  if (text.empty())
    return "-";
  static constexpr char kDigits[] = "0123456789abcdef";
  string out;
  for (unsigned char c : text) {
    out += kDigits[c >> 4];
    out += kDigits[c & 15];
  }
  return out;
}

bool IsEligible(Context* ctx) {
  return ctx && ctx->get_option("zh_hans") && !ctx->get_option("ascii_mode") &&
         !ctx->get_option("dumb") && !ctx->get_option("selective_choice_off") &&
         ctx->composition().size() == 1 &&
         ctx->caret_pos() == ctx->input().size() && !ctx->input().empty() &&
         ctx->input().size() <= kMaxCode &&
         ctx->input().find_first_not_of("abcdefghijklmnopqrstuvwxyz") ==
             string::npos;
}

}  // namespace

// The session text and the open composition. Lives in memory only, and is
// forgotten when the client application changes, after an idle pause, and on
// any commit or key that this filter doesn't fully understand.
struct SelectiveChoiceState {
  // What happened to the last scored frame, reported once with the next one.
  struct Feedback {
    uint64_t serial = 0;
    int rank = -1;
    bool undo = false;
  };

  uint64_t session = ++next_id;
  uint64_t attempt = 0;
  uint64_t serial = 0;
  string client;
  string history;
  string history_before_commit;
  size_t committed_size = 0;
  string code;
  vector<string> words;  // In the engine's order.
  Feedback feedback;
  Clock::time_point touched{};
  Clock::time_point committed{};
  bool moved = false;
  bool blocked = false;

  void EndAttempt() {
    attempt = 0;
    serial = 0;
    words.clear();
    code.clear();
    moved = false;
    blocked = false;
  }

  void Reset() {
    EndAttempt();
    feedback = {};
    history.clear();
    history_before_commit.clear();
    committed_size = 0;
    session = ++next_id;
    committed = {};
  }

  void BeginFrame(Context* ctx) {
    const string app = ctx->get_property("client_app");
    const auto now = Clock::now();
    if (app != client || now - touched > kIdle) {
      Reset();
      client = app;
    }
    touched = now;
    const string& input = ctx->input();
    // An edited or revisited composition can't reuse an earlier suggestion.
    if (attempt && (input.size() <= code.size() ||
                    input.compare(0, code.size(), code) != 0))
      blocked = true;
    if (!attempt)
      attempt = ++next_id;
    serial = 0;
    words.clear();
    moved = false;
    code = input;
  }

  void OnCommit(Context* ctx) {
    if (ctx->get_property("client_app") != client || !IsEligible(ctx)) {
      Reset();
      return;
    }
    const string text = ctx->GetCommitText();
    const auto& segment = ctx->composition().back();
    const auto selected = segment.GetSelectedCandidate();
    if (!IsHan(text) || !selected || selected->start() != 0 ||
        selected->end() != ctx->input().size() || selected->text() != text ||
        ctx->commit_history().empty() ||
        ctx->commit_history().back().text != text) {
      Reset();
      return;
    }
    const auto word = std::find(words.begin(), words.end(), text);
    feedback = {};
    // Accepting a word that this filter moved says nothing about the order.
    if (serial && !blocked && code == ctx->input() && word != words.end() &&
        (!moved || segment.selected_index > 0) &&
        segment.selected_index < words.size()) {
      feedback.serial = serial;
      feedback.rank = static_cast<int>(word - words.begin());
    }
    history_before_commit = history;
    committed_size = text.size();
    AppendHistory(text);
    committed = touched = Clock::now();
    EndAttempt();
  }

  // rolling_commit sent leading words to the client by itself. They are context
  // for what follows, and say nothing about this filter's order.
  void OnRollingCommit(Context* ctx, const string& text) {
    if (ctx->get_property("client_app") != client || !IsHan(text)) {
      Reset();
      return;
    }
    feedback = {};
    history_before_commit.clear();
    committed_size = 0;
    AppendHistory(text);
    touched = Clock::now();
    EndAttempt();
  }

  void AppendHistory(const string& text) {
    history += text;
    if (history.size() > kMaxHistory)
      history.erase(0, history.size() - kMaxHistory);
  }

  void OnUnhandledKey(Context* ctx, const KeyEvent& key) {
    if (key.release())
      return;
    // Only a prompt backspace over a single character is a certain undo.
    if (key.keycode() == XK_BackSpace && !key.modifier() &&
        !ctx->IsComposing() && feedback.serial && !feedback.undo &&
        committed_size == kHanBytes &&
        Clock::now() - committed < kUndoTime &&
        ctx->get_property("client_app") == client) {
      history = history_before_commit;
      feedback.undo = true;
      return;
    }
    Reset();
  }
};

namespace {

class SelectiveChoiceTranslation : public PrefetchTranslation {
 public:
  SelectiveChoiceTranslation(an<Translation> translation,
                             const std::shared_ptr<SelectiveChoiceState>& state,
                             std::shared_ptr<SelectiveChoiceScorer> scorer,
                             Context* context)
      : PrefetchTranslation(translation),
        state_(state),
        scorer_(std::move(scorer)),
        context_(context) {}

 protected:
  bool Replenish() override {
    if (first_) {
      first_ = false;
      if (auto state = state_.lock()) {
        try {
          if (IsEligible(context_))
            Consider(state.get());
          else
            state->Reset();
        } catch (...) {
          state->Reset();
        }
      }
    }
    return !cache_.empty();
  }

 private:
  // Buffers upstream candidates in order. Returns whether more remain.
  bool Fill(size_t size, Clock::time_point deadline) {
    while (cache_.size() < size && !translation_->exhausted() &&
           Clock::now() < deadline) {
      auto candidate = translation_->Peek();
      if (!candidate)
        break;
      if (buffered_.insert(candidate->text()).second)
        cache_.push_back(candidate);
      translation_->Next();
    }
    // The uniquifier upstream checked the next candidate only against what the
    // menu shows, not against this buffer. Never leave a repeat there: the menu
    // would take it directly once the buffer is empty.
    while (!translation_->exhausted()) {
      auto next = translation_->Peek();
      if (!next || !buffered_.count(next->text()))
        break;
      translation_->Next();
    }
    return !translation_->exhausted();
  }

  // Whether the last buffered word still covers the whole input, so that the
  // group of whole-input words could continue past the buffer.
  bool GroupMayContinue(bool more, const string& code) const {
    if (!more)
      return false;
    for (auto it = cache_.rbegin(); it != cache_.rend(); ++it) {
      auto phrase = As<Phrase>(Candidate::GetGenuineCandidate(*it));
      if (phrase && IsWordType(phrase->type()))
        return (*it)->start() == 0 && (*it)->end() == code.size();
    }
    return false;
  }

  // Applies the plugin's rerank plan to the one intended move: the group must be
  // complete, and the plan must emit that move and nothing else.
  bool IsAllowed(const SelectiveChoiceState& state,
                 size_t choice,
                 Clock::time_point deadline) {
    size_t window = kMinWindow;
    bool more = Fill(window, deadline);
    while (GroupMayContinue(more, state.code) && window < kMaxWindow &&
           Clock::now() < deadline) {
      window *= 2;
      more = Fill(window, deadline);
    }
    if (Clock::now() >= deadline || (more && cache_.size() < window) ||
        GroupMayContinue(more, state.code))
      return false;
    vector<RerankPlanCandidate> items;
    set<string> texts;
    for (const auto& candidate : cache_) {
      auto phrase = As<Phrase>(Candidate::GetGenuineCandidate(candidate));
      const string type = phrase ? phrase->type() : candidate->type();
      const bool word = IsWordType(type);
      if (!texts.insert(candidate->text()).second)
        return false;
      items.push_back({items.size(), candidate->start(), candidate->end(),
                       word ? "word" : type, type, candidate->text(),
                       phrase && word});
    }
    auto config = DefaultRerankPlanConfig();
    config.window = static_cast<int>(window);
    auto policy = DefaultRerankScoringPolicy();
    policy.baseline_policy_id = "selective-choice-v1";
    const auto plan = BuildRerankPlan("luna_pinyin", state.code, state.history,
                                      "", config, policy, items, more);
    if (!plan.identity || !plan.groups || plan.groups->empty())
      return false;
    const auto& group = plan.groups->front();
    if (!group.complete || !*group.complete || !group.candidate_indexes ||
        group.candidate_indexes->size() <= choice ||
        group.candidate_indexes->front() != 0 ||
        group.candidate_indexes->at(choice) != choice)
      return false;
    RerankScoreResult result;
    result.version = kRerankScoreResultVersion;
    result.plan_identity = plan.identity;
    result.candidate_scores = vector<RerankCandidateScore>();
    for (size_t i = 0; i < items.size(); ++i)
      result.candidate_scores->push_back(
          MakeRerankCandidateScore(i == choice ? 1.0 : 0.0, 0.0, 0.0));
    vector<size_t> order;
    if (!ReplayRerankPlan(plan, result, &order) || order.size() != items.size())
      return false;
    for (size_t i = 0; i < order.size(); ++i) {
      if (order[i] != (i == 0 ? choice : i <= choice ? i - 1 : i))
        return false;
    }
    return true;
  }

  void Consider(SelectiveChoiceState* state) {
    const auto deadline = Clock::now() + kBudget;
    state->BeginFrame(context_);
    if (state->blocked)
      return;
    Fill(kPageWords, deadline);
    if (cache_.empty() || Clock::now() >= deadline)
      return;
    const auto feedback = state->feedback;
    state->feedback = {};
    std::ostringstream frame;
    frame.imbue(std::locale::classic());
    frame << state->session << " " << state->attempt << " " << feedback.serial
          << " " << feedback.rank << " " << int(feedback.undo) << " "
          << Hex(state->history) << " " << state->code << std::setprecision(16);
    for (const auto& candidate : cache_) {
      auto phrase = As<Phrase>(Candidate::GetGenuineCandidate(candidate));
      const string text = candidate->text();
      if (!phrase || !phrase->is_exact_match() || !IsWordType(phrase->type()) ||
          candidate->start() != 0 || candidate->end() != state->code.size() ||
          !IsHan(text) || text.size() > kMaxWord ||
          !std::isfinite(candidate->quality()) ||
          std::find(state->words.begin(), state->words.end(), text) !=
              state->words.end())
        break;
      state->words.push_back(text);
      frame << " " << Hex(text) << "," << phrase->type() << ","
            << candidate->quality();
    }
    const auto attempt = state->attempt;
    const int choice =
        scorer_->Query(frame.str(), static_cast<int>(state->words.size()),
                       deadline, &state->serial);
    if (choice <= 0 || size_t(choice) >= state->words.size() ||
        !IsAllowed(*state, choice, deadline))
      return;
    if (state->attempt != attempt || !IsEligible(context_) ||
        context_->input() != state->code ||
        context_->composition().back().selected_index != 0 ||
        Clock::now() >= deadline)
      return;
    cache_.splice(cache_.begin(), cache_, std::next(cache_.begin(), choice));
    state->moved = true;
  }

  std::weak_ptr<SelectiveChoiceState> state_;
  std::shared_ptr<SelectiveChoiceScorer> scorer_;
  Context* context_;
  bool first_ = true;
  set<string> buffered_;
};

}  // namespace

SelectiveChoiceFilter::SelectiveChoiceFilter(const Ticket& ticket)
    : Filter(ticket) {
  if (name_space_ == "filter")
    name_space_ = "selective_choice";
  Context* ctx = engine_ ? engine_->context() : nullptr;
  Config* config = ticket.schema ? ticket.schema->config() : nullptr;
  if (!ctx || !config || ticket.schema->schema_id() != "luna_pinyin")
    return;
  // The input method only: tools and tests that load the same schema must not
  // start a model.
  if (Service::instance().deployer().app_name != "rime.squirrel")
    return;
  bool enabled = false;
  // Two filters must not reorder the same page, so the other one has to be
  // turned off explicitly.
  bool reranking = true;
  if (!config->GetBool(name_space_ + "/enabled", &enabled) || !enabled ||
      !config->GetBool("llm_rerank/reranking_enabled", &reranking) || reranking)
    return;
  config->GetString(name_space_ + "/runtime", &runtime_);
  if (runtime_.empty()) {
    if (const char* home = getenv("HOME"))
      runtime_ = string(home) +
                 "/Library/Application Support/Squirrel/SelectiveChoice/current";
  }
  auto state = state_ = std::make_shared<SelectiveChoiceState>();
  connections_.push_back(ctx->commit_notifier().connect([state](Context* c) {
    try {
      state->OnCommit(c);
    } catch (...) {
      state->Reset();
    }
  }));
  connections_.push_back(ctx->abort_notifier().connect(
      [state](Context*) { state->Reset(); }));
  connections_.push_back(ctx->update_notifier().connect([state](Context* c) {
    if (c->input().empty() && state->attempt) {
      state->EndAttempt();
      state->feedback = {};
    }
  }));
  connections_.push_back(ctx->unhandled_key_notifier().connect(
      [state](Context* c, const KeyEvent& key) {
        try {
          state->OnUnhandledKey(c, key);
        } catch (...) {
          state->Reset();
        }
      }));
  connections_.push_back(ctx->option_update_notifier().connect(
      [state](Context*, const string& option) {
        if (option == "ascii_mode" || option == "zh_hans" ||
            option == "selective_choice_off")
          state->Reset();
      }));
  connections_.push_back(ctx->property_update_notifier().connect(
      [state](Context* c, const string& property) {
        if (property == "client_app") {
          state->Reset();
        } else if (property == "rolling_commit") {
          const string text = c->get_property(property);
          if (!text.empty())
            state->OnRollingCommit(c, text);
        }
      }));
}

SelectiveChoiceFilter::~SelectiveChoiceFilter() {
  for (auto& connection : connections_)
    connection.disconnect();
}

an<Translation> SelectiveChoiceFilter::Apply(an<Translation> translation,
                                             CandidateList*) {
  if (!state_)
    return translation;
  // The runtime may be installed after the session started.
  if (!scorer_)
    scorer_ = ProcessChoiceScorer::ForRuntime(runtime_);
  if (!scorer_)
    return translation;
  return New<SelectiveChoiceTranslation>(translation, state_, scorer_,
                                         engine_->context());
}

}  // namespace rime
