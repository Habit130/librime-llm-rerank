import importlib.util
import math
import unittest
from dataclasses import replace

if __package__:
    from .choice_cue import CueReplay
    from .choice_cue_model import FEATURES, CueModel, Example, fit
    from .test_choice_cue import END, KEY, NEXT, accept_all, confirm, train
else:
    from choice_cue import CueReplay
    from choice_cue_model import FEATURES, CueModel, Example, fit
    from test_choice_cue import END, KEY, NEXT, accept_all, confirm, train


def example(event=3):
    return Example(event, 1, (1.,) + (0.,) * (len(FEATURES) - 1), True, True, 3, False)


class ChoiceCueModelTest(unittest.TestCase):
    def test_train_only_on_settled_observations(self):
        s = CueReplay()
        train(s)
        self.assertEqual(s.begin(1, 1, previous_withdrawn=False), ())
        self.assertIsNone(s.consider(KEY))
        self.assertIsNone(s.consider(NEXT))
        confirm(s)
        rows = s.begin(2, 1, previous_withdrawn=False)
        self.assertEqual(len(rows), 1)
        r = rows[0]
        self.assertTrue(r.correct and r.visible and not r.withdrawn)
        self.assertEqual((r.event, r.lead, r.remaining), (1, 1, 3))
        self.assertNotIn("公园", repr(r))
        self.assertTrue(all(isinstance(x, float) for x in r.features))

    def test_missed_and_retracted_examples(self):
        for miss, withdrawn in ((True, False), (False, True)):
            s = CueReplay()
            train(s)
            s.begin(1, 1, previous_withdrawn=False)
            s.consider(KEY)
            if not miss:
                s.consider(NEXT)
            confirm(s, rank=1)
            row, = s.begin(2, 1, previous_withdrawn=withdrawn)
            self.assertEqual((row.visible, row.correct, row.withdrawn),
                             (not miss, False, withdrawn))

    def test_model_scope_and_decision_boundaries(self):
        row = example()
        model = accept_all(before=4)
        self.assertFalse(model.accepts(3, row.features))
        self.assertTrue(model.accepts(4, row.features))
        self.assertFalse(model.accepts(4, (float("nan"),)))
        for i, cut in enumerate((0., 0., math.log(19.))):
            weights = list(model.weights)
            weights[i] = (cut,) + weights[i][1:]
            self.assertFalse(CueModel(1, 4, tuple(weights)).accepts(4, row.features))
        for settings in (dict(lead=2, model=model), dict(context_rule=True, model=model),
                         dict(lead=0), dict(lead=True), dict(capacity=0), dict(depth=False)):
            with self.assertRaises(ValueError):
                CueReplay(**settings)

    def test_no_future_rows_including_pending_feedback(self):
        a, b = example(2), example(3)
        # Feedback for event 3 arrives at event 4, already outside this fit.
        for rows in ((), (a, b), (example(4),), (replace(a, lead=2),), (a, example(1))):
            with self.assertRaises(ValueError):
                fit(rows, before_event=4, lead=1)

    def test_nonfinite_and_malformed_vectors(self):
        row = example()
        for v in ((), (float("nan"),) + row.features[1:],
                  row.features[1:] + (float("inf"),), (True,) * len(FEATURES)):
            with self.assertRaises(ValueError):
                replace(row, features=v)
            with self.assertRaises(ValueError):
                CueModel(1, 4, (v,) * 3)
        with self.assertRaises(ValueError):
            replace(row, visible=False)
        with self.assertRaises(ValueError):
            replace(row, remaining=-1)

    @unittest.skipUnless(importlib.util.find_spec("numpy"), "optional offline training dependency")
    def test_fit_intercepts_for_three_distinct_populations(self):
        # Four useful, three long opportunities and one expired observation.
        # Only active observations with a visible check enter the accuracy fit.
        rows = [example(i) for i in range(8)]
        rows[3] = replace(rows[3], remaining=1)
        rows[4] = replace(rows[4], remaining=0)
        rows[5] = replace(rows[5], withdrawn=True)
        rows[6] = replace(rows[6], correct=False)
        rows[7] = replace(rows[7], visible=False, correct=False)
        model = fit(rows, before_event=9, lead=1)
        for w, expected in zip(model.weights, (4 / 8, 3 / 8, 5 / 6), strict=True):
            self.assertAlmostEqual(1. / (1. + math.exp(-w[0])), expected, places=5)
            self.assertFalse(any(w[1:]))
        with self.assertRaises(ValueError):
            fit(rows[:4], before_event=9, lead=1)

    @unittest.skipUnless(importlib.util.find_spec("numpy"), "optional offline training dependency")
    def test_near_stationary_fit_checks_gradient_when_loss_rounds_up(self):
        # Mirror two feature values so the intercept is zero. At the
        # solution, the improvement can round away before the gradient does.
        rows = []
        for i in range(100):
            x = (1., 50. if i < 50 else -50.) + (0.,) * (len(FEATURES) - 2)
            rows.append(replace(example(i), features=x, correct=i < 8 or i >= 58))
        model = fit(rows, before_event=101, lead=1)
        for w in model.weights:
            self.assertAlmostEqual(w[0], 0., places=10)
            p = 1. / (1. + math.exp(-50. * w[1]))
            self.assertLess(abs(100. * (50. * p - 8.) + 4. * w[1]), 1e-6)
            self.assertFalse(any(w[2:]))

    def test_terminal_page_supplies_visibility_without_triggering_a_cue(self):
        for visit_last in (False, True):
            s = CueReplay()
            train(s)
            s.begin(1, 1, previous_withdrawn=False)
            self.assertIsNone(s.consider(KEY))
            if visit_last:
                self.assertIsNone(s.consider(NEXT))
            confirm(s, NEXT, rank=1)
            row, = s.begin(2, 1, previous_withdrawn=False)
            self.assertTrue(row.visible)
            self.assertFalse(row.correct)
            self.assertEqual(row.remaining, 0)
