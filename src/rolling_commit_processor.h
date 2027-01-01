//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_ROLLING_COMMIT_PROCESSOR_H_
#define RIME_ROLLING_COMMIT_PROCESSOR_H_

#include <cstdint>
#include <memory>

#include <rime/common.h>
#include <rime/processor.h>

namespace rime {

class Context;
class ConversionMargin;
class Dictionary;
struct DictEntry;
class Grammar;
class Menu;
class TranslatorOptions;
class UserDictionary;

// How often the user has chosen a word for a code, and anything else for it.
struct WordUse {
  int64_t chosen = 0;
  int64_t others = 0;
  bool can_extend = false;
};

// Commits the settled leading words of a long composition while the user types
// on, and leaves the rest composing. Off by default. Text in the client cannot
// be taken back, so a word goes only when other readings of the same letters are
// much less likely and the user has chosen it before. A word it isn't sure about
// stops it, and it teaches nothing: only the user's own confirmations count.
// See docs/rolling-commit.md.
class RollingCommitProcessor : public Processor {
 public:
  using UseLookup = function<WordUse(const string& code,
                                     const string& word,
                                     const string& suffix)>;
  using MarginLookup =
      function<vector<double>(const string& input,
                              const vector<string>& words)>;

  explicit RollingCommitProcessor(const Ticket& ticket);
  ~RollingCommitProcessor() override;

  ProcessResult ProcessKeyEvent(const KeyEvent& key_event) override;

  bool active() const { return enabled_; }
  void set_lookup(UseLookup lookup) { lookup_ = std::move(lookup); }
  void set_margins(MarginLookup margins) { margins_ = std::move(margins); }

 private:
  struct Word {
    size_t end = 0;  // In the input.
    size_t characters = 0;
    int keys = 0;  // Consecutive keys that left everything up to here alone.
    bool full_spelling = false;
    bool familiar = false;
    bool rejected = false;
    string text;   // As displayed.
    string entry;  // As in the dictionary.
  };

  bool ReadWords(Context* ctx, vector<Word>* words, bool whole = false) const;
  bool FullySpelled(const DictEntry& entry,
                    const string& input,
                    size_t start,
                    size_t length) const;
  string OfferedText(Context* ctx, string* prefix = nullptr) const;
  enum class Boundary { kContinue, kOpen, kComplete };
  Boundary ClassifyBoundary(Context* ctx) const;
  bool Familiar(const string& input, size_t start, const Word& word) const;
  bool Certain(Context* ctx) const;
  void Request(Context* ctx);
  void Ready(Context* ctx, bool refined);
  void OnUpdate(Context* ctx);
  void Finish(Context* ctx);
  void Send(Context* ctx, const string& text);
  size_t CountSettled(vector<Word>& words, const string& input) const;
  WordUse LookUp(const string& code,
                 const string& word,
                 const string& suffix) const;
  void WithdrawOffer();
  void Reset();

  bool enabled_ = false;
  bool require_history_ = false;
  int min_characters_ = 2;
  int stable_keys_ = 2;
  int characters_ahead_ = 2;
  double min_margin_ = 3;
  bool finish_word_ = true;
  string expected_input_;
  string ticket_;
  string requested_text_;
  enum class Read { kPending, kReady, kRefined };
  Read read_ = Read::kPending;
  std::weak_ptr<Menu> offered_menu_;
  int min_uses_ = 3;
  int min_single_uses_ = 50;
  string input_;
  vector<Word> words_;
  UseLookup lookup_;
  MarginLookup margins_;
  vector<connection> connections_;
  the<TranslatorOptions> translator_;
  the<Dictionary> dictionary_;
  the<UserDictionary> user_dictionary_;
  the<Grammar> grammar_;
  the<ConversionMargin> margin_;
};

}  // namespace rime

#endif  // RIME_ROLLING_COMMIT_PROCESSOR_H_
