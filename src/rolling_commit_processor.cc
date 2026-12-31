//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include "rolling_commit_processor.h"

#include <algorithm>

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
#include <rime/gear/translator_commons.h>
#include <rime/key_event.h>
#include <rime/menu.h>
#include <rime/schema.h>
#include <rime/ticket.h>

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
constexpr size_t kMaxInput = 100;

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
  config->GetInt(name_space_ + "/stable_keys", &stable_keys_);
  config->GetInt(name_space_ + "/characters_ahead", &characters_ahead_);
  config->GetInt(name_space_ + "/min_uses", &min_uses_);
  config->GetInt(name_space_ + "/min_single_uses", &min_single_uses_);
  stable_keys_ = std::max(stable_keys_, 1);
  characters_ahead_ = std::max(characters_ahead_, 1);
  min_uses_ = std::max(min_uses_, 1);
  min_single_uses_ = std::max(min_single_uses_, min_uses_);
  Ticket source(ticket.engine, "translator");
  source.schema = ticket.schema;
  translator_ = std::make_unique<TranslatorOptions>(source);
  // The mouse and the host can edit, cancel or retarget between key events.
  auto* ctx = engine_->context();
  connections_.push_back(ctx->update_notifier().connect([this](Context* c) {
    if (c->input().empty() || c->caret_pos() != c->input().size())
      Reset();
  }));
  connections_.push_back(ctx->option_update_notifier().connect(
      [this](Context*, const string&) { Reset(); }));
  connections_.push_back(ctx->property_update_notifier().connect(
      [this](Context*, const string& name) {
        if (name == "client_app")
          Reset();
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
  }
}

RollingCommitProcessor::~RollingCommitProcessor() {
  for (auto& connection : connections_)
    connection.disconnect();
}

void RollingCommitProcessor::Reset() {
  input_.clear();
  words_.clear();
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
    if (use.chosen < kDominance && !use.can_extend) {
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
// that candidate is an untouched sentence for the whole plain input.
bool RollingCommitProcessor::ReadWords(Context* ctx,
                                       vector<Word>* words) const {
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
  const auto sentence =
      As<Sentence>(Candidate::GetGenuineCandidate(shown));
  if (!sentence ||
      sentence->components().size() != sentence->word_lengths().size())
    return false;
  const string& text = shown->text();
  // Validate UTF-8 before slicing. The C commit API stops at the first NUL.
  if (text.find('\0') != string::npos || !LastUnicodeCharacters(text, 0))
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
    // librime counts the input bytes covered by normal spellings.
    word.full_spelling = entry.IsExactMatch() && entry.quality_len == length;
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
  size_t start = 0;
  size_t count = 0;
  for (auto& word : words) {
    ahead -= word.characters;
    // A single character is far more often the wrong one, so it needs a longer
    // record and twice the text after it.
    const bool single = word.characters == 1;
    if (!word.full_spelling || word.rejected || word.keys < stable_keys_ ||
        ahead < static_cast<size_t>(characters_ahead_) * (single ? 2 : 1))
      break;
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
    start = word.end;
    ++count;
  }
  return count;
}

ProcessResult RollingCommitProcessor::ProcessKeyEvent(
    const KeyEvent& key_event) {
  if (!enabled_ || !lookup_ || key_event.release())
    return kNoop;
  // Anything but typing on means the user is deciding.
  if (key_event.modifier() || !IsLetter(key_event.keycode())) {
    Reset();
    return kNoop;
  }
  Context* ctx = engine_->context();
  vector<Word> words;
  if (!ReadWords(ctx, &words)) {
    Reset();
    return kNoop;
  }
  // This key hasn't reached the composition yet, so what it holds is what the
  // user saw when deciding to type on.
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
    // Straight to the client: no commit notification, so neither the user
    // dictionary nor the choice records take this for the user's own choice.
    // The property tells selective_choice what now precedes the composition.
    ctx->set_property("rolling_commit", text);
    engine_->CommitText(text);
    ctx->set_property("rolling_commit", "");
    ctx->set_input(input.substr(end));
    words.erase(words.begin(), words.begin() + count);
    for (auto& word : words)
      word.end -= end;
  }
  input_ = ctx->input();
  words_ = std::move(words);
  return kNoop;
}

}  // namespace rime
