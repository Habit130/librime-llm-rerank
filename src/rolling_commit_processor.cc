//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include "rolling_commit_processor.h"

#include <algorithm>
#include <atomic>
#include <utility>

#include <rime/algo/syllabifier.h>
#include <rime/candidate.h>
#include <rime/composition.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/prism.h>
#include <rime/dict/table.h>
#include <rime/dict/user_dictionary.h>
#include <rime/engine.h>
#include <rime/gear/grammar.h>
#include <rime/gear/translator_commons.h>
#include <rime/key_event.h>
#include <rime/menu.h>
#include <rime/schema.h>
#include <rime/ticket.h>

#include "conversion_margin.h"
#include "input_archive_session.h"
#include "rerank_plan.h"

namespace rime {

namespace {

// The reranker reads the archive socket under its own namespace, which a schema
// can rename with `llm_rerank@name`.
bool ArchivesInput(Config* config) {
  if (!ReadInputArchiveSocket(config).empty())
    return true;
  const string prefix = "llm_rerank@";
  const auto filters = config->GetList("engine/filters");
  for (size_t i = 0; filters && i < filters->size(); ++i) {
    const auto filter = filters->GetValueAt(i);
    if (!filter || filter->str().compare(0, prefix.size(), prefix) != 0)
      continue;
    string socket;
    if (config->GetString(
            filter->str().substr(prefix.size()) + "/input_archive/socket",
            &socket) &&
        !socket.empty())
      return true;
  }
  return false;
}

// Require at least twenty uses for each use of a competing word.
constexpr int kDominance = 20;
// Beside a margin over every other reading, half as many uses of competing
// words as of this one is the most that still counts as the user's own habit.
constexpr int kFamiliarShare = 2;
constexpr size_t kMaxInput = 100;
std::atomic<uint64_t> next_ticket{0};

size_t CharacterSize(unsigned char lead) {
  return lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
}

// The byte size of the first `count` characters, or npos when there are fewer.
size_t PrefixSize(const string& text, size_t from, size_t count) {
  size_t at = from;
  while (count > 0 && at < text.size()) {
    at += CharacterSize(static_cast<unsigned char>(text[at]));
    --count;
  }
  return count > 0 || at > text.size() ? string::npos : at - from;
}

size_t CountCharacters(const string& text) {
  size_t count = 0;
  for (unsigned char c : text)
    count += (c & 0xc0) != 0x80;
  return count;
}

bool IsLetter(int keycode) {
  return keycode >= 'a' && keycode <= 'z';
}

bool IsPlainInput(const string& input) {
  return !input.empty() && input.size() <= kMaxInput &&
         std::all_of(input.begin(), input.end(),
                     [](char c) { return IsLetter(c); });
}

}  // namespace

RollingCommitProcessor::RollingCommitProcessor(const Ticket& ticket)
    : Processor(ticket) {
  if (name_space_ == "processor")
    name_space_ = "rolling_commit";
  Config* config = ticket.schema ? ticket.schema->config() : nullptr;
  if (!engine_ || !config || ticket.schema->schema_id() != "luna_pinyin")
    return;
  config->GetBool(name_space_ + "/enabled", &enabled_);
  // The input archive follows commits through the context, which these skip.
  if (ArchivesInput(config))
    enabled_ = false;
  if (!enabled_)
    return;
  // Preserve the history thresholds of explicitly tuned schemas.
  const bool uses = config->GetInt(name_space_ + "/min_uses", &min_uses_);
  const bool singles =
      config->GetInt(name_space_ + "/min_single_uses", &min_single_uses_);
  require_history_ = uses || singles;
  config->GetBool(name_space_ + "/require_history", &require_history_);
  if (require_history_) {
    min_characters_ = 1;
    stable_keys_ = 3;
    characters_ahead_ = 2;
    finish_word_ = false;
  }
  config->GetInt(name_space_ + "/min_characters", &min_characters_);
  config->GetInt(name_space_ + "/stable_keys", &stable_keys_);
  config->GetInt(name_space_ + "/characters_ahead", &characters_ahead_);
  config->GetBool(name_space_ + "/finish_word", &finish_word_);
  config->GetDouble(name_space_ + "/min_margin", &min_margin_);
  min_characters_ = std::max(min_characters_, 1);
  stable_keys_ = std::max(stable_keys_, 1);
  characters_ahead_ = std::max(characters_ahead_, 1);
  min_uses_ = std::max(min_uses_, 1);
  min_single_uses_ = std::max(min_single_uses_, min_uses_);
  Ticket source(ticket.engine, "translator");
  source.schema = ticket.schema;
  translator_ = std::make_unique<TranslatorOptions>(source);
  // The mouse and the host can edit, cancel or retarget between key events.
  auto* ctx = engine_->context();
  connections_.push_back(ctx->update_notifier().connect(
      [this](Context* c) { OnUpdate(c); }));
  connections_.push_back(ctx->option_update_notifier().connect(
      [this](Context*, const string&) { Reset(); }));
  connections_.push_back(ctx->property_update_notifier().connect(
      [this](Context* c, const string& name) {
        if (name == "client_app")
          Reset();
        else if (name == "rolling_commit_request")
          Request(c);
        else if (name == "rolling_commit_result")
          Ready(c, false);
        else if (name == "rolling_commit_refined_result")
          Ready(c, true);
        else if (name == "rolling_commit_finish")
          Finish(c);
      }));
  if (auto component = Dictionary::Require("dictionary"))
    dictionary_.reset(component->Create(source));
  if (auto component = UserDictionary::Require("user_dictionary"))
    user_dictionary_.reset(component->Create(source));
  if (dictionary_ && dictionary_->Load() && user_dictionary_ &&
      user_dictionary_->Load()) {
    user_dictionary_->Attach(dictionary_->primary_table(),
                             dictionary_->prism());
    lookup_ = [this](const string& code, const string& word,
                     const string& suffix) {
      return LookUp(code, word, suffix);
    };
    if (auto component = Grammar::Require("grammar"))
      grammar_.reset(component->Create(config));
    margin_ = std::make_unique<ConversionMargin>(
        dictionary_.get(), user_dictionary_.get(), grammar_.get());
    margins_ = [this](const string& input, const vector<string>& words) {
      return margin_->Measure(input, words);
    };
  }
}

RollingCommitProcessor::~RollingCommitProcessor() {
  for (auto& connection : connections_)
    connection.disconnect();
}

// The frontend can collapse the list for this menu. An old offer must
// never hide a manual selection, a different client or a later composition.
void RollingCommitProcessor::WithdrawOffer() {
  if (ticket_.empty())
    return;
  ticket_.clear();
  engine_->context()->set_property("rolling_commit_offer", "");
}

void RollingCommitProcessor::Reset() {
  input_.clear();
  words_.clear();
  expected_input_.clear();
  WithdrawOffer();
  requested_text_.clear();
  read_ = Read::kPending;
  offered_menu_.reset();
}

// Only the speller's expected append can carry stability across keys, even
// with last-word completion off. An intervening edit may restore the exact
// spelling before the next key, so looking at key-time snapshots is not enough.
void RollingCommitProcessor::OnUpdate(Context* ctx) {
  if (expected_input_.empty() || ctx->input() != expected_input_ ||
      ctx->caret_pos() != ctx->input().size()) {
    Reset();
    return;
  }
  expected_input_.clear();
  WithdrawOffer();
  requested_text_.clear();
  read_ = Read::kPending;
  offered_menu_.reset();
  if (!finish_word_ || !IsPlainInput(ctx->input()) ||
      ctx->composition().size() != 1 ||
      translator_->IsUserDictDisabledFor(ctx->input()))
    return;
  const auto& segment = ctx->composition().back();
  if (!segment.menu || segment.selected_index || segment.HasTag("paging"))
    return;
  offered_menu_ = segment.menu;
  ticket_ = "1 " + std::to_string(++next_ticket);
  ctx->set_property("rolling_commit_offer", ticket_);
}

void RollingCommitProcessor::Send(Context* ctx, const string& text) {
  // Skip the choice and learning notifications. Only the context changes.
  ctx->set_property("rolling_commit", text);
  engine_->CommitText(text);
  ctx->set_property("rolling_commit", "");
}

bool RollingCommitProcessor::FullySpelled(const DictEntry& entry,
                                            const string& input,
                                            size_t start,
                                            size_t length) const {
  if (!entry.IsExactMatch())
    return false;
  if (entry.quality_len == length)
    return true;
  // For longer table entries librime counts only the indexed syllables
  // towards quality_len. Verify the entire spelling, including the extra
  // code, against the input. A matching syllable count alone admits initials.
  if (entry.code.size() <= Code::kIndexCodeMaxLength || !dictionary_ ||
      !dictionary_->loaded() || !dictionary_->primary_table())
    return false;
  const size_t end = start + length;
  for (auto id : entry.code) {
    const auto syllable = dictionary_->primary_table()->GetSyllableById(id);
    if (syllable.empty() || syllable.size() > end - start ||
        input.compare(start, syllable.size(), syllable) != 0)
      return false;
    start += syllable.size();
  }
  return start == end;
}

// Distinguish a likely continuation, a possible extension (e.g. xian ->
// xiang), and a settled spelling. Only the frontend knows the actual key
// timestamps and can tell whether a read finished inside the typing rhythm.
RollingCommitProcessor::Boundary RollingCommitProcessor::ClassifyBoundary(
    Context* ctx) const {
  if (!dictionary_ || !dictionary_->loaded() || !dictionary_->primary_table())
    return Boundary::kOpen;
  const auto shown = ctx->composition().back().GetSelectedCandidate();
  const auto phrase = As<Phrase>(Candidate::GetGenuineCandidate(shown));
  const auto sentence = As<Sentence>(phrase);
  if (!phrase || (sentence && sentence->components().empty()))
    return Boundary::kContinue;
  const auto& code = sentence ? sentence->components().back().code
                              : phrase->code();
  string spelling;
  string last;
  for (auto id : code) {
    last = dictionary_->primary_table()->GetSyllableById(id);
    if (last.empty())
      return Boundary::kContinue;
    if (!spelling.empty())
      spelling += ' ';
    spelling += last;
  }
  if (spelling.empty())
    return Boundary::kOpen;
  int64_t stops = 0;
  int64_t continuations = 0;
  // The decision concerns the end of a spelling. All its homophones
  // provide the same evidence about whether another letter follows.
  if (user_dictionary_ && user_dictionary_->loaded()) {
    UserDictEntryIterator entries;
    user_dictionary_->LookupWords(&entries, spelling, true, 64);
    for (; !entries.exhausted(); entries.Next()) {
      const auto entry = entries.Peek();
      if (!entry || entry->commit_count <= 0)
        continue;
      if (entry->remaining_code_length)
        continuations += entry->commit_count;
      else
        stops += entry->commit_count;
    }
  }
  // A standalone character competes with every longer word beginning with
  // its syllable. Give a familiar character a chance to finish on a break.
  if (!sentence && code.size() == 1 && stops && continuations / stops < 20)
    return Boundary::kOpen;
  // A sentence has evidence beyond the last component. A common
  // continuation of that isolated word need not veto the whole sentence.
  if (!sentence && continuations > stops)
    return Boundary::kContinue;
  // An exact personal hit can still grow by a letter (youxian -> youxiang).
  if (continuations || !dictionary_->prism())
    return Boundary::kOpen;
  vector<Prism::Match> matches;
  dictionary_->prism()->ExpandSearch(last, &matches, 2);
  for (const auto& match : matches) {
    if (match.length > last.size())
      return Boundary::kOpen;
  }
  return Boundary::kComplete;
}

string RollingCommitProcessor::OfferedText(Context* ctx, string* prefix) const {
  vector<Word> words;
  if (!ReadWords(ctx, &words, true) || words.empty() ||
      offered_menu_.lock() != ctx->composition().back().menu)
    return {};
  // Prime the smallest cut that can actually be sent. Two adjacent
  // one-character words can qualify as a pair.
  const auto minimum = static_cast<size_t>(min_characters_);
  size_t characters = 0;
  string text;
  for (size_t i = 0; i < words.size(); ++i) {
    if (!words[i].full_spelling)
      return {};
    text += words[i].text;
    characters += words[i].characters;
    if (prefix && prefix->empty() && characters >= minimum &&
        characters <= 4 && i + 1 < words.size())
      *prefix = text;
  }
  return characters >= minimum ? text : string{};
}

// Whether the user has chosen this word for its spelling, clearly more often
// than anything else. Single characters have many homophones, and the context
// decides between them, so they need a long record.
bool RollingCommitProcessor::Familiar(const string& input,
                                      size_t start,
                                      const Word& word) const {
  if (!lookup_)
    return false;
  const auto use = lookup_(input.substr(start, word.end - start), word.entry,
                           input.substr(word.end));
  return use.chosen >= (word.characters == 1 ? min_single_uses_ : 1) &&
         use.others <= use.chosen / kFamiliarShare;
}

// The whole displayed text can go without the user looking at it.
bool RollingCommitProcessor::Certain(Context* ctx) const {
  vector<Word> words;
  if (!margins_ || !ReadWords(ctx, &words, true))
    return false;
  const string& input = ctx->input();
  size_t start = 0;
  vector<string> entries;
  for (const auto& word : words) {
    if (!word.full_spelling || !Familiar(input, start, word))
      return false;
    start = word.end;
    entries.push_back(word.entry);
  }
  // The last value covers the whole text and is the smallest.
  const auto margins = margins_(input, entries);
  return margins.size() == words.size() && margins.back() > min_margin_;
}

// The frontend can render the menu or keep its first choice implicit.
// The reader can decline it, and may finish after the next key supersedes it.
void RollingCommitProcessor::Request(Context* ctx) {
  if (ticket_.empty() || !requested_text_.empty() ||
      ctx->get_property("rolling_commit_request") != ticket_)
    return;
  string prefix;
  const string text = OfferedText(ctx, &prefix);
  if (!prefix.empty()) {
    // Start the reader before the word is settled. This advisory property
    // cannot commit anything, even if the next key changes the cut.
    ctx->set_property("rolling_commit_prefix", prefix);
    ctx->set_property("rolling_commit_prefix", "");
  }
  if (text.empty())
    return;
  const auto boundary = ClassifyBoundary(ctx);
  // Without an answer the frontend shows the choices when typing pauses.
  if (boundary == Boundary::kContinue || !Certain(ctx))
    return;
  requested_text_ = text;
  ctx->set_property(boundary == Boundary::kOpen ? "rolling_commit_open"
                                                : "rolling_commit_check",
                    ticket_);
}

void RollingCommitProcessor::Ready(Context* ctx, bool refined) {
  if (ticket_.empty() || requested_text_.empty() ||
      read_ != (refined ? Read::kReady : Read::kPending) ||
      ctx->get_property("rolling_commit_project") != ticket_ ||
      ctx->get_property(refined ? "rolling_commit_refined_result"
                                : "rolling_commit_result") != ticket_ ||
      (refined && (ctx->get_property("rolling_commit_open") != ticket_ ||
                   ctx->get_property("rolling_commit_refine") != ticket_)) ||
      OfferedText(ctx) != requested_text_)
    return;
  read_ = refined ? Read::kRefined : Read::kReady;
  engine_->message_sink()(refined ? "rolling_commit_refined"
                                  : "rolling_commit_ready",
                          ticket_);
}

void RollingCommitProcessor::Finish(Context* ctx) {
  if (read_ == Read::kPending || ticket_.empty() ||
      (read_ != Read::kRefined &&
       ctx->get_property("rolling_commit_refine") == ticket_) ||
      ctx->get_property("rolling_commit_finish") != ticket_)
    return;
  read_ = Read::kPending;
  WithdrawOffer();
  const string text = OfferedText(ctx);
  if (text.empty() || text != requested_text_)
    return;
  Send(ctx, text);
  ctx->Clear();
}

WordUse RollingCommitProcessor::LookUp(const string& code,
                                       const string& word,
                                       const string& suffix) const {
  WordUse use;
  SyllableGraph graph;
  Syllabifier syllabifier;
  if (syllabifier.BuildSyllableGraph(code, *dictionary_->prism(), &graph) !=
      static_cast<int>(code.size()))
    return use;
  auto found = user_dictionary_->Lookup(graph, 0);
  if (!found)
    return use;
  auto at = found->find(code.size());
  if (at == found->end())
    return use;
  for (auto& entries = at->second; !entries.exhausted(); entries.Next()) {
    const auto entry = entries.Peek();
    if (!entry)
      break;
    if (entry->commit_count <= 0)
      continue;
    if (entry->text != word) {
      use.others += entry->commit_count;
      continue;
    }
    if (entry->code.empty())
      continue;
    const auto last =
        dictionary_->primary_table()->GetSyllableById(entry->code.back());
    if (last.empty())
      continue;
    use.chosen += entry->commit_count;
    // A spelling can cross the cut by several letters (xu + an = xuan).
    if (require_history_ && use.chosen < kDominance && !use.can_extend) {
      vector<Prism::Match> matches;
      dictionary_->prism()->CommonPrefixSearch(last + suffix, &matches);
      use.can_extend = std::any_of(
          matches.begin(), matches.end(),
          [&](const auto& match) { return match.length > last.size(); });
    }
  }
  return use;
}

// Splits the displayed first candidate into the engine's words. Fails unless
// that candidate covers the whole untouched input. A single phrase can finish
// after a background read but has no prefix to send while typing on.
bool RollingCommitProcessor::ReadWords(Context* ctx,
                                       vector<Word>* words,
                                       bool whole) const {
  const string& input = ctx->input();
  if (!ctx->get_option("zh_hans") || ctx->get_option("ascii_mode") ||
      ctx->get_option("dumb") || ctx->get_option("_hide_candidate") ||
      ctx->get_option("rolling_commit_off") || !IsPlainInput(input) ||
      ctx->caret_pos() != input.size() || ctx->composition().size() != 1)
    return false;
  const Segment& segment = ctx->composition().back();
  // GetSelectedCandidate can pull a new, unseen candidate from the engine.
  if (segment.start != 0 || segment.end != input.size() ||
      segment.status >= Segment::kSelected || segment.selected_index != 0 ||
      segment.HasTag("paging") || !segment.menu ||
      !segment.menu->candidate_count() ||
      translator_->IsUserDictDisabledFor(input))
    return false;
  const auto shown = segment.GetSelectedCandidate();
  if (!shown || shown->start() != 0 || shown->end() != input.size())
    return false;
  const auto genuine = Candidate::GetGenuineCandidate(shown);
  const auto sentence = As<Sentence>(genuine);
  const string& text = shown->text();
  // Validate UTF-8 before slicing. The C commit API stops at the first NUL.
  if (text.empty() || text.find('\0') != string::npos ||
      !LastUnicodeCharacters(text, 0))
    return false;
  if (!sentence) {
    if (!whole)
      return false;
    const auto phrase = As<Phrase>(genuine);
    if (!phrase || (phrase->type() != "phrase" &&
                    phrase->type() != "user_phrase"))
      return false;
    Word word;
    word.end = input.size();
    word.characters = CountCharacters(text);
    word.full_spelling = FullySpelled(phrase->entry(), input, 0, input.size());
    word.text = text;
    word.entry = phrase->text();
    words->push_back(std::move(word));
    return true;
  }
  if (sentence->components().size() != sentence->word_lengths().size())
    return false;
  size_t end = 0;
  size_t at = 0;
  for (size_t i = 0; i < sentence->components().size(); ++i) {
    const size_t length = sentence->word_lengths()[i];
    if (!length || length > input.size() - end)
      return false;
    Word word;
    const auto& entry = sentence->components()[i];
    word.entry = entry.text;
    word.full_spelling = FullySpelled(entry, input, end, length);
    word.familiar = entry.commit_count >= min_uses_;
    word.characters = CountCharacters(word.entry);
    const size_t bytes = PrefixSize(text, at, word.characters);
    if (!word.characters || bytes == string::npos)
      return false;
    word.text = text.substr(at, bytes);
    at += bytes;
    end += length;
    word.end = end;
    words->push_back(std::move(word));
  }
  return end == input.size() && at == text.size();
}

size_t RollingCommitProcessor::CountSettled(vector<Word>& words,
                                            const string& input) const {
  size_t ahead = 0;
  for (const auto& word : words)
    ahead += word.characters;
  const size_t total = ahead;
  const auto minimum = static_cast<size_t>(min_characters_);
  size_t start = 0;
  size_t count = 0;
  vector<double> margins;
  for (auto& word : words) {
    const size_t rest = ahead - word.characters;
    // Keep a finishable suffix. Cutting two from a three-character
    // composition would otherwise strand its last character.
    if (rest < minimum)
      break;
    const bool single = word.characters == 1;
    // A longer record replaces the margin in history mode. There, single
    // characters benefit from one more character of lookahead.
    const size_t lookahead = static_cast<size_t>(characters_ahead_) *
                             (single && require_history_ ? 2 : 1);
    if (!word.full_spelling || word.rejected || word.keys < stable_keys_ ||
        rest < lookahead)
      break;
    if (!require_history_) {
      // The record of a spelling doesn't change while the user types on, but
      // each letter can make another reading of all of them more likely.
      if (!Familiar(input, start, word)) {
        word.rejected = true;
        break;
      }
      if (margins.empty() && margins_) {
        vector<string> entries;
        for (const auto& each : words)
          entries.push_back(each.entry);
        margins = margins_(input, entries);
      }
      if (margins.size() != words.size() || margins[count] <= min_margin_)
        break;
      ahead = rest;
      start = word.end;
      ++count;
      continue;
    }
    // The lookahead above always leaves at least one more word. A repeated
    // single character or a repeated full word may be a single longer phrase.
    const auto& next = words[count + 1];
    if (word.text == next.text && (single || next.full_spelling))
      break;
    const auto use = lookup_(input.substr(start, word.end - start), word.entry,
                             input.substr(word.end));
    if (use.chosen < (single ? min_single_uses_ : min_uses_) ||
        use.others > use.chosen / kDominance) {
      // A longer suffix cannot strengthen the record for this exact word.
      word.rejected = true;
      break;
    }
    // When a single competing choice would veto the word, require a clear
    // boundary and either full spelling or prior uses of the following word.
    if (use.chosen < kDominance &&
        (use.can_extend || (!next.full_spelling && !next.familiar)))
      break;
    ahead = rest;
    start = word.end;
    ++count;
  }
  return total - ahead >= minimum ? count : 0;
}

ProcessResult RollingCommitProcessor::ProcessKeyEvent(
    const KeyEvent& key_event) {
  if (!enabled_ || (require_history_ && !lookup_) || key_event.release())
    return kNoop;
  // Anything but typing on means the user is deciding.
  if (key_event.modifier() || !IsLetter(key_event.keycode())) {
    Reset();
    return kNoop;
  }
  Context* ctx = engine_->context();
  WithdrawOffer();
  expected_input_.clear();
  const auto expect_letter = [&] {
    if (ctx->caret_pos() == ctx->input().size() &&
        !ctx->get_option("rolling_commit_off") &&
        !ctx->get_option("ascii_mode") && ctx->get_option("zh_hans") &&
        !ctx->get_option("dumb") && !ctx->get_option("_hide_candidate") &&
        ctx->input().size() < kMaxInput)
      expected_input_ = ctx->input() + static_cast<char>(key_event.keycode());
  };
  vector<Word> words;
  if (!ReadWords(ctx, &words)) {
    Reset();
    expect_letter();
    return kNoop;
  }
  // This key hasn't reached the composition yet. The previous first choice
  // is still available even when the frontend has collapsed the list.
  const string input = ctx->input();
  const bool extended = input.size() == input_.size() + 1 &&
                        input.compare(0, input_.size(), input_) == 0;
  bool same = extended;
  for (size_t i = 0; i < words.size(); ++i) {
    same = same && i < words_.size() && words_[i].end == words[i].end &&
           words_[i].text == words[i].text &&
           words_[i].entry == words[i].entry &&
           words_[i].full_spelling == words[i].full_spelling;
    words[i].rejected = same && words_[i].rejected;
    words[i].keys = same ? words_[i].keys + 1 : 1;
  }
  const size_t count = CountSettled(words, input);
  if (count > 0) {
    string text;
    for (size_t i = 0; i < count; ++i)
      text += words[i].text;
    const size_t end = words[count - 1].end;
    Send(ctx, text);
    // OnUpdate resets the previous snapshot. Carry only the remaining
    // words below, just before the speller receives this key.
    ctx->set_input(input.substr(end));
    words.erase(words.begin(), words.begin() + count);
    for (auto& word : words)
      word.end -= end;
  }
  expect_letter();
  input_ = ctx->input();
  words_ = std::move(words);
  return kNoop;
}

}  // namespace rime
