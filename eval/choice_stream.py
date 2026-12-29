"""Causal adapter for a single, strictly ordered offline replay.

The driver settles the previous attempt before opening the next one. A scorer
only sees a prefix and its first page. It cannot see the later commitment.
"""

if __package__:
    from .choice_history import PAGE_SIZE, Candidate, ChoiceHistory, Query, valid_code, valid_word
    from .choice_policy import Decision, decide
else:
    from choice_history import PAGE_SIZE, Candidate, ChoiceHistory, Query, valid_code, valid_word
    from choice_policy import Decision, decide


class ChoiceStream:
    """Replay one profile. Use a new stream at a reset or privacy boundary."""

    def __init__(self, scorer):
        self.scorer = scorer
        self.history = ChoiceHistory()
        self.clear()

    def clear(self):
        self.history.clear()
        self._pending = None
        self._active = None
        self._hint = None

    def begin(self, session, preceding, *, previous_withdrawn, append_only_context=False):
        """Resolve only the preceding attempt, using facts already observed.

        Each session is an opaque integer. A withdrawal must be explicit. If the
        result is still unknown, stop or discard the pending attempt via clear.
        By default pass the actual context after undo. Only an append-only
        engine snapshot can request repair of a verified appended commitment.
        """
        if (self._active is not None or type(previous_withdrawn) is not bool
                or type(append_only_context) is not bool
                or type(session) is not int or session < 0 or not isinstance(preceding, str)):
            raise ValueError("Invalid replay boundary")
        undo = None
        appended = False
        if self._pending is not None:
            former, query, rank, selected = self._pending
            learned = False
            if previous_withdrawn:
                if former == session and selected is not None:
                    undo = (query.code, selected)
                    appended = (append_only_context
                                and preceding[-64:] == (query.preceding + selected)[-64:])
            elif rank is not None and rank < len(query.page):
                learned = self.history.learn(query, query.page[rank])
            if self._hint and not learned:
                self.history.suppress_hint(self._hint)
        self._pending = self._hint = None
        self._active = (session, preceding[-64:], undo, appended)

    def _query(self, code, page):
        if self._active is None:
            raise ValueError("No active attempt")
        _, preceding, undo, appended = self._active
        return Query(code, preceding, page, undone=undo, appended_undo=appended)

    def consider(self, code, page):
        """Append-only, at-caret, first-page Luna Pinyin replay frames only."""
        query = self._query(code, page)
        decision = decide(query, self.history, self.scorer)
        if decision.reason == "hint":
            if self._hint is not None:
                return Decision(reason="hint_held")
            self._hint = code
        return decision

    def finish(self, code, page, *, rank, selected):
        """Supply the emitted page and actual commit, or two Nones on a miss.

        Rank is zero-based and refers to the emitted order. The choice becomes
        usable only at the next begin, after the undo outcome is known.
        """
        query = self._query(code, page)
        if (not valid_code(code) or not isinstance(page, tuple) or len(page) > PAGE_SIZE
                or not all(isinstance(candidate, Candidate) for candidate in page)):
            raise ValueError("Invalid replay completion")
        if rank is None:
            if selected is not None:
                raise ValueError("Unresolved selection")
        elif (type(rank) is not int or rank < 0 or not isinstance(selected, str)
              or not selected or len(page) <= rank < PAGE_SIZE
              or (rank < len(page) and page[rank].text != selected)):
            raise ValueError("Commit does not match emitted page")
        self._pending = (self._active[0], query, rank,
                         selected if valid_word(selected) else None)
        self._active = None
