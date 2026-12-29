import unittest

if __package__:
    from .choice_history import Candidate
    from .choice_metrics import Outcome, paired_metrics
    from .choice_stream import ChoiceStream
else:
    from choice_history import Candidate
    from choice_metrics import Outcome, paired_metrics
    from choice_stream import ChoiceStream


def page(code, first="公园", other="公元"):
    return tuple(Candidate(text, 0, len(code), "phrase", True)
                 for text in (first, other))


class ChoiceStreamTest(unittest.TestCase):
    def setUp(self):
        self.calls = []
        self.stream = ChoiceStream(self.score)
        self.code = "gongyuan"
        self.page = page(self.code)

    def score(self, context, words):
        self.calls.append((context, words))
        return [0, 0]

    def start(self, session=1, context="去", previous=False):
        self.stream.begin(session, context, previous_withdrawn=previous)

    def finish(self, rank, menu=None):
        menu = menu or self.page
        self.stream.finish(self.code, menu, rank=rank,
                           selected=menu[rank].text if rank is not None else None)

    def test_labels_delayed_and_emitted_order_respected(self):
        self.start()
        self.assertEqual(self.stream.consider(self.code, self.page).winner, 0)
        self.finish(1)
        self.assertFalse(self.stream.history.choices(self.code))
        self.start()
        self.assertEqual(self.stream.history.choices(self.code), ("公元",))
        self.finish(0, self.page[::-1])
        self.start()
        self.assertEqual(self.stream.history.choices(self.code), ("公元", "公元"))
        self.assertEqual(self.stream.history.following("去"), ("公元", "公元"))
        self.assertEqual(self.stream.history.frequency("公元"), 2)
        self.assertEqual(self.stream.consider(self.code, self.page).winner, 1)
        self.stream.clear()
        self.assertFalse(self.stream.history.choices(self.code))
        self.assertFalse(self.stream.history.following("去"))
        self.assertEqual(self.stream.history.frequency("公元"), 0)

    def test_only_a_confirmed_same_session_retry_sees_undo(self):
        self.start()
        self.finish(0)
        self.stream.begin(1, "去公园", previous_withdrawn=True, append_only_context=True)
        self.assertEqual(self.stream.consider(self.code, self.page).winner, 1)
        self.assertEqual(self.calls[-1][0], "去")
        self.finish(0)
        self.start(2, "去公园", True)
        self.assertEqual(self.stream.consider(self.code, self.page).winner, 0)
        self.assertEqual(self.calls[-1][0], "去公园")
        self.assertFalse(self.stream.history.choices(self.code))

    def test_repeated_suffix_with_restored_and_append_only_inputs(self):
        items = page("shi", "时", "是")
        for context, snapshot, raw, expected in [
            ("有时", "有时", False, "有时"),
            ("时", "时", False, "时"),
            ("有时", "有时时", True, "有时"),
            ("时", "时时", True, "时"),
            ("有时", "另时", True, "另时"),
        ]:
            with self.subTest(context=context, snapshot=snapshot, raw=raw):
                self.stream.clear()
                self.start(context=context)
                self.stream.finish("shi", items, rank=0, selected="时")
                self.stream.begin(1, snapshot, previous_withdrawn=True,
                                  append_only_context=raw)
                decision = self.stream.consider("shi", items)
                self.assertTrue(decision.scored)
                self.assertEqual(self.calls[-1][0], expected)
                self.stream.finish("shi", items[::-1], rank=0, selected="是")
                self.start()
                self.assertEqual(self.stream.history.following("时"), ("是",))
                self.assertFalse(self.stream.history.following("有"))

    def test_only_one_hint_and_no_history_for_an_unresolved_hint(self):
        for _ in range(6):
            self.start()
            self.finish(0)
        self.start()
        for code, expected in [("go", "continuation"), ("gong", "hint"),
                               ("gongy", "hint_held")]:
            decision = self.stream.consider(code, page(code))
            self.assertEqual(decision.reason, expected)
            self.assertFalse(decision.scored)
            self.assertEqual(decision.winner, 0)
        self.finish(None)
        self.start()
        decision = self.stream.consider("gong", page("gong"))
        self.assertEqual(decision.reason, "continuation")
        self.assertEqual(self.stream.history.frequency("公园"), 6)
        self.assertEqual(self.calls, [])

    def test_invalid_boundary_or_mismatched_commit(self):
        with self.assertRaises(ValueError):
            self.finish(0)
        self.start()
        with self.assertRaises(ValueError):
            self.start()
        for index, text in [(None, "公园"), (1, "公园"), (-1, "公元"),
                            (True, "公元"), (3, "公元")]:
            with self.assertRaises(ValueError):
                self.stream.finish(self.code, self.page, rank=index, selected=text)
        self.stream.finish(self.code, self.page, rank=5, selected="宫苑")
        self.start()
        self.assertFalse(self.stream.history.choices(self.code))

    def test_paired_one_step_before_feedback(self):
        cases = [(0, 1), (1, 1), (1, 0), (None, None)]
        outcomes = []
        for i, (native, current) in enumerate(cases):
            self.start()
            d = self.stream.consider(self.code, self.page)
            outcome = Outcome.from_move(i, i // 2, native, current, d.winner)
            outcomes.append(outcome)
            emitted = self.page[::-1] if d.winner == 1 else self.page
            self.finish(outcome.proposed, emitted)
        result = paired_metrics(outcomes)
        self.assertEqual(result["n"], 4)
        self.assertEqual(result["proposed"]["missing"], 1)
        self.assertEqual(result["vs_current"]["harmed"], 1)
        self.assertEqual(result["vs_native"]["harmed"], 1)
        self.assertEqual(result["changed"], 2)
        self.assertEqual(result["vs_current"]["fixed"], 1)
