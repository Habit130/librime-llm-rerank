"""Selective, offline promotion of a single existing Luna Pinyin word."""

from dataclasses import dataclass
from math import isfinite, log, log1p
from typing import Callable, Sequence, Tuple

if __package__:
    from .choice_history import ChoiceHistory, Query
else:
    from choice_history import ChoiceHistory, Query


@dataclass(frozen=True)
class Decision:
    """Only the index is needed to apply a stable move. Zero means identity."""

    winner: int = 0
    reason: str = "ineligible"
    scored: bool = False


class UnsupportedCandidates(ValueError):
    """A scorer cannot distinguish every word in this group."""


Scorer = Callable[[str, Tuple[str, ...]], Sequence[float]]


def _support(choices, decay):
    support = {}
    mass = 1.
    for word in reversed(choices):
        support[word] = support.get(word, 0.) + mass
        mass *= decay
    return support


def _scores(query, words, history, scorer):
    preceding = query.context()
    retry = None
    if query.undone is not None and query.undone[0] == query.code:
        retry = query.undone[1]

    choices = history.choices(query.code)
    if retry is None:
        if history.continued(query.code):
            return Decision(reason="continuation")
        if choices and choices[-1] == words[0]:
            if len(set(choices)) == 1 or len(choices) < 6:
                return Decision(reason="consistent")
    if not preceding:
        return Decision(reason="no_context")

    long_term = _support(choices, .97)
    recent = _support(choices, .5)
    after = history.following(preceding[-1])
    scale = .35 if choices and retry is None else .5

    def preference(word):
        return (.65 * log(.5 + long_term.get(word, 0.))
                + .5 * log1p(recent.get(word, 0.))
                + .5 * log1p(after.count(word))
                + .25 * log1p(history.frequency(word)))

    try:
        values = scorer(preceding, words)
        if (not isinstance(values, Sequence) or len(values) != len(words)
                or any(type(v) not in (float, int) or not isfinite(v) or abs(v) > 1000
                       for v in values)):
            return Decision(reason="invalid_scores", scored=True)
        # A margin over both the incumbent and the next best alternative
        # avoids arbitrary moves when two challengers are near-tied.
        scores = [scale * value - index + preference(word)
                  - 3. * (retry == word)
                  for index, (word, value) in enumerate(zip(words, values))]
        first, second = sorted(range(len(words)), key=scores.__getitem__, reverse=True)[:2]
        if first == 0:
            return Decision(reason="original", scored=True)
        if scores[first] - scores[second] <= .25:
            return Decision(reason="uncertain", scored=True)
        return Decision(first, "promoted", True)
    except UnsupportedCandidates:
        return Decision(reason="unsupported_vocabulary")
    except Exception:
        # Exceptions may contain input text. Never put them in the result.
        return Decision(reason="scoring_error", scored=True)


def decide(query: Query, history: ChoiceHistory, scorer: Scorer) -> Decision:
    """Read one query. The target and any later corrections are not inputs.

    The scorer returns contextual evidence in input order, before scaling.
    The caller owns process isolation, model identity and the wall-clock limit.
    This function is synchronous and must not run on an input method's UI path.
    """
    try:
        words = query.leading_words()
        if len(words) < 2 or not any(ch in "aeiouv" for ch in query.code):
            return Decision()
        if history.early_hint(query):
            return Decision(reason="hint")
        return _scores(query, words, history, scorer)
    except Exception:
        return Decision(reason="invalid_input")
