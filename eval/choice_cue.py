"""Offline advance notice for a possible future first-choice check.

No text is emitted. Neither a notice nor a check is a selection. A replay
driver supplies visible pages, acknowledges delivered signals and verifies
actual commits independently. Keep one stream per isolated profile.
"""

from collections import Counter, OrderedDict, deque
from dataclasses import dataclass
from math import log1p

if __package__:
    from .choice_cue_model import FEATURES, CueModel, Example, check_lead
    from .choice_history import PAGE_SIZE, Candidate, Query, valid_code
else:
    from choice_cue_model import FEATURES, CueModel, Example, check_lead
    from choice_history import PAGE_SIZE, Candidate, Query, valid_code


@dataclass(frozen=True, eq=False)
class Signal:
    """Identity is local to one frame. Neither signal contains a word."""

    kind: str  # 'prepare' or 'check'


@dataclass(frozen=True, repr=False)
class _Choice:
    word: str
    length: int
    context: str
    opportunity: bool


def _forecast(entries, query, lead):
    """Use only earlier confirmed choices sharing this exact code prefix."""
    alternatives = Counter(e.word for e in entries if e.opportunity)
    if not alternatives:
        return None
    word, count = alternatives.most_common(1)[0]
    hits = [e for e in entries if e.word == word]
    n = len(hits)
    other = len(entries) - n
    ctx = query.context()
    after = sum(e.context.endswith(ctx[-1:]) for e in hits)
    pair = sum(len(ctx) >= 2 and e.context == ctx[-2:] for e in hits)
    against = sum(e.word != word and e.context.endswith(ctx[-1:]) for e in entries)
    code = query.code
    j = len(code)
    menu = query.leading_words()
    vowels = sum(c in "aeiouv" for c in code)
    later = [e.length - j - lead for e in hits]
    depth = [e.length - j - lead for e in hits if e.opportunity]
    recent = list(entries)[-5:]
    data = dict(
        bias=1., size=len(word), key=j, ending=code[-1] in "aeiouvgnr",
        vowel=code[-1] in "aeiouv", ratio=j / len(word), at2=j == 2, at3=j == 3,
        letters=vowels, gap=len(word) - vowels, echo=word in ctx, last=ctx.endswith(word),
        first=word == menu[0], off=word not in menu, one=len(menu[0]) == 1,
        visible=len(menu), many=len(alternatives) > 1, before=entries[-1].word == word,
        last_chance=entries[-1].opportunity and entries[-1].word == word,
        allgood=other == 0, dominant=n > other, log_support=log1p(count),
        log_hits=log1p(n), log_else=log1p(other), matched=after > 0, oppose=against > 0,
        pair=log1p(pair), after=log1p(after), against=log1p(against),
        behind=sum(e.opportunity for e in hits[-4:]), share=n / len(entries),
        coverage=count / n, clean=count == len(entries),
        recent_share=sum(e.word == word for e in recent) / len(recent),
        longest=max(depth), shortest=min(depth), mean=sum(depth) / len(depth),
        mean_all=sum(later) / n, two=sum(d >= 2 for d in depth) / count,
        little=max(depth) == 1, late=sum(d <= 0 for d in later) / n,
    )
    return word, tuple(float(data[k]) for k in FEATURES), after > 0 and against == 0


