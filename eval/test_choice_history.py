import unittest
from dataclasses import replace

if __package__:
    from .choice_history import Candidate, ChoiceHistory, Query
    from .keystroke_model import KeystrokeModel, _prefix_tree
else:
    from choice_history import Candidate, ChoiceHistory, Query
    from keystroke_model import KeystrokeModel, _prefix_tree


def menu(code="gongyuan", preceding="去", words=("公园", "公元")):
    return Query(code, preceding, tuple(Candidate(w, 0, len(code), "user_phrase", True)
                                       for w in words))


class ChoiceHistoryTest(unittest.TestCase):
    def test_only_original_leading_group(self):
        query = menu()
        a, b = query.page
        self.assertEqual(query.leading_words(), ("公园", "公元"))
        for other in (replace(b, start=1), replace(b, end=3), replace(b, exact=False),
                      replace(b, source_type="sentence"), replace(b, source_type="completion"),
                      replace(b, source_type="punct"), replace(b, text="abc")):
            mixed = replace(query, page=(a, other, b))
            self.assertEqual(mixed.leading_words(), ("公园",))
            self.assertFalse(ChoiceHistory().learn(mixed, other))
            self.assertFalse(ChoiceHistory().learn(mixed, b))
        self.assertEqual(replace(query, page=(a, a)).leading_words(), ())

    def test_unsupported_inputs(self):
        query = menu()
        for change in (dict(schema="other"), dict(at_end=False), dict(first_page=False),
                       dict(page=query.page * 3), dict(code="A"), dict(code="g" * 33),
                       dict(code=""), dict(code="gong'yuan"), dict(code="123"),
                       dict(code="é"), dict(preceding=None)):
            self.assertEqual(replace(query, **change).leading_words(), ())

    def test_no_choice_leakage_across_keys(self):
        history = ChoiceHistory(capacity=2, depth=2)
        a, b, c = menu(), menu("gy"), menu("gongy")
        self.assertFalse(history.learn(a, b.page[0]))
        for item in (0, 1, 0):
            self.assertTrue(history.learn(a, a.page[item]))
        self.assertEqual(history.choices(a.code), ("公元", "公园"))
        self.assertFalse(history.choices(b.code))
        for q in (b, c):
            self.assertTrue(history.learn(q, q.page[1]))
        self.assertEqual(history.choices(a.code), ())
        history.clear()
        self.assertEqual(history.choices(c.code), ())
        with self.assertRaises(ValueError):
            ChoiceHistory(depth=0)

    def test_hint_needs_support_context_and_current_first(self):
        history = ChoiceHistory()
        q, short = menu(), menu("gongy")
        for _ in range(6):
            self.assertFalse(history.early_hint(short))
            self.assertTrue(history.learn(q, q.page[0]))
        self.assertTrue(history.early_hint(short))
        self.assertFalse(history.early_hint(q))
        self.assertFalse(history.early_hint(menu("gy")))
        for change in (dict(preceding=""), dict(preceding="到"),
                       dict(page=short.page[::-1]), dict(undone=(q.code, "公园"))):
            self.assertFalse(history.early_hint(replace(short, **change)))
        history.learn(short, short.page[1])
        self.assertFalse(history.early_hint(short))
        history.clear()
        self.assertFalse(history.early_hint(short))

    def test_unknown_model_artifact_rejected_before_inference(self):
        from pathlib import Path
        from tempfile import TemporaryDirectory

        with TemporaryDirectory() as directory:
            (Path(directory) / "lm_step.ort").write_bytes(b"other revision")
            with self.assertRaises(ValueError):
                KeystrokeModel(directory, "8M")

    def test_shared_prefix_and_sibling_isolation(self):
        nodes, positions, parents, steps = _prefix_tree(
            [2, 3], [(5, 6), (5, 7, 8), (9, 6), (5,)])
        self.assertEqual(nodes, [2, 3, 5, 7, 9])
        self.assertEqual(positions, [0, 1, 2, 3, 2])
        self.assertEqual(parents, [-1, 0, 1, 2, 1])
        self.assertEqual(steps, [[1, 2], [1, 2, 3], [1, 4], [1]])
