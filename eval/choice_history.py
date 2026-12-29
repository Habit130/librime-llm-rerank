"""In-memory history for offline Simplified Chinese choice experiments.

The caller supplies finalized, non-retracted commits in chronological order.
There is no recorder, implicit data source, file output or UI action here.
"""

from collections import OrderedDict, deque
from dataclasses import dataclass
from typing import Optional, Tuple


WORD_TYPES = frozenset({"phrase", "user_phrase", "table", "user_table"})
PAGE_SIZE = 5
MAX_CODE = 32


def valid_code(code):
    return (isinstance(code, str) and 0 < len(code) <= MAX_CODE
            and code.isascii() and code.isalpha() and code.islower())


def valid_word(text):
    return (isinstance(text, str) and 0 < len(text) <= 8
            and all("\u3400" <= ch <= "\u9fff" for ch in text))


@dataclass(frozen=True, repr=False)
class Candidate:
    """A disambiguated item with the genuine translator type and visible text."""

    text: str
    start: int
    end: int
    source_type: str
    exact: bool

    def matches(self, code):
        return (type(self.start) is int and self.start == 0
                and type(self.end) is int and self.end == len(code)
                and self.exact is True and isinstance(self.source_type, str)
                and self.source_type in WORD_TYPES
                and valid_word(self.text))


@dataclass(frozen=True, repr=False)
class Query:
    code: str
    preceding: str
    page: Tuple[Candidate, ...]
    schema: str = "luna_pinyin"
    at_end: bool = True
    first_page: bool = True
    # Only an explicit immediate undo from this session can populate this pair.
    undone: Optional[Tuple[str, str]] = None
    # Only set when an append-only snapshot still contains this exact commit.
    appended_undo: bool = False

    def context(self):
        """The default preceding text already reflects any undo."""
        if (not isinstance(self.preceding, str) or type(self.appended_undo) is not bool
                or (self.appended_undo and self.undone is None)):
            raise ValueError("Invalid preceding text")
        value = self.preceding[-64:]
        if self.undone is not None:
            if (not isinstance(self.undone, tuple) or len(self.undone) != 2
                    or not valid_code(self.undone[0]) or not valid_word(self.undone[1])):
                raise ValueError("Invalid undo")
            word = self.undone[1]
            if self.appended_undo:
                if not value.endswith(word):
                    raise ValueError("Unmatched append-only snapshot")
                value = value[:-len(word)]
        return value

    def leading_words(self):
        if (self.schema != "luna_pinyin" or not valid_code(self.code)
                or self.at_end is not True or self.first_page is not True
                or not isinstance(self.preceding, str)
                or not isinstance(self.page, tuple) or len(self.page) > PAGE_SIZE):
            return ()
        words = []
        for candidate in self.page:
            if not isinstance(candidate, Candidate) or not candidate.matches(self.code):
                break
            if candidate.text in words:
                return ()
            words.append(candidate.text)
        return tuple(words)


class ChoiceHistory:
    """Keep bounded exact-key observations separate from prefix suggestions."""

    def __init__(self, capacity=16384, depth=128):
        if type(capacity) is not int or type(depth) is not int or min(capacity, depth) < 1:
            raise ValueError("Positive history limits required")
        self._capacity = capacity
        self._depth = depth
        self.clear()

    def clear(self):
        self._choices = OrderedDict()
        self._prefixes = OrderedDict()
        self._after = OrderedDict()
        self._counts = OrderedDict()

    def _append(self, store, key, value):
        if key not in store:
            if len(store) >= self._capacity:
                store.popitem(last=False)
            store[key] = deque(maxlen=self._depth)
        else:
            store.move_to_end(key)
        store[key].append(value)

    def learn(self, query: Query, selected: Candidate):
        """Apply one accepted word. Do not call while its undo window is open."""
        words = query.leading_words()
        if (not words or not isinstance(selected, Candidate) or not selected.matches(query.code)
                or selected not in query.page[:len(words)]):
            return False
        code = query.code
        text = selected.text
        try:
            previous = query.context()[-1:]
        except ValueError:
            return False
        self._append(self._choices, code, text)
        if previous:
            self._append(self._after, previous, text)
        count = self._counts.pop(text, 0)
        if len(self._counts) >= self._capacity:
            self._counts.popitem(last=False)
        self._counts[text] = min(count + 1, self._depth)
        # Even short and single-character selections can contradict a hint.
        for end in range(1, len(code) + 1):
            self._append(self._prefixes, code[:end], (text, len(code), previous))
        return True

    def choices(self, code):
        return tuple(self._choices.get(code, ()))

    def following(self, previous):
        """At most depth observations following this last character."""
        return tuple(self._after.get(previous, ()))

    def frequency(self, word):
        return self._counts.get(word, 0)

    def continued(self, code):
        """Withhold intermediate moves for a prefix only ever extended."""
        history = self._prefixes.get(code, ())
        lengths = [size for word, size, _ in history if word is not None]
        return len(lengths) >= 2 and min(lengths) > len(code)

    def suppress_hint(self, prefix):
        """An unresolved hint is a veto, never positive evidence of a word."""
        if valid_code(prefix) and prefix in self._prefixes:
            self._prefixes[prefix].append((None, len(prefix), None))

    def early_hint(self, query: Query):
        """Test the existing first choice only. Never select or add a word."""
        words = query.leading_words()
        if (not words or len(query.code) < 3 or len(words[0]) < 2
                or not query.preceding or query.undone is not None or query.appended_undo):
            return False
        history = self._prefixes.get(query.code, ())
        if any(word != words[0] for word, _, _ in history):
            return False
        longer = [last for _, size, last in history if size > len(query.code)]
        return len(longer) >= 6 and query.preceding[-1] in longer
