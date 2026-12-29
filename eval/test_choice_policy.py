import unittest
from dataclasses import replace

if __package__:
    from .choice_history import Candidate, ChoiceHistory, Query
    from .choice_policy import decide
else:
    from choice_history import Candidate, ChoiceHistory, Query
    from choice_policy import decide


class SelectiveChoiceTest(unittest.TestCase):
    def setUp(self):
        self.history = ChoiceHistory()
        self.page = tuple(Candidate(x, 0, 3, kind, True) for x, kind in
                          (("时", "phrase"), ("是", "user_phrase"), ("事", "phrase")))
        self.q = Query("shi", "确实", self.page)

    def test_clear_but_not_marginal_or_tied_win(self):
        for values, winner in [((0, 2, 1), 1), ((0, 1.25, 0), 0),
                               ((0, 2, 3), 0), ((0, 0, 0), 0), ((0, 0, 4), 2)]:
            d = decide(self.q, self.history, lambda c, w: [2 * v for v in values])
            self.assertEqual(d.winner, winner)
            self.assertTrue(d.scored)
        self.assertEqual(self.history.choices("shi"), ())

    def test_adapt_then_clear(self):
        scorer = lambda c, w: [0, 0, 0]
        for _ in range(3):
            self.history.learn(self.q, self.page[1])
        self.assertEqual(decide(self.q, self.history, scorer).winner, 1)
        for _ in range(20):
            self.history.learn(self.q, self.page[0])
        self.assertEqual(decide(self.q, self.history, scorer).winner, 0)
        self.history.clear()
        self.assertFalse(self.history.choices(self.q.code))

    def test_no_scorer_call_when_ineligible_or_consistent(self):
        calls = []
        scorer = lambda c, w: calls.append(w)
        for q in (replace(self.q, preceding=""), replace(self.q, page=self.page[:1]),
                  replace(self.q, undone=("", "")), replace(self.q, at_end=False)):
            self.assertFalse(decide(q, self.history, scorer).scored)
        self.history.learn(self.q, self.page[0])
        d = decide(self.q, self.history, scorer)
        self.assertEqual(d.reason, "consistent")
        self.assertEqual(d.winner, 0)
        self.assertEqual(calls, [])

    def test_undo_affects_only_a_retry_and_never_revokes_history(self):
        calls = []
        def model(context, words):
            calls.append(context)
            return [0, 0, 0]

        q = replace(self.q, preceding="临时")
        self.assertEqual(decide(q, self.history, model).winner, 0)
        self.assertEqual(decide(replace(q, undone=("sh", "时")), self.history, model).winner, 0)
        self.assertEqual(decide(replace(q, undone=(q.code, "时")), self.history, model).winner, 1)
        self.assertEqual(calls, ["临时", "临时", "临时"])
        self.assertFalse(self.history.choices(q.code))

    def test_whole_page_fallback_does_not_report_input(self):
        def unavailable(context, words):
            raise TimeoutError(context)

        for value in (None, [], {0: 1, 8: 2, 1: 3}, [0, 2], [0, 5, 0, 3], [0, 4, True], [0, 8, "x"],
                      [0, 9, float("nan")], [0, float("inf"), 0], [0, 1001, 0]):
            d = decide(self.q, self.history, lambda c, w: value)
            self.assertEqual(d.winner, 0)
            self.assertTrue(d.scored)
        d = decide(self.q, self.history, unavailable)
        self.assertEqual(d.reason, "scoring_error")
        self.assertEqual(d.winner, 0)
        self.assertNotIn(self.q.preceding, repr(d))
