# Context and selective first-choice proposals

This offline experiment asks two questions at each eligible Luna Pinyin
frame. Is a choice likely *now*? Is it worth changing the first word? A
binary logistic model screens for continued typing. A conditional logit
model compares already available words within the leading group. Both are
local, in-memory models. There is no input source, background service,
serialized profile, UI action or change to production policy here.

## One frame

The standard-library example below deliberately uses artificial coefficients
and scores. It exercises a decision only. No accuracy claim follows.

```python
from eval.choice_history import Candidate, Query
from eval.choice_context import (
    ContextHistory, ContextModel, Frame, RANK_NAMES, Ready, STOP_NAMES, propose,
)

history = ContextHistory()
page = tuple(Candidate(w, 0, 8, "phrase", True) for w in ("公元", "公园"))
query = Query("gongyuan", "周末去", page)
request = Frame(12, query, (1., .95))
model = ContextModel(10, (0.,) * len(STOP_NAMES), (0.,) * len(RANK_NAMES))
context = Ready(request, (0., 6.))
local = lambda preceding, words: ((-4., -.3), (-3., -2.))
assert propose(request, history, model, context, local).winner == 1
```

From the plugin root, run
`python3.11 -m unittest discover -s eval -p 'test_choice*.py'` with NumPy to
include the fitting tests. Only fitting requires NumPy.

## Replay protocol

1. Start a separate history and engine per profile and arm. Number attempts
   monotonically. Use the raw candidate order before applying this policy.
   Pass only same-session preceding text after any undo. Bound it to 64
   characters. Only explicit immediate withdrawals can populate the undo
   pair. Never send host document text, future letters, a target, final
   length, later rank or subsequent correction into a frame.
2. At a privacy boundary discard the model, clear the history and release
   every reference, including cached context. These operations are not
   secure memory erasure. Keep text, history, training rows, coefficients,
   logits and traces inside the authorized offline environment. Disable
   networking and do not log exceptions from data processing.
3. Call `history.observe(event, original_query, original_rank, selected)`
   once for an independently confirmed, settled and eligible selection.
   Supply a zero-based rank in the **original** leading group. If there was
   a move, first check actual delivered order and map the chosen word back.
   Skip withdrawals, guided acceptances, unresolved attempts, session
   discontinuities with unknown feedback, multiple segments and words
   outside this group. Filtering and resolution are caller responsibilities.
   Never update from the current label before scoring. The history rejects
   duplicate and out-of-order observations. It accepts queries only after
   its last observation.
4. Use a fresh `Frame` for each at-caret, first-page prefix. Qualities are
   Rime candidate qualities, in the exact order of `query.leading_words()`.
   Keep the system or personal source type. Pass the preceding eligible
   frame of the same event only for a one-letter extension. Otherwise pass
   no previous frame. Reuse no frame across a session or correction. The
   caller supplies valid immutable inputs and serializes access.
5. If a separately verified background computation has finished, project its
   context onto the current ordered words. Check profile, model, session,
   attempt, job identity, context and word order before constructing
   `Ready(frame, values)`. One possible adapter starts a context-only job
   on the first eligible prefix. On subsequent frames it uses first-token
   logits relative to the first word with a length penalty for additional
   tokens. Tokenization, the penalty and model identity belong to the
   experiment recipe. Never issue a completion using a future candidate
   list. No background model is bundled.
6. A verified healthy job that is still running can yield `Pending(frame)`.
   Only an immediate same-code retry can then take the original local
   [choice policy](choice-replay.md) path. Pass `None` for a failed worker,
   stale context, invalid binding, unsupported request or missing service.
   An answer bound to another frame is rejected even when its contents
   look identical. No late reply can update a displayed page.
7. The immediate scorer receives the bounded context and the ordered words.
   It must return two aligned finite tuples of log scores, conditional and
   empty-context. Cache only within a verified request or under a complete
   input and model identity. The model uses separate clipped terms. A
   vocabulary miss or exception preserves order. Keep the scorer inside a
   bounded local process. A vocabulary rejection before inference has
   `scored=False` in both paths. Report scorer attempts, rejected vocabulary
   and completed inference separately. This synchronous evaluator implements no clock,
   job management or cancellation. Never call it on a UI thread.
8. Treat the output as a proposal to move one word to the front, preserving
   the relative order of every other item. Before any simulated delivery
   require a still-current frame, healthy worker, time left in the original
   budget, complete target group and exact admissibility of that one
   permutation. If any check fails retain **the entire original order**.
   The leading-page calculation cannot establish any of those conditions
   by itself. It does not replace v2 plan validation or permit partial
   group scoring on a device.

## Fit and decisions

Use a strictly earlier bounded prefix. Let `before_event` be the first
excluded attempt. Take features only from past settled choices. Advance
the original histories in order. For each usable training frame call
`eval.choice_context_fit.observation(frame, history, settled_by=...,
ended=...)` on its pre-decision history, then add the verified original
`target` rank and `pair` of log-score tuples as arguments only for a
terminal choice within the leading group. Continued typing is a negative
example for the stopping model. A terminal frame lacking a rank label
still teaches stopping. Exclude ambiguous and withdrawn training attempts.
Use a later event index at which resolution is known, strictly before the
cut. Omit unresolved tail attempts, including the last pending one.

`eval.choice_context_fit.fit(rows, before_event=...)` checks chronological
ordering, resolved boundaries and dimensions. It optimizes summed
negative log likelihood. The stopping model has L2 strength 10 with an
unpenalized intercept. The choice model has L2 strength 3 and normalizes
over exactly the observed leading group. Its design includes Rime order,
relative quality, recent and decayed counts, context suffixes, past
non-first selections, confirmed reversals, continuation, undo and
conditional versus empty-context model evidence. The optional background
logits never enter these fits. Fit any personal background adapter only on
the earlier prefix and keep its training and validation independent.

The policy retains order on missing evidence, exclusive continuation
history or a supported hint for the original first choice. For ordinary
attempts it screens stopping scores at the log odds of 0.10. If the best
challenger trails the original by at least .25 after adding half of the
background score, it skips immediate scoring. The optional
`single_context_weight=.6` comparison raises that coefficient from .5 to
.6 when the original first word has one character. It applies to the
whole relative background score, including its token penalty, and leaves
the coefficient at .5 for retries and longer first words. After both immediate terms
the winner must beat **every** alternative by more than 2.5. Pass
`margin=1.5` for the less restrictive comparison. An explicit immediate
same-code retry bypasses the stopping, continuation and preliminary
screens and uses a final margin of .25 with ready evidence. These are
experimental settings, without a calibrated error guarantee.

Compare chronologically against both unchanged native and current ordering.
Report fixed-spelling corrections, harms, still-wrong moves, page exits,
intermediate changes, availability, actual confirmations, full key counts
and latency with all timeouts. Identify retries from the frame's same-code
withdrawal, including every retained order. Both successful retry paths
return `reason="retry"`. A digit becoming a space does not save a
key. Show retries and ordinary decisions separately. Check original menu
agreement and recorded completeness. Use the same arms with frozen
history, no personal adapter and unmodified input. Keep historical
development comparisons separate from prospective evaluation.
