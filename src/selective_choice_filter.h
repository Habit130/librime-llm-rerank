//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_SELECTIVE_CHOICE_FILTER_H_
#define RIME_SELECTIVE_CHOICE_FILTER_H_

#include <functional>
#include <memory>

#include <rime/common.h>
#include <rime/filter.h>

#include "selective_choice_scorer.h"

namespace rime {

class Context;
struct SelectiveChoiceState;

// Moves at most one of candidates 2-5 to the front when a local scorer is
// confident that the preceding text calls for it. Off by default. Anything
// unexpected keeps the engine's order. See docs/selective-choice.md.
class SelectiveChoiceFilter : public Filter {
 public:
  using SessionClock = function<SelectiveChoiceScorer::Clock::time_point()>;
  explicit SelectiveChoiceFilter(
      const Ticket& ticket,
      SessionClock now = SelectiveChoiceScorer::Clock::now);
  ~SelectiveChoiceFilter() override;

  an<Translation> Apply(an<Translation> translation,
                        CandidateList* candidates) override;

  bool active() const { return state_ != nullptr; }
  void set_scorer(std::shared_ptr<SelectiveChoiceScorer> scorer) {
    scorer_ = std::move(scorer);
  }

 private:
  void Project(Context* context, const string& property);
  // Weakly held by translations, which can outlive the filter.
  std::shared_ptr<SelectiveChoiceState> state_;
  std::shared_ptr<SelectiveChoiceScorer> scorer_;
  string runtime_;
  vector<connection> connections_;
};

}  // namespace rime

#endif  // RIME_SELECTIVE_CHOICE_FILTER_H_
