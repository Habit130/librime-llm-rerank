from dataclasses import replace
import importlib.util
import unittest

if __package__:
    from .choice_context import ContextHistory, Ready, propose, RANK_NAMES
    from .choice_context_fit import observation, fit
    from .test_choice_context import frame, zero
else:
    from choice_context import ContextHistory, Ready, propose, RANK_NAMES
    from choice_context_fit import observation, fit
    from test_choice_context import frame, zero


def examples(count):
    h = ContextHistory()
    for i in range(count):
        yield observation(frame(i, code="gong"), h, settled_by=i + 1, ended=False)
        yield observation(frame(i), h, settled_by=i + 1, ended=True, target=i % 2,
                          pair=((-9., -.1) if i % 2 else (-.1, -9.), (0., 0.)))


class TestFit(unittest.TestCase):
    def setUp(self):
        self.a, self.b, self.c, self.d = examples(2)

    def test_invalid_labels(self):
        for attrs in (dict(ended=False), dict(target=None), dict(target=True),
                      dict(target=2), dict(design=self.b.design[:1]),
                      dict(design=self.b.design * 3), dict(design=((1.,), (2.,))),
                      dict(stopping=(0.,) * len(self.b.stopping)),
                      dict(stopping=(1., float("nan")) + self.b.stopping[2:]),
                      dict(event=True), dict(settled_by=-1), dict(settled_by=0), dict(step=0), dict(step=33)):
            with self.assertRaises(ValueError):
                replace(self.b, **attrs)
        self.assertNotIn("公园", repr(self.b))

    def test_bad_order_and_boundaries(self):
        a, b, c, d = self.a, self.b, self.c, self.d
        for batch in ([], [b], [a, c], [a, a, b], [b, a], [a, b, a], [c, b],
                      [c, d, a, b], [a, b, c, replace(d, settled_by=3)],
                      [a, replace(b, settled_by=2)], [a, b, replace(c, event=2, settled_by=3)]):
            with self.assertRaises(ValueError):
                fit(batch, before_event=3)
        for cut in (0, False, -1, 1.5, 1):
            with self.assertRaises(ValueError):
                fit([a, b, c, d], before_event=cut)
        with self.assertRaises(ValueError):
            fit([a, b, replace(c, settled_by=3)], before_event=3)

    def test_bad_training_coverage_and_score_shape(self):
        h = ContextHistory()
        for f in (frame(context=""), frame(schema="other"), frame(words=("公园",)),
                  frame(code="gy"), frame(first_page=False)):
            with self.assertRaises(ValueError):
                observation(f, h, settled_by=3, ended=False)
        for target, pair in ((1, None), (None, ((0., 0.), (0., 0.))),
                             (0, ((0., 0.), (0.,))), (1, ((float("inf"), 0.), (0., 0.)))):
            with self.assertRaises(ValueError):
                observation(frame(), h, settled_by=3, ended=True, target=target, pair=pair)
        row = observation(frame(), h, settled_by=3, ended=True)
        self.assertEqual(row.design, ())
        self.assertIsNone(row.target)

    @unittest.skipUnless(importlib.util.find_spec("numpy"), "NumPy is optional")
    def test_rank_fit_uses_observed_competition_only(self):
        m = fit(examples(100), before_event=101)
        self.assertEqual(m.before_event, 101)
        self.assertGreater(m.ranking[RANK_NAMES.index("source")], 0)
        h = ContextHistory()
        f = frame(event=101)
        background = Ready(f, (0., 0.))
        local = lambda *_: ((-9., -.1), (0., 0.))
        self.assertEqual(propose(f, h, m, background, local).winner, 1)
        self.assertEqual(propose(f, h, m, background, zero).winner, 0)
        earlier = frame(event=100)
        self.assertFalse(propose(earlier, h, m, Ready(earlier, (0., 20.)), local).scored)
        short = frame(event=101, code="gong")
        self.assertEqual(propose(short, h, m, Ready(short, (0., 20.)), local).reason,
                         "keep_typing")

    @unittest.skipUnless(importlib.util.find_spec("numpy"), "NumPy is optional")
    def test_three_way_label_and_permutation(self):
        h = ContextHistory()
        raw = ((-.2, -6., -3.), (0., 0., -.2))
        one = [self.a]
        two = [self.a]
        for i in range(1, 30):
            f = frame(i, words=("公元", "公园", "宫苑"))
            one.append(observation(f, h, settled_by=i + 1, ended=True, target=0, pair=raw))
            other = frame(i, words=("公元", "宫苑", "公园"))
            pair = tuple(tuple(row[j] for j in (0, 2, 1)) for row in raw)
            two.append(observation(other, h, settled_by=i + 1, ended=True, target=0, pair=pair))
        x = fit(one, before_event=31)
        y = fit(two, before_event=31)
        self.assertGreater(x.ranking[RANK_NAMES.index("source")], 0)
        self.assertGreater(y.ranking[RANK_NAMES.index("source")], 0)


if __name__ == "__main__":
    unittest.main()
