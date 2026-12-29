"""Optional NumPy fit of two local models from chronological resolved frames."""

from dataclasses import dataclass
from math import isfinite
from typing import Optional

if __package__:
    from .choice_context import (ContextModel, RANK_NAMES, STOP_NAMES, _columns,
                                 _design, _eligible)
    from .choice_context_features import _valid
    from .choice_history import MAX_CODE, PAGE_SIZE
else:
    from choice_context import (ContextModel, RANK_NAMES, STOP_NAMES, _columns,
                                _design, _eligible)
    from choice_context_features import _valid
    from choice_history import MAX_CODE, PAGE_SIZE


@dataclass(frozen=True, repr=False)
class Observation:
    """Private numeric row. The committed word is never part of this record."""

    event: int
    settled_by: int
    step: int
    stopping: tuple
    ended: bool
    design: tuple
    target: Optional[int]

    def __post_init__(self):
        if (type(self.event) is not int or type(self.settled_by) is not int
                or not 0 <= self.event < self.settled_by
                or type(self.step) is not int or not 1 <= self.step <= MAX_CODE
                or type(self.ended) is not bool
                or not _valid(self.stopping, len(STOP_NAMES), 1e6)
                or self.stopping[0] != 1 or type(self.design) is not tuple):
            raise ValueError("Invalid resolved frame")
        if self.target is None and not self.design:
            return
        if (not self.ended or type(self.target) is not int
                or not 2 <= len(self.design) <= PAGE_SIZE
                or not 0 <= self.target < len(self.design)
                or not all(_valid(x, len(RANK_NAMES), 1e6) for x in self.design)):
            raise ValueError("Invalid choice label")


def observation(frame, history, *, settled_by, ended, target=None, pair=None):
    """Call on the pre-choice history, only in a bounded training replay.

    A stopped frame lacking a verified leading target or a full pair of model
    responses still contributes to the stopping fit. Omit both target and pair.
    """
    if not _eligible(frame, history.validate(frame)) or (pair is None) != (target is None):
        raise ValueError("Invalid observation input")
    stopping = _columns(history.stopping_features(frame), STOP_NAMES)
    design = () if target is None else _design(history.ranking_features(frame), pair)
    return Observation(frame.event, settled_by, len(frame.query.code), stopping, ended,
                       design, target)


def _solve(np, items, *, size, width, strength, intercept=False):
    """Penalized conditional logit. A binary logit has two alternatives."""
    features = np.zeros((len(items), width, size))
    valid = np.zeros((len(items), width), dtype=bool)
    target = np.empty(len(items), dtype=int)
    for i, (rows, y) in enumerate(items):
        features[i, :len(rows)] = rows
        valid[i, :len(rows)] = True
        target[i] = y
    features -= features[:, :1].copy()
    penalty = np.full(size, strength)
    if intercept:
        penalty[0] = 0.
    idx = np.arange(len(items))

    def evaluate(w):
        z = np.einsum("ijk,k->ij", features, w)
        z[~valid] = -np.inf
        z -= z.max(axis=1, keepdims=True)
        v = np.exp(z)
        denom = v.sum(axis=1)
        value = (np.log(denom) - z[idx, target]).sum() + .5 * (penalty * w**2).sum()
        p = v / denom[:, None]
        mean = np.einsum("ijk,ij->ik", features, p)
        gradient = (mean - features[idx, target]).sum(axis=0) + penalty * w
        if not isfinite(value) or not np.isfinite(gradient).all():
            raise ValueError("Nonfinite fit")
        return value, p, mean, gradient

    w = np.zeros(size)
    state = evaluate(w)
    tolerance = 1e-6
    for _ in range(60):
        value, p, mean, gradient = state
        if np.max(np.abs(gradient)) < tolerance:
            return tuple(map(float, w))
        d = features - mean[:, None, :]
        h = np.einsum("ijk,ij,ijl->kl", d, p, d) + np.diag(penalty)
        step = np.linalg.solve(h, gradient)
        descent = (step * gradient).sum()
        if not isfinite(descent) or descent <= 0:
            break
        for k in range(30):
            rate = .5 ** k
            next_w = w - rate * step
            trial = evaluate(next_w)
            slack = 64 * np.finfo(float).eps * max(1., value)
            if (trial[0] <= value - .0001 * rate * descent
                    or (k == 0 and descent <= slack and trial[0] <= value + slack
                        and np.max(np.abs(trial[3])) < tolerance)):
                w, state = next_w, trial
                break
        else:
            break
    raise ValueError("Context fit did not converge")


def fit(observations, *, before_event):
    """Caller supplies one profile and resolutions strictly before the cut."""
    if type(before_event) is not int or before_event <= 0:
        raise ValueError("Invalid cut")
    stopping, ranking = [], []
    previous = None
    blank = (0.,) * len(STOP_NAMES)
    for row in observations:
        if (not isinstance(row, Observation) or row.settled_by >= before_event
                or (previous and (row.event < previous.event
                    or (row.event == previous.event
                        and (previous.ended or row.step <= previous.step
                             or row.settled_by != previous.settled_by))))):
            raise ValueError("Invalid order or unresolved training data")
        stopping.append(((blank, row.stopping), int(row.ended)))
        if row.target is not None:
            ranking.append((row.design, row.target))
        previous = row
    if not ranking or len({y for _, y in stopping}) != 2:
        raise ValueError("Both stopping outcomes and choice labels required")

    import numpy as np

    return ContextModel(
        before_event,
        _solve(np, stopping, size=len(STOP_NAMES), width=2, strength=10., intercept=True),
        _solve(np, ranking, size=len(RANK_NAMES), width=PAGE_SIZE, strength=3.))
