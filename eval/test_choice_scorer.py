import unittest
from unittest.mock import Mock

if __package__:
    from .choice_history import Candidate, ChoiceHistory, Query
    from .choice_policy import UnsupportedCandidates, decide
    from .keystroke_model import KeystrokeModel, _prefix_tree
else:
    from choice_history import Candidate, ChoiceHistory, Query
    from choice_policy import UnsupportedCandidates, decide
    from keystroke_model import KeystrokeModel, _prefix_tree


class ChoiceScorerTest(unittest.TestCase):
    def test_context_free_discount_and_suffix_bound(self):
        model = object.__new__(KeystrokeModel)
        model.raw_scores = Mock(side_effect=[(-2., -3.), (-4., -8.)])
        options = ("苹果", "评估")
        self.assertEqual(model("去" + "买" * 24, options), (-1., -1.))
        self.assertEqual([c.args[0] for c in model.raw_scores.call_args_list],
                         ["买" * 24, ""])

    def test_prefix_walk_is_independent_of_other_siblings(self):
        for options in [[(1, 2, 3), (1, 3, 4), (3,), (3, 4, 5)],
                        [(3,), (3, 4, 5), (1, 2, 3), (1, 3, 4)]]:
            context = [7, 8, 9]
            nodes, positions, parents, steps = _prefix_tree(context, options)
            for text, row in zip(options, steps):
                for depth, index in enumerate(row):
                    self.assertEqual(positions[index], len(context) + depth - 1)
                    path = []
                    while index != -1:
                        path.append(nodes[index])
                        index = parents[index]
                    self.assertEqual(path[::-1], context + list(text[:depth]))

    def test_unknown_word_abstains_before_reporting_a_scored_decision(self):
        def unavailable(context, words):
            raise UnsupportedCandidates()

        items = tuple(Candidate(w, 0, 2, "phrase", True) for w in ("色", "涩"))
        q = Query("se", "变", items)
        result = decide(q, ChoiceHistory(), unavailable)
        self.assertEqual(result.reason, "unsupported_vocabulary")
        self.assertFalse(result.scored)
        self.assertEqual(result.winner, 0)

    def test_context_window_and_unsupported_undo_fail_closed(self):
        items = tuple(Candidate(w, 0, 2, "phrase", True) for w in ("色", "涩"))
        history = ChoiceHistory()
        scorer = Mock(return_value=(0, 0))
        for invalid in ("ab", (None, "色"), ("se", None), ("a", "1")):
            q = Query("se", "原色", items, undone=invalid)
            self.assertEqual(decide(q, history, scorer).winner, 0)
            self.assertFalse(history.learn(q, items[0]))
        scorer.assert_not_called()
        q = Query("se", "变" * 80, items)
        decide(q, history, scorer)
        self.assertEqual(scorer.call_args.args[0], "变" * 64)
        self.assertNotIn("变", repr(q))
        self.assertNotIn("色", repr(items))
