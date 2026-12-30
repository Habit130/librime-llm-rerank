# Selective first-choice replay

This offline experiment asks whether a **single** first-page promotion helps a
Simplified Chinese Luna Pinyin input problem. It has no event source, recorder,
automatic commitment, UI, daemon, deployment switch or default model. It does
not change the existing whole-window policy, scoring protocol or production
eligibility rules.

The separate [advance cue experiment](choice-cues.md) evaluates whether
prior choices can predict when to check an upcoming first choice without
reordering the page.

The [contextual policy](choice-context.md) evaluates stopping and selective
promotion with a ready-only context signal, a bounded history and an
optional local fit. It uses the same leading-word scope.

## Synthetic check

From the plugin root with Python 3.11, run
`python3.11 -m unittest discover -s eval -p 'test_choice*.py'`.
The tests include an incremental replay with distinct native and current
baselines. This example needs only the standard library.

```python
from eval.choice_history import Candidate
from eval.choice_metrics import Outcome, paired_metrics
from eval.choice_stream import ChoiceStream

page = tuple(Candidate(w, 0, 8, "phrase", True) for w in ("公园", "公元"))
stream = ChoiceStream(lambda context, words: (0., 0.))
rows = []
for event, (native, current) in enumerate([(0, 1), (1, 1), (1, 0)]):
    stream.begin(1, "时间是", previous_withdrawn=False)
    move = stream.consider("gongyuan", page).winner
    # Only the evaluator uses the observed target ranks.
    row = Outcome.from_move(event, 1, native, current, move)
    rows.append(row)
    emitted = list(page)
    emitted.insert(0, emitted.pop(move))
    stream.finish("gongyuan", tuple(emitted), rank=row.proposed,
                  selected=emitted[row.proposed].text)
result = paired_metrics(rows)
assert result["changed"] == 2
assert result["vs_current"]["fixed"] == result["vs_current"]["harmed"] == 1
assert result["vs_current"]["gain_95_pp"] is None  # one session
stream.clear()
```

## Replay contract

- Use only authorized, time-ordered problems in a private, network-isolated
  process. Keep all inputs, model outputs, learned state and detailed traces
  out of Git, diagnostics and PRs. The scorer sees private text. Use an
  isolated temporary Rime directory for each arm. Start without a current
  user dictionary or any later learned state.
- Feed native Rime, the current configuration and the proposal the same
  typed prefixes, preceding context and observed intentions. Materialize the
  actual first page after simplification and deduplication. Never reconstruct
  the menu from the selected group, add a missing target, use the eventual
  code to score a prefix, or supply a later correction as the label.
- Open one attempt with an opaque nonnegative session ordinal and the
  preceding text **after** any undo. Set `previous_withdrawn` only for an
  explicit withdrawal of the immediately previous commitment. The driver
  must know that outcome before starting the next attempt. For ambiguous
  timing or overlapping attempts, exclude their feedback or clear the
  stream. Never resolve a pending attempt with a future observation.
  Only when replaying a known append-only source such as the plugin's
  commit history, pass `append_only_context=True`. In that mode a suffix
  is removed once if the complete available snapshot matches the previous
  raw context plus the same-session withdrawn commitment, capped at 64
  characters. Suffix equality alone cannot establish this provenance.
- Call `consider` for each available first page, in typing order. Its scope
  is append-only lowercase ASCII code at the caret, page size five,
  `luna_pinyin` with `zh_hans` enabled. Supply the genuine translator
  type, exact-match flag, visible text and byte span of every entry. Outside
  this scope retain the original order. A partial competition snapshot
  remains partial even when its visible page is usable for this experiment.
- A positive index moves that existing item to the front, preserving every
  other relative order. A zero index preserves all entries. Only the
  contiguous leading group of exact full-code words is eligible. A hint
  identifies an already-first word once per attempt. It never adds text.
- Call `finish` with the *emitted* first page, the actual zero-based global
  rank and committed text. For unconfirmed or unreachable choices pass
  `rank=None, selected=None`. Only settled leading-group choices train
  the history. Never train on a retracted choice. A previous unresolved
  cue can suppress further cues for that prefix.
