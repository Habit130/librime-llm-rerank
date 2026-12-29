"""Chronological in-memory features for the offline contextual choice policy."""

from collections import Counter, OrderedDict, deque
from dataclasses import dataclass
from math import exp, isfinite, log, log1p
from typing import Optional

if __package__:
    from .choice_history import Candidate, ChoiceHistory, Query
    from .choice_policy import _support
else:
    from choice_history import Candidate, ChoiceHistory, Query
    from choice_policy import _support


@dataclass(frozen=True, eq=False, repr=False)
class Frame:
    """One fresh object per request. Qualities align with leading_words() only."""

    event: int
    query: Query
    qualities: tuple
    previous: Optional["Frame"] = None


def _valid(values, size, limit):
    return (type(values) is tuple and len(values) == size
            and all(type(x) in (float, int) and abs(x) <= limit and isfinite(x)
                    for x in values))


def _leading(query):
    if (not isinstance(query, Query) or not isinstance(query.preceding, str)
            or len(query.preceding) > 64 or not isinstance(query.page, tuple)
            or not all(isinstance(c, Candidate) for c in query.page)):
        raise ValueError("Invalid query")
    query.context()
    words = query.leading_words()
    if not words:
        raise ValueError("Expected an exact leading word")
    return words


class ContextHistory:
    """One profile. Observe only settled, unguided, non-retracted selections."""

    def __init__(self, capacity=16384, depth=128):
        self._choices = ChoiceHistory(capacity, depth)
        self._capacity = capacity
        self._depth = depth
        self.clear()

    def clear(self):
        self._choices.clear()
        self._recent = deque(maxlen=64)
        self._same = OrderedDict()
        self._prefix = OrderedDict()
        self._pairs = OrderedDict()
        self._step = 0
        self._last = -1

    def _append(self, table, key, value):
        if key not in table:
            if len(table) >= self._capacity:
                table.popitem(last=False)
            table[key] = deque(maxlen=self._depth)
        else:
            table.move_to_end(key)
        table[key].append(value)

    def observe(self, event, query, rank, selected):
        """Use original order, mapping the committed text back to its original rank.

        No history changes on a mismatched selection or invalid event.
        The caller resolves undo and checks actual delivery before calling.
        """
        if type(event) is not int or event <= self._last:
            raise ValueError("Expected a later settled event")
        words = _leading(query)
        if (type(rank) is not int or not 0 <= rank < len(words)
                or not isinstance(selected, str) or selected != words[rank]):
            raise ValueError("Expected a confirmed leading choice")
        context, code, word = query.context(), query.code, words[rank]
        if not self._choices.learn(query, query.page[rank]):
            raise ValueError("Invalid observation")
        self._step += 1
        self._last = event
        self._recent.append(word)
        self._append(self._same, code, (self._step, context[-4:], word, words[0]))
        if context:
            self._append(self._pairs, context[-1], word[0])
        for j in range(1, len(code) + 1):
            self._append(self._prefix, code[:j], (word, len(code)))

    def validate(self, frame):
        if (not isinstance(frame, Frame) or type(frame.event) is not int
                or frame.event <= self._last):
            raise ValueError("Expected a future frame")
        query, previous = frame.query, frame.previous
        words = _leading(query)
        if not _valid(frame.qualities, len(words), 1e12):
            raise ValueError("Invalid Rime qualities")
        if previous is not None:
            if (not isinstance(previous, Frame) or type(previous.event) is not int
                    or previous.event != frame.event):
                raise ValueError("Stale previous request")
            previous = previous.query
            _leading(previous)
            if (previous.code != query.code[:-1] or previous.preceding != query.preceding
                    or previous.undone != query.undone
                    or previous.appended_undo != query.appended_undo):
                raise ValueError("Stale previous frame")
        return words

    def stopping_features(self, frame):
        """Attributes available at this prefix, before the eventual stop point."""
        words = self.validate(frame)
        code, values, prev = frame.query.code, frame.qualities, frame.previous
        before = prev.query.leading_words() if prev else ()
        word = words[0]
        n, j = len(word), len(code)
        group = self._prefix.get(code, ())
        past = Counter(w for w, size in group if size == j)
        count = sum(past.values())
        longer = len(group) - count
        top = values[0]
        ratio = delta = 0.
        if len(values) > 1:
            ratio = _clip(log(max(top, 1e-12) / max(values[1], 1e-12)), 6.)
            delta = _clip(top - values[1], 5.)
        letter, vowels = code[-1], "aeiouv"
        return dict(
            intercept=1., letters=min(j, 9), word=n, per=j / n, extra=j - n,
            common=j >= 4, single=n == 1, short=j <= 2, long=j >= 6,
            vowel=letter in vowels, tail=letter in vowels + "gnr", open=letter in "gnr",
            vowel_end=letter in "iu",
            pairing=code.endswith(("ng", "ai", "ei", "ou", "ao", "an", "en", "in", "un", "er")),
            novel=not group, stopped=count > 0, never=bool(group and not count),
            chosen=log1p(count), extended=log1p(longer), earlier=log1p(past[word]),
            covered=log1p(sum(past[w] for w in words)),
            support=log1p(sum(w == word and size > j for w, size in group)),
            past_share=(count + 1.) / (len(group) + 2.), overall=log1p(len(group)),
            any_past=any(past[w] for w in words), other_past=any(past[w] for w in words[1:]),
            pool=len(words), flat=sum(len(w) == n for w in words), same_word=word in before,
            kept=bool(before and word == before[0]), share=sum(w in before for w in words),
            lengthened=bool(before and len(before[0]) < n),
            prev_one=bool(before and len(before[0]) == 1), duplicate=bool(before == words),
            custom=frame.query.page[0].source_type.startswith("user"),
            quality=max(-15., min(5., log(max(1e-12, top)))), ratio=ratio, delta=delta,
            letters_v=sum(k in vowels for k in code), loss=max(0, n - sum(k in vowels for k in code)))

    def ranking_features(self, frame):
        """Return the base design matrix, without model scores, in candidate order."""
        words = self.validate(frame)
        q = frame.query
        code, context = q.code, q.context()
        prior = self._same.get(code, ())
        choices = self._choices.choices(code)
        old, fresh = _support(choices, .97), _support(choices, .5)
        group = self._prefix.get(code, ())
        extended = sum(size > len(code) for _, size in group)
        stopped = (len(group) - extended + 1.) / (len(group) + 2.)
        suffix = [Counter(w for _, ctx, w, _ in prior if ctx.endswith(context[-k:]))
                  if len(context) >= k else {} for k in (1, 2, 3)]
        recent = Counter(self._recent)
        pairs = Counter(self._pairs.get(context[-1:], ()))
        retry = bool(q.undone and q.undone[0] == code)
        rows = []
        for i, w in enumerate(words):
            age = next((min(200, self._step - t) for t, _, chosen, _ in reversed(prior)
                        if chosen == w), 200)
            explicit = sum(chosen == w != first for _, _, chosen, first in prior)
            lost = sum(first == w != chosen for _, _, chosen, first in prior)
            confirmed = sum(chosen == w and first == words[0] != chosen
                            for _, _, chosen, first in prior)
            quality = log(max(frame.qualities[i], 1e-9) / max(frame.qualities[0], 1e-9))
            rows.append(dict(
                first=i == 0, position=-i / 4, quality=_clip(quality, 5.),
                system=q.page[i].source_type in ("phrase", "table"),
                mass=_share(words, old, w), recent=_share(words, fresh, w),
                after1=_share(words, suffix[0], w, .3), after2=_share(words, suffix[1], w, .3),
                after3=_share(words, suffix[2], w, .3), last=bool(choices and choices[-1] == w),
                global_recent=log1p(recent[w]), char=log1p(pairs[w[0]]),
                echo=context.endswith(w), length=len(w), undone=bool(retry and w == q.undone[1]),
                unknown=w not in choices, recency=exp(-age / 24), confirmed=log1p(confirmed),
                explicit=log1p(explicit), prior_wrong=log1p(lost), code_repeat=retry and i == 0,
                dist=abs(len(w) - len(words[0])), continued=(1. - stopped) * (i == 0),
                rare=not choices and i == 0, thin=len(choices) < 4 and i == 0,
                collocation=log1p(sum(text == w and size > len(code) for text, size in group))))
        return tuple(rows)


def _share(words, support, word, alpha=.5):
    total = sum(support.get(w, 0.) for w in words)
    return log((support.get(word, 0.) + alpha) / (total + len(words) * alpha)) + log(len(words))


def _clip(x, cap):
    return max(-cap, min(cap, x))
