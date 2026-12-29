# Advance notice for an existing first choice

This is an **offline behavioral experiment** for Simplified Chinese Luna
Pinyin. It asks a different question from [fixed-code ranking](choice-replay.md).
When a first choice is visible briefly, waiting another keystroke to act on
it can erase the opportunity. Can prior choices predict **when to check**
the menu? The experiment emits no candidate, keystroke or text. It has
no recorder, file access, persistence, model download, UI or live switch.
It never changes candidate order.

## Try a synthetic stream

Run from the plugin root with Python 3.11. The context rule and inference
use the standard library. Only offline fitting needs NumPy.

```python
from eval.choice_history import Candidate, Query
from eval.choice_cue import CueReplay

def frame(code, first, second):
    page = tuple(Candidate(w, 0, len(code), "phrase", True)
                 for w in (first, second))
    return Query(code, "去", page)

early = frame("gong", "工", "公")
short = frame("gongy", "公园", "公元")
longer = frame("gongyuan", "公园", "公元")
stream = CueReplay(context_rule=True)
stream.begin(0, 1, previous_withdrawn=False)
assert stream.consider(early) is None
assert stream.consider(short) is None
stream.finish(longer, rank=0, selected="公园", followed=False)
stream.begin(1, 1, previous_withdrawn=False)

notice = stream.consider(early)
assert notice.kind == "prepare" and stream.delivered(notice, early)
check = stream.consider(short)
assert check.kind == "check" and stream.delivered(check, short)
# In an actual replay, verify the resulting commit through the engine.
stream.finish(short, rank=0, selected="公园", followed=True)
stream.clear()
```

Run the synthetic tests with
`python3.11 -m unittest discover -s eval -p 'test_choice_cue*.py'`.
Use an environment with eval dependencies to include the numerical fit.

## Replay boundaries

- Use a new stream and an isolated Rime directory per profile and arm.
  Keep personal material, feature vectors, coefficients, detailed results
  and all diagnostic output private. Block network access. Release the
  process after use. Clearing references does not securely erase memory.
- Use increasing event numbers and opaque session ordinals. Call `begin`
  only after the preceding outcome is known. Use the actual preceding
  text after undo, bounded to 64 characters. An explicit immediate undo
  suppresses notices. A session switch or a gap discards pending feedback.
  Start fresh at a privacy boundary. Never combine profiles.
- Call `consider` with successive visible pages of the same append-only
  attempt at the caret. Feed each observed prefix at most once. Missing
  frames cannot establish an opportunity. Follow the exact word, span,
  deduplication and five-item page limits in the ranking replay. Inputs
  to the policy must exclude future letters, intended words, taps,
  corrections, later menu frames and the eventual stop position.
- Only a delivered `prepare` can lead to a `check`. Acknowledge the
  exact object and visible query through `delivered` when the driver
  confirms delivery on that frame. Never acknowledge a timeout. Keep the
  original page on every error. The caller owns the deadline and must
  discard stale responses, including replies from another session.
- At the specified offset an existing exact first word must still match
  the internal forecast. A shorter attempt or an absent or changed first
  choice at that offset gives no check. A check expires at the next
  frame. There is at most one delivered notice and check per attempt.
  Neither authorizes committing anything. If a participant in a simulation
  follows a check, model a separate explicit confirmation and require a
  verified first-word commit on that frame.
- Call `finish` with the actual emitted page and zero-based rank. Supply
  two `None` values for an unconfirmed outcome. Pass `followed` explicitly.
  A delivered check followed by the forecast word cannot become fresh
  positive support, even if the participant continued typing. Unresolved,
  conflicting or withdrawn choices after notice veto that prefix until
  six independent matching opportunities, eviction or reset. A page
  change after a delivered notice retains only this veto on a consecutive
  attempt in the same session. It supplies no positive evidence or sample.
  The same code must keep the entire visible page through completion,
  including candidate types and items outside the leading group.
  If even the notice was never acknowledged, no veto is created.

## Learning and controls

History and fitting have different inclusion rules. Only an eligible
non-retracted leading choice updates the history. For example, a resolved
selection outside the leading group after a forecast can supply a
training outcome but cannot add support to the group. Withdrawals count
against savings and are excluded from the conditional correctness fit.
Unknown, guided or invalidated outcomes supply no training rows.

A history entry for a prefix records a settled word, its code length, a
two-character context suffix and whether that word was already the exact
first choice at the specified later step **before** the actual selection.
Learn only from confirmed, unretracted leading-group choices. Keep up to
128 entries per prefix, with at most 16,384 history and 16,384 veto keys
by default. An opportunity must concern a multi-character word and a
prefix of at least two letters. Forecast the most frequent earlier
opportunity for this prefix. Ties keep the earliest surviving observation.

The explicit context rule requires a prior choice after the same preceding
character with no competing choice there. It is a control, never an
implicit fallback. The fitted method uses prefix statistics, the visible
first group, recent choices, preceding-character matches and how many
letters remained on **past** opportunities. No fitted model ships here.

For a fit, use `CueReplay(lead=1)` or `CueReplay(lead=2)` with neither
model nor context rule. Collection mode never signals. Concatenate only
the numeric examples returned by `begin` strictly inside the training
interval. An actual final page passed only to `finish` establishes
visibility for earlier examples at that exact horizon. It cannot issue a
signal or be counted as a shorter opportunity. Use `consider` before
`finish` to test whether a signal could be delivered on the final frame.
Close the interval without trying to label the last open feedback window. A separate, identically ordered replay can warm the
history from the earlier prefix and evaluate later decisions.

```python
from eval.choice_cue_model import fit

def build(training_rows, cut, lead=1):
    model = fit(training_rows, before_event=cut, lead=lead)
    return CueReplay(lead=lead, model=model)
```

The event number and the next event that releases feedback must both
precede the cut. Use one consistent lead, profile and event numbering.
The driver must enforce provenance and chronological isolation. The
coefficient object cannot verify a supplied dataset or detect reused
evaluation outcomes. Handle a failed fit by withholding notices.

Three regularized logistic fits screen for saving at least one letter,
saving at least two and choosing correctly conditional on availability.
Withdrawals count against savings. The third fit uses only visible,
unwithdrawn observations. L2 strength is 4 with a free intercept.
Both savings scores must exceed 0.5 and the conditional accuracy score
must exceed 0.95. These thresholds are descriptive model settings,
not measured probabilities or product acceptance criteria.

## Count the cost

Compare native Rime and the current configuration independently. Include
a no-notice control, reactive checks, both lead times, partial attention,
frozen and rolling support. Measure every delivered notice, expiry and
check. Do not use the answer to decide whether to follow a check. Re-run
the actual engine after a shorter confirmation or repair. Count the
mistaken prefix, submission, deletion, retyping and any additional paging.
Report lost confirmations separately and give them no savings credit.

Report net keys alongside sensitivity to a cost per notice and per check.
A missed reaction can negate the entire saving. Report fixed-code hit
rate separately from outcomes after an earlier stop. Neither simulated
keypress savings nor calibrated latency proves a change in real typing
speed. A later, independent, explicitly authorized evaluation would be
needed to assess the human interaction.