- Reuse a stream only within the same authorized profile. `clear()` drops
  references to the pending attempt and all learned entries. It does not
  securely erase Python memory or clear an external scorer. End the isolated
  process after use. No history is saved by these modules.

## Decision and cost

The history bounds each table to 16,384 keys and each sequence to 128
observations. It stores word choices, code prefixes, single preceding
characters and capped counts. A prefix consistently extended on at least
two earlier occasions normally keeps its original order. The same applies
when the most recent choice supports the incumbent and the history is
unanimous or has fewer than six examples. A hint additionally needs a
multi-character incumbent, a prefix of at least three letters, six longer
examples, no disagreement and support after the same preceding character.

For eligible conflicts, the score is the sum of the following terms.

- Negative zero-based position in the original menu.
- Long-term and recent support for this exact code, respectively
  `0.65 log(0.5 + count)` with decay 0.97 and `0.5 log(1 + count)` with
  decay 0.5, per observation of the code.
- `0.5 log(1 + count)` after the previous character and
  `0.25 log(1 + count)` across codes.
- Contextual evidence scaled by 0.35 for familiar codes and by 0.5 for
  new codes or a direct retry. Only a same-session same-code retry gives
  the explicitly withdrawn word a penalty of 3.

A challenger must beat every other item by more than 0.25. Invalid scores,
exceptions and uncertain wins leave the page intact. The scorer is a
synchronous offline callback. The caller must bound the whole request in a
separate process, discard stale replies and keep the original page on
failure. A single ranked observation cannot establish responsiveness.

## Optional local model

`KeystrokeModel(directory, "8M")` can replace the synthetic callback.
Use a directory containing `lm_step.ort`, `vocab.json` and `model.json`
from the pinned [8M revision](https://huggingface.co/msime/pinyin-ime-keystroke-reranker-8M/tree/ea91fcbc94ab8d801faab250ee02d78ed0de5b77)
or, with `"25M"`, the [25M revision](https://huggingface.co/msime/pinyin-ime-keystroke-reranker-25M/tree/9ce963999bd40ebede9f73f7e39a200e8d50f25e).
Retain the respective upstream license and notices. This repository
distributes no model. The loader checks the bytes before parsing or
inference. No automatic download or model-provided Python is used.
An isolated environment with NumPy 2.2.6 and ONNX Runtime 1.32.0 was used
for the optional CPU path. Block outbound traffic before importing the
runtime, including during startup. Leave the menu unchanged if model setup
fails.

The scorer uses at most 24 preceding characters. It subtracts one quarter
of the corresponding empty-context scores to reduce double counting of
frequency. Each request uses fresh state and a shared candidate prefix tree.
Sibling paths are mutually masked. The same set of words is always
encoded in sorted order and the results are mapped back to menu order.
Quantized single-word calls can still differ from joint scoring. Unknown
candidate characters keep the entire group unchanged. Runtime or model changes require
remeasurement, including inference on synthetic probes.

## Reading a result

Fix the data cut, model identity, history initialization, ablations and
decision rule before evaluating a later interval. Retain missing targets in
the denominator. Report complete and truncated observations separately.
Use paired event IDs and whole-session percentile bootstrap intervals,
with sensitivity checks clustered by day and by code. History-only,
model-only, frozen-history and no-undo controls help distinguish gains
from learning and from menu reconstruction.

`Outcome` only accepts changes possible through one stable first-page
promotion on the current five-item menu. A missing current target stays
missing. The native baseline can differ independently.

Separate corrections of an incorrect first choice, losses of a correct
first choice, and changes that still miss. Report both harm per change
and harm per event. Count non-default selections and page transitions on
reachable menus. A number key may take as many keypresses as space.
Early acceptance is a behavioral scenario. Verify the actual committed
text through the engine and report its assumptions separately. Measure
all keys, model-using keys, abstentions, failures, and tail latency.
Observations of selections under an older display policy are biased and
cannot establish prospective typing speed or live product acceptance.
