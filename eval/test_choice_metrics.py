import unittest

if __package__:
    from .choice_metrics import Outcome, paired_metrics, promoted_rank
else:
    from choice_metrics import Outcome, paired_metrics, promoted_rank


class ChoiceMetricsTest(unittest.TestCase):
    def test_stable_promotion(self):
        for length in range(1, 9):
            for winner in range(length):
                order = list(range(length))
                order.insert(0, order.pop(winner))
                self.assertEqual([promoted_rank(k, winner) for k in range(length)],
                                 [order.index(k) for k in range(length)])
        self.assertIsNone(promoted_rank(None, 2))

    def test_different_baselines_unreachable_and_wrong_to_wrong(self):
        result = paired_metrics([
            Outcome(0, 2, 0, 1, 0, True),
            Outcome(1, 2, 0, 0, 1, True),
            Outcome(2, 3, 7, 2, 3, True),
            Outcome(3, 3, None, None, None, True),
            Outcome(4, 4, 4, 6, 6, False),
        ])
        self.assertEqual(result["n"], 5)
        self.assertEqual(result["changed"], 4)
        self.assertEqual(result["changed_still_wrong"], 2)
        self.assertEqual(result["harm_per_change"], 0.25)
        self.assertEqual(result["proposed"]["missing"], 1)
        self.assertEqual(result["proposed"]["non_first_reachable"], 3)
        self.assertEqual(result["proposed"]["pages_reachable"], 1)
        self.assertEqual(result["vs_current"]["fixed"], 1)
        self.assertEqual(result["vs_current"]["harmed"], 1)
        self.assertEqual(result["vs_current"]["gain_95_pp"], (0, 0))
        self.assertEqual(result["vs_native"]["gain_pp"], -20)
        self.assertEqual(result["vs_native"]["entered_first_page"], 1)
        self.assertEqual(result["vs_native"]["left_first_page"], 1)

    def test_clustered_intervals_retain_event_denominators(self):
        rows = [Outcome(0, 1, 0, 0, 1, True),
                Outcome(1, 2, 1, 1, 0, True),
                Outcome(2, 2, 1, 1, 1, False)]
        result = paired_metrics(rows)
        self.assertEqual(result["vs_current"]["gain_pp"], 0)
        self.assertEqual(result["vs_current"]["gain_95_pp"], (-100, 50))
        self.assertEqual(result["vs_current"], result["vs_native"])

    def test_only_realizable_first_page_moves(self):
        for winner in (True, -1, 5, 6, 30):
            with self.assertRaises(ValueError):
                Outcome.from_move(0, 1, 6, 6, winner)
        for current, proposed in [(None, 0), (0, None), (0, 2), (3, 1),
                                  (1, 1), (4, 5), (5, 0), (7, 6)]:
            with self.assertRaises(ValueError):
                Outcome(0, 1, current, current, proposed, True)
        for current in (None, *range(10)):
            for winner in range(5):
                Outcome.from_move(0, 1, None, current, winner)
        with self.assertRaises(ValueError):
            paired_metrics([Outcome.from_move(0, 1, 0, 1, 2)], page_size=2)

    def test_undefined_and_invalid(self):
        row = Outcome(1, 0, None, 0, 0, False)
        result = paired_metrics([row])
        self.assertIsNone(result["harm_per_change"])
        self.assertIsNone(result["vs_current"]["gain_95_pp"])
        self.assertEqual(result["vs_native"]["recovered_target"], 1)
        for rows in ([], [row, row]):
            with self.assertRaises(ValueError):
                paired_metrics(rows)
        with self.assertRaises(ValueError):
            paired_metrics([row], page_size=0)
        with self.assertRaises(ValueError):
            Outcome(1, 0, 0, 1, 0, False)
        with self.assertRaises(ValueError):
            Outcome(1, 0, 0, 0, 0, True)
        for bad in (True, -1, 1.5):
            with self.assertRaises(ValueError):
                Outcome(1, 0, bad, 0, 0, False)
            with self.assertRaises(ValueError):
                promoted_rank(2, bad)
