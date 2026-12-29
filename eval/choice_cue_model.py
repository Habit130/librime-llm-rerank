"""Small offline models for an advance cue. No input source or serialization."""

from dataclasses import dataclass
from math import isfinite, log

# The first coordinate is the unpenalized intercept. The encoding and
# coefficients are local to this experiment. There is no on-disk model API.
FEATURES = tuple((
    "bias size key ending vowel ratio at2 at3 letters gap echo last first off "
    "one visible many before last_chance allgood dominant log_support log_hits "
    "log_else matched oppose pair after against behind share coverage clean "
    "recent_share longest shortest mean mean_all two little late"
).split())


def check_lead(lead):
    if type(lead) is not int or lead not in (1, 2):
        raise ValueError("Require one or two letters of notice")


def _vector(values):
    return (isinstance(values, tuple) and len(values) == len(FEATURES)
            and all(type(x) in (int, float) and -1000 <= x <= 1000 for x in values))


@dataclass(frozen=True, repr=False)
class Example:
    """One historical opportunity, constructed only after its outcome settles."""

    event: int
    lead: int
    features: tuple
    visible: bool
    correct: bool
    remaining: int
    withdrawn: bool

    def __post_init__(self):
        check_lead(self.lead)
        if (type(self.event) is not int or self.event < 0 or not _vector(self.features)
                or self.features[0] != 1
                or type(self.remaining) is not int or not 0 <= self.remaining <= 32
                or any(type(x) is not bool for x in (self.visible, self.correct, self.withdrawn))
                or (self.correct and not self.visible)):
            raise ValueError("Invalid training example")


@dataclass(frozen=True, repr=False)
class CueModel:
    """In-memory, single-profile fit. Values are screening scores only."""

    lead: int
    before_event: int
    weights: tuple

    def __post_init__(self):
        check_lead(self.lead)
        if (type(self.before_event) is not int or self.before_event < 0
                or not isinstance(self.weights, tuple) or len(self.weights) != 3
                or not all(_vector(row) for row in self.weights)):
            raise ValueError("Invalid cue model")

    def accepts(self, event, features):
        if type(event) is not int or event < self.before_event or not _vector(features):
            return False
        useful, earlier, accurate = (
            sum(w * x for w, x in zip(row, features, strict=True)) for row in self.weights
        )
        # Odds above 1:1 for both a saving and a saving of at least
        # two letters, plus above 19:1 for correctness if still visible.
        return useful > 0 and earlier > 0 and accurate > log(19.)


def _fit(np, x, target):
    """Damped Newton iterations for logistic loss with L2 on slopes."""
    if not target.any() or target.all():
        raise ValueError("Need both outcomes for every fitted component")
    penalty = np.full(x.shape[1], 4.)
    penalty[0] = 0.

    def loss(beta):
        z = np.einsum('ij,j->i', x, beta)
        return float((np.logaddexp(0., z) - target * z).sum()
                     + .5 * np.sum(penalty * beta**2))

    def derivatives(beta):
        eta = np.einsum('ij,j->i', x, beta)
        p = np.exp(-np.logaddexp(0., -eta))
        return p, np.einsum('ij,i->j', x, p - target) + penalty * beta

    tolerance = 1e-6
    w = np.zeros(x.shape[1])
    for _ in range(60):
        p, gradient = derivatives(w)
        if np.max(np.abs(gradient)) < tolerance:
            return tuple(map(float, w))
        hessian = np.einsum('ij,i,ik->jk', x, p * (1. - p), x) + np.diag(penalty)
        step = np.linalg.solve(hessian, gradient)
        value = loss(w)
        descent = float(np.sum(step * gradient))
        if not isfinite(descent) or descent <= 0:
            break
        for k in range(30):
            rate = .5 ** k
            next_w = w - step * rate
            trial = loss(next_w)
            if trial <= value - .0001 * rate * descent:
                w = next_w
                break
            # A full Newton step can reach the required gradient tolerance
            # even when its decrease is smaller than loss summation error.
            slack = 64 * np.finfo(float).eps * max(1., value)
            if k == 0 and descent <= slack and trial <= value + slack:
                _, next_gradient = derivatives(next_w)
                if np.max(np.abs(next_gradient)) < tolerance:
                    return tuple(map(float, next_w))
        else:
            break
    raise ValueError("Cue fit did not converge")


def fit(examples, *, before_event, lead):
    """Strictly earlier, settled events from a single training-only replay.

    Requires NumPy for fitting only. Supply an already bounded snapshot. The
    replay releases feedback at event + 1, also strictly before the cut.
    """
    check_lead(lead)
    if type(before_event) is not int or before_event < 1:
        raise ValueError("Invalid cut")
    rows = []
    for row in examples:
        if (not isinstance(row, Example) or row.lead != lead
                or row.event + 1 >= before_event or (rows and row.event < rows[-1].event)):
            raise ValueError("Mixed lead, later event or unordered examples")
        rows.append(row)
    if not rows:
        raise ValueError("No training examples")

    import numpy as np

    x = np.asarray([r.features for r in rows], dtype=np.float64)
    correct = np.asarray([r.correct for r in rows], dtype=bool)
    active = np.asarray([not r.withdrawn for r in rows], dtype=bool)
    remaining = np.asarray([r.remaining for r in rows])
    available = active & np.asarray([r.visible for r in rows], dtype=bool)
    good = active & correct
    weights = (
        _fit(np, x, good & (remaining >= 1)),
        _fit(np, x, good & (remaining >= 2)),
        _fit(np, x[available], correct[available]),
    )
    return CueModel(lead, before_event, weights)
