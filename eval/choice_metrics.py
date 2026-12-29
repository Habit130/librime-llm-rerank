"""Paired evaluation of a first-page intervention on observed selections.

Ranks are zero-based. None means the replay did not reach the target. These
events stay in the accuracy denominator. A number key can cost the same as
space, so non-default selections and page changes are reported separately.
"""

from dataclasses import dataclass
from random import Random
from typing import Iterable, Optional

if __package__:
    from .choice_history import PAGE_SIZE
else:
    from choice_history import PAGE_SIZE


@dataclass(frozen=True)
class Outcome:
    """Both baseline menus and the alternative must refer to the same event."""

    event: int
    cluster: int
    native: Optional[int]
    current: Optional[int]
    proposed: Optional[int]
    changed: bool

    def __post_init__(self):
        for value in (self.event, self.cluster):
            if type(value) is not int or value < 0:
                raise ValueError("Invalid event or cluster")
        for rank in (self.native, self.current, self.proposed):
            if rank is not None and (type(rank) is not int or rank < 0):
                raise ValueError("Invalid rank")
        if type(self.changed) is not bool:
            raise ValueError("Missing intervention flag")
        if not self.changed and self.current != self.proposed:
            raise ValueError("Abstention must keep the current order")
        if self.changed and not any(promoted_rank(self.current, index) == self.proposed
                                    for index in range(1, PAGE_SIZE)):
            raise ValueError("Ranks incompatible with a first-page promotion")

    @classmethod
    def from_move(cls, event, cluster, native, current, winner):
        """Use one stable promotion and infer the change flag."""
        if type(winner) is not int or not 0 <= winner < PAGE_SIZE:
            raise ValueError("Winner outside the first page")
        return cls(event, cluster, native, current, promoted_rank(current, winner), winner != 0)


def promoted_rank(rank: Optional[int], winner: int) -> Optional[int]:
    """Translate the target rank after moving one item to the front."""
    if type(winner) is not int or winner < 0:
        raise ValueError("Invalid winner")
    if rank is None:
        return None
    if type(rank) is not int or rank < 0:
        raise ValueError("Invalid rank")
    if rank == winner:
        return 0
    return rank + int(rank < winner)


def _interval(groups, seed):
    # Resample whole clusters, including their original sizes in the denominator.
    rng = Random(seed)
    rows = tuple(groups.values())
    if len(rows) < 2:
        return None
    samples = []
    for _ in range(10_000):
        gain = size = 0
        for delta, count in rng.choices(rows, k=len(rows)):
            gain += delta
            size += count
        samples.append(100 * gain / size)
    samples.sort()
    return samples[249], samples[9749]


def _cost(ranks, page_size):
    return {
        "top1": sum(r == 0 for r in ranks),
        "top2": sum(r is not None and r < 2 for r in ranks),
        "missing": sum(r is None for r in ranks),
        "non_first_reachable": sum(r is not None and r > 0 for r in ranks),
        "pages_reachable": sum(r // page_size for r in ranks if r is not None),
    }


def _compare(rows, field, page_size, seed):
    fixes = harms = down = up = gone = found = 0
    groups = {}
    for row in rows:
        old = getattr(row, field)
        new = row.proposed
        fixes += old != 0 and new == 0
        harms += old == 0 and new != 0
        gone += old is not None and new is None
        found += old is None and new is not None
        down += old is not None and old < page_size and (new is None or new >= page_size)
        up += new is not None and new < page_size and (old is None or old >= page_size)
        group = groups.setdefault(row.cluster, [0, 0])
        group[0] += int(new == 0) - int(old == 0)
        group[1] += 1
    return {
        "fixed": fixes,
        "harmed": harms,
        "harm_rate": harms / len(rows),
        "left_first_page": down,
        "entered_first_page": up,
        "lost_target": gone,
        "recovered_target": found,
        "gain_pp": 100 * (fixes - harms) / len(rows),
        "clusters": len(groups),
        "gain_95_pp": _interval(groups, seed),
    }


def paired_metrics(outcomes: Iterable[Outcome], *, page_size=PAGE_SIZE, seed=2026):
    """Return aggregate counts and cluster intervals, never event or cluster IDs."""
    rows = tuple(outcomes)
    if not rows or len({row.event for row in rows}) != len(rows):
        raise ValueError("Need unique, paired observations")
    if type(page_size) is not int or page_size != PAGE_SIZE:
        raise ValueError("Invalid page size")
    changed = sum(row.changed for row in rows)
    current = _compare(rows, "current", page_size, seed)
    return {
        "n": len(rows),
        "changed": changed,
        "changed_still_wrong": changed - current["fixed"] - current["harmed"],
        "harm_per_change": current["harmed"] / changed if changed else None,
        "vs_current": current,
        "vs_native": _compare(rows, "native", page_size, seed),
        **{f: _cost([getattr(r, f) for r in rows], page_size)
           for f in ("native", "current", "proposed")},
    }
