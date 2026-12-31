"""Offline selective ranking with context that was already ready on this frame.

All outputs are proposals. The engine owns the deadline and verifies that the
proposed stable move is legal, complete and still current before emission.
"""

from dataclasses import dataclass
from math import isfinite, log

if __package__:
    from .choice_context_features import ContextHistory, Frame, _valid
    from .choice_policy import Decision, UnsupportedCandidates, decide
else:
    from choice_context_features import ContextHistory, Frame, _valid
    from choice_policy import Decision, UnsupportedCandidates, decide


STOP_NAMES = tuple(
    "intercept letters word per extra common single short long vowel tail open "
    "vowel_end pairing novel stopped never chosen extended earlier covered "
    "support past_share overall any_past other_past pool flat same_word kept "
    "share lengthened prev_one duplicate custom quality ratio delta letters_v loss".split())
RANK_NAMES = tuple(
    "after1 after2 after3 char code_repeat collocation confirmed continued "
    "dist echo explicit first global_recent last length mass position prior "
    "prior_wrong quality rare recency recent source system thin undone unknown".split())


@dataclass(frozen=True, repr=False)
class ContextModel:
    """In-memory coefficients with an exclusive upper bound on training data."""

    before_event: int
    stopping: tuple
    ranking: tuple

    def __post_init__(self):
        if (type(self.before_event) is not int or self.before_event < 0
                or not _valid(self.stopping, len(STOP_NAMES), 1e6)
                or not _valid(self.ranking, len(RANK_NAMES), 1e6)):
            raise ValueError("Invalid contextual model")


@dataclass(frozen=True, repr=False)
class Ready:
    """Bound to this exact frame, values in leading-word order."""

    frame: Frame
    values: tuple


@dataclass(frozen=True, repr=False)
class Pending:
    """Only for a healthy worker. Missing, failed or stale work is not pending."""

    frame: Frame


def _pair(value, n):
    if (type(value) is not tuple or len(value) != 2
            or not all(_valid(row, n, 1000.) for row in value)):
        raise ValueError("Invalid local scores")
    return value


def _columns(row, names):
    if row.keys() != set(names):
        raise ValueError("Unexpected feature layout")
    return tuple(float(row[k]) for k in names)


def _design(rows, pair):
    source, prior = _pair(pair, len(rows))
    return tuple(_columns(dict(row, source=max(-16., min(0., c)),
                               prior=max(-20., min(0., p))), RANK_NAMES)
                 for row, c, p in zip(rows, source, prior, strict=True))


def _dot(x, y):
    return sum(a * b for a, b in zip(x, y, strict=True))


def _eligible(frame, words):
    return (len(words) >= 2 and frame.query.context()
            and any(c in "aeiouv" for c in frame.query.code))


def propose(frame: Frame, history: ContextHistory, model: ContextModel,
            background, scorer, *, margin=2.5, single_context_weight=.5) -> Decision:
    """Propose at most one promotion, with no waiting for background work.

    scorer(context, words) returns a tuple of contextual and empty-context
    log-score tuples. The two supported ordinary margins define a conservative
    arm and a less restrictive comparison. A first candidate of one character
    can use a slightly higher background weight, except during an explicit
    retry. No target is an input.
    """
    called = False
    try:
        if (not isinstance(history, ContextHistory) or not isinstance(model, ContextModel)
                or type(margin) is not float or margin not in (1.5, 2.5)
                or type(single_context_weight) is not float or single_context_weight not in (.5, .6)):
            return Decision(reason="invalid_input")
        words = history.validate(frame)
        if frame.event < model.before_event or not _eligible(frame, words):
            return Decision(reason="ineligible")
        if type(background) not in (Ready, Pending) or background.frame is not frame:
            return Decision(reason="unavailable")
        query = frame.query
        retry = bool(query.undone and query.undone[0] == query.code)
        if type(background) is Pending:
            if not retry:
                return Decision(reason="pending")

            def local(context, options):
                conditional, prior = _pair(scorer(context, options), len(options))
                return tuple(a - .25 * b for a, b in zip(conditional, prior, strict=True))

            result = decide(query, history._choices, local)
            if result.winner:
                return Decision(result.winner, "retry", result.scored)
            return result

        if not _valid(background.values, len(words), 1000.):
            return Decision(reason="invalid_scores")
        if not retry:
            stop = _columns(history.stopping_features(frame), STOP_NAMES)
            if _dot(model.stopping, stop) <= log(.1 / .9):
                return Decision(reason="keep_typing")
            if history._choices.continued(query.code):
                return Decision(reason="continuation")
        if history._choices.early_hint(query):
            return Decision(reason="hint")

        rows = history.ranking_features(frame)
        zeros = (0.,) * len(words)
        base = _design(rows, (zeros, zeros))
        weight = single_context_weight if len(words[0]) == 1 and not retry else .5
        scores = [_dot(model.ranking, row) + weight * value
                  for row, value in zip(base, background.values, strict=True)]
        if not retry and max(scores[1:]) - scores[0] <= -.25:
            return Decision(reason="original")
        called = True
        pair = scorer(query.context(), words)
        design = _design(rows, pair)
        for name in ("source", "prior"):
            col = RANK_NAMES.index(name)
            for i, row in enumerate(design):
                scores[i] += model.ranking[col] * row[col]
        if not all(isfinite(x) for x in scores):
            return Decision(reason="invalid_scores", scored=True)
        first, runner = sorted(range(len(words)), key=scores.__getitem__, reverse=True)[:2]
        if not first:
            return Decision(reason="original", scored=True)
        if scores[first] - scores[runner] <= (.25 if retry else margin):
            return Decision(reason="uncertain", scored=True)
        return Decision(first, "retry" if retry else "promoted", True)
    except UnsupportedCandidates:
        return Decision(reason="unsupported_vocabulary")
    except Exception:
        # Neither exception messages nor partial scores leave the evaluation.
        return Decision(reason="scoring_error" if called else "invalid_input", scored=called)