class CueReplay:
    """One in-memory, append-only experiment. Default mode only collects examples."""

    def __init__(self, *, lead=1, model=None, context_rule=False, capacity=16384, depth=128):
        check_lead(lead)
        if (type(context_rule) is not bool
                or (model is not None and (not isinstance(model, CueModel)
                                           or model.lead != lead or context_rule))
                or type(capacity) is not int or type(depth) is not int
                or min(capacity, depth) < 1):
            raise ValueError("Invalid cue configuration")
        self.lead = lead
        self.model = model
        self.context_rule = context_rule
        self._capacity = capacity
        self._depth = depth
        self.clear()

    def clear(self):
        """Drop history, feedback and pending signals. End the process to release memory."""
        self._history = OrderedDict()
        self._veto = OrderedDict()
        self._event = -1
        self._session = None
        self._open = False
        self._pending = None
        self._reset_frames()

    def _reset_frames(self):
        self._last = self._signal = self._issued = self._check = None
        self._planned = None
        self._tops = {}
        self._training = []
        self._invalid = False
        self._checked = False

    def _learn(self, query, word):
        length = len(query.code)
        suffix = query.context()[-2:]
        for k in range(2, length + 1):
            key = query.code[:k]
            entries = self._history.pop(key, None)
            if entries is None:
                if len(self._history) >= self._capacity:
                    self._history.popitem(last=False)
                entries = deque(maxlen=self._depth)
            opportunity = (len(word) >= 2 and k + self.lead < length
                           and self._tops.get(k + self.lead) == word)
            entries.append(_Choice(word, length, suffix, opportunity))
            self._history[key] = entries
            if key in self._veto:
                expected, left = self._veto[key]
                if opportunity and word == expected:
                    if left == 1:
                        del self._veto[key]
                    else:
                        self._veto[key] = expected, left - 1

    def _suppress_notice(self):
        key, word = self._issued
        self._veto.pop(key, None)
        if len(self._veto) >= self._capacity:
            self._veto.popitem(last=False)
        self._veto[key] = word, 6

    def _settle(self, withdrawn):
        if self._pending is None:
            # A notice was delivered but later frames became inconsistent.
            # Retain the veto only, never a sample or positive observation.
            self._suppress_notice()
            return ()
        query, rank, selected, followed = self._pending
        words = query.leading_words()
        usable = (not withdrawn and rank is not None and rank < len(words)
                  and words[rank] == selected)
        if usable and not followed:
            self._learn(query, selected)
        if self._issued and (not usable or self._issued[1] != selected):
            self._suppress_notice()
        if selected is None or followed:
            return ()
        examples = []
        for when, word, features in self._training:
            visible = self._tops.get(when) == word
            examples.append(Example(self._event, self.lead, features, visible,
                                    visible and word == selected,
                                    max(0, len(query.code) - when), withdrawn))
        return tuple(examples)

    def begin(self, event, session, *, previous_withdrawn):
        """Return settled training rows only in collection mode. Unknown feedback stays out."""
        if (self._open or type(event) is not int or event <= self._event
                or type(session) is not int or session < 0
                or type(previous_withdrawn) is not bool):
            raise ValueError("Invalid attempt boundary")
        rows = ()
        if ((self._pending or self._issued) and self._session == session
                and event == self._event + 1):
            rows = self._settle(previous_withdrawn)
        self._pending = None
        self._reset_frames()
        self._session, self._event = session, event
        self._open = True
        self._withdrawal = previous_withdrawn
        return rows

    def _consistent(self, query):
        if (not isinstance(query, Query) or query.schema != "luna_pinyin"
                or not isinstance(query.preceding, str) or len(query.preceding) > 64
                or not valid_code(query.code) or query.at_end is not True
                or query.first_page is not True or not isinstance(query.page, tuple)
                or len(query.page) > PAGE_SIZE
                or not all(isinstance(c, Candidate) and isinstance(c.text, str)
                           and isinstance(c.source_type, str) and type(c.exact) is bool
                           and type(c.start) is int and type(c.end) is int
                           for c in query.page)):
            return False
        try:
            query.context()
        except ValueError:
            return False
        prev = self._last
        return (not prev or (query.code.startswith(prev.code)
                             and query.preceding == prev.preceding
                             and query.undone == prev.undone
                             and query.appended_undo == prev.appended_undo))

    def consider(self, query):
        """Observe one visible frame. An empty result never asks for an action."""
        if not self._open:
            raise ValueError("No active attempt")
        self._signal = self._planned = self._check = None
        if (self._invalid or not self._consistent(query)
                or (self._last and query.code == self._last.code)):
            self._invalid = True
            return None
        self._last = query
        code = query.code
        words = query.leading_words()
        if not words:
            return None
        self._tops[len(code)] = words[0]
        if self._issued:
            prefix, expected = self._issued
            if len(code) == len(prefix) + self.lead and words[0] == expected:
                self._signal = Signal("check")
            return self._signal
        if (len(code) < 2 or query.undone or self._withdrawal or not query.context()
                or code in self._veto or code not in self._history):
            return None
        proposal = _forecast(self._history[code], query, self.lead)
        if not proposal:
            return None
        word, features, matches = proposal
        if self.model is None and not self.context_rule:
            self._training.append((len(code) + self.lead, word, features))
            return None
        accepted = matches if self.context_rule else self.model.accepts(self._event, features)
        if accepted:
            self._signal = Signal("prepare")
            self._planned = (code, word)
        return self._signal

    def _same_frame(self, query):
        # A matching leading group alone cannot bind a visible page.
        return (query == self._last
                and query.leading_words() == self._last.leading_words())

    def delivered(self, signal, visible):
        """One acknowledgement on the very same frame. Reject stale or changed pages."""
        if not self._open or self._invalid or signal is None or signal is not self._signal:
            return False
        self._signal = None
        if not self._consistent(visible) or not self._same_frame(visible):
            self._invalid = True
            return False
        if signal.kind == "prepare":
            self._issued = self._planned
        else:
            self._check = visible
            self._checked = True
        self._planned = None
        return True

    def finish(self, query, *, rank, selected, followed):
        """Close with an actual outcome. Personal support waits until the next begin."""
        if not self._open or type(followed) is not bool:
            raise ValueError("Invalid completion")
        if rank is None:
            if selected is not None:
                raise ValueError("Unconfirmed outcome")
        elif (type(rank) is not int or rank < 0 or not isinstance(selected, str)
              or not selected or not isinstance(query, Query) or not isinstance(query.page, tuple)
              or len(query.page) <= rank < PAGE_SIZE
              or (rank < len(query.page) and (not isinstance(query.page[rank], Candidate)
                                            or query.page[rank].text != selected))):
            raise ValueError("Commit mismatch")
        consistent = (not self._invalid and self._consistent(query)
                      and (not self._last or query.code != self._last.code
                           or self._same_frame(query)))
        checked_word = self._issued and selected == self._issued[1]
        if followed and (not consistent or rank != 0 or not checked_word
                         or self._check is None or self._check != query):
            raise ValueError("No delivered check on this frame")
        if consistent:
            # A verified terminal page is observable even if the driver
            # supplied it only here. It cannot trigger a retroactive check.
            words = query.leading_words()
            if words:
                self._tops[len(query.code)] = words[0]
            # A positive observation following a delivered check cannot be
            # distinguished reliably from compliance, even with a delayed press.
            guided = bool(self._checked and checked_word)
            self._pending = query, rank, selected, guided
        self._open = False
        self._signal = self._planned = self._check = None
