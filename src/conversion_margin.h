//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_CONVERSION_MARGIN_H_
#define RIME_CONVERSION_MARGIN_H_

#include <rime/common.h>

namespace rime {

class Dictionary;
class Grammar;
class UserDictionary;

// Weighs a displayed conversion against every other reading of the same
// letters: other homophones, other word boundaries and other syllable splits.
// It uses the engine's own dictionaries and grammar, with one word of context.
// What the letters could become with more typing is for the caller to cover.
// See docs/rolling-commit.md.
class ConversionMargin {
 public:
  ConversionMargin(Dictionary* dictionary,
                   UserDictionary* user_dictionary,
                   Grammar* grammar)
      : dictionary_(dictionary),
        user_dictionary_(user_dictionary),
        grammar_(grammar) {}

  // For each of `words`, as the dictionary writes them: the log odds that the
  // text up to the end of that word is right. It never grows along the line.
  // Empty when the input has no complete reading.
  vector<double> Measure(const string& input,
                         const vector<string>& words) const;

 private:
  Dictionary* dictionary_;
  UserDictionary* user_dictionary_;
  Grammar* grammar_;
};

}  // namespace rime

#endif  // RIME_CONVERSION_MARGIN_H_
