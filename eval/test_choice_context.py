import math
import unittest
from dataclasses import replace

if __package__:
    from .choice_context import (ContextHistory, ContextModel, Frame, Pending, Ready,
                                 RANK_NAMES, STOP_NAMES, propose)
    from .choice_history import Candidate, Query
    from .choice_policy import UnsupportedCandidates
else:
    from choice_context import (ContextHistory, ContextModel, Frame, Pending, Ready,
                                RANK_NAMES, STOP_NAMES, propose)
    from choice_history import Candidate, Query
    from choice_policy import UnsupportedCandidates


def frame(event=2, code="gongyuan", words=("公元", "公园"), context="去", **kwargs):
    page = tuple(Candidate(w, 0, len(code), "phrase", True) for w in words)
    return Frame(event, Query(code, context, page, **kwargs), (1.,) * len(page))


def model(start=1, intercept=0., **rank):
    return ContextModel(start, (intercept,) + (0.,) * (len(STOP_NAMES) - 1),
                        tuple(rank.get(k, 0.) for k in RANK_NAMES))


def zero(context, words):
    return ((0.,) * len(words),) * 2


class TestContext(unittest.TestCase):
    def setUp(self):
        self.h = ContextHistory()
        self.f = frame()
        self.m = model()
        self.seen = 0

    def call(self, f=None, values=(0., 10.), weights=None, **kwargs):
        f = f or self.f

        def local(context, words):
            self.seen += 1
            self.arguments = context, words
            return zero(context, words)

        return propose(f, self.h, weights or self.m, Ready(f, values), local, **kwargs)

    def test_exact_operands_and_no_text_in_result(self):
        decision = self.call()
        self.assertEqual(decision.winner, 1)
        self.assertEqual(self.seen, 1)
        self.assertEqual(self.arguments, ("去", ("公元", "公园")))
        for value in (decision, self.f, self.m, self.h, Pending(self.f), Ready(self.f, (1., 2.))):
            for text in ("公园", "gongyuan", "去"):
                self.assertNotIn(text, repr(value))

    def test_cost_sensitive_threshold_and_comparison(self):
        self.assertEqual(self.call(values=(0., 5.)).winner, 0)
        self.assertEqual(self.call(values=(0., 5.), margin=1.5).winner, 1)
        self.assertEqual(self.call(values=(0., 5.01)).winner, 1)
        for invalid in (1., 0., -1., True, math.nan, math.inf):
            self.assertEqual(self.call(margin=invalid).winner, 0)

    def test_runner_includes_other_challengers(self):
        q = frame(words=("公元", "公园", "宫苑"))
        self.assertEqual(self.call(q, (0., 30., 30.)).winner, 0)
        self.assertEqual(self.call(q, (0., 30., 35.)).winner, 0)
        self.assertEqual(self.call(q, (0., 30., 35.1)).winner, 2)

    def test_extra_context_only_for_an_ordinary_single_character_leader(self):
        short = frame(code="li", words=("里", "力"))
        values = (0., 2.8)
        self.assertEqual(self.call(short, values, margin=1.5).winner, 0)
        self.assertEqual(self.call(short, values, margin=1.5, single_context_weight=.6).winner, 1)
        self.assertEqual(self.call(self.f, values, margin=1.5, single_context_weight=.6).winner, 0)
        retry = frame(code="li", words=("里", "力"), undone=("li", "里"))
        self.assertEqual(self.call(retry, (0., .46), single_context_weight=.6).winner, 0)
        for weight in (None, 1., "0.6", True, math.nan):
            self.assertEqual(self.call(short, values, single_context_weight=weight).reason, "invalid_input")

    def test_cheap_exclusions_do_not_call_local_model(self):
        self.assertEqual(self.call(weights=model(intercept=-4.)).reason, "keep_typing")
        self.assertFalse(self.call(values=(.5, 0.)).scored)
        self.assertFalse(self.call(frame(event=0)).scored)
        self.assertFalse(self.call(frame(code="gj")).scored)
        self.assertFalse(self.call(frame(context="")).scored)
        for source in ("completion", "sentence", "raw"):
            q = self.f.query
            changed = replace(q, page=(q.page[0], replace(q.page[1], source_type=source)))
            self.assertEqual(self.call(replace(self.f, query=changed)).winner, 0)
        for q in (frame(words=("公园",)), frame(words=("公园", "公园")),
                  frame(code=""), frame(schema="other"), frame(at_end=False),
                  frame(first_page=False), frame(context="去" * 65)):
            self.assertEqual(self.call(q).winner, 0)
        self.assertEqual(self.seen, 0)

    def test_metadata_and_previous_frame(self):
        for xs in ((), (True, 0.), ("", ""), (1., math.inf), (math.nan, 1.), [1., 1.]):
            self.assertEqual(self.call(replace(self.f, qualities=xs)).winner, 0)
        for q in (frame(code="gong"), frame(code="gongyua", context="到"),
                  frame(code="gongyua", at_end=False), frame(event=1, code="gongyua")):
            self.assertEqual(self.call(replace(self.f, previous=q)).winner, 0)
        self.assertEqual(self.seen, 0)
        good = replace(self.f, previous=frame(code="gongyua"))
        self.assertEqual(self.call(good).winner, 1)
        self.assertTrue(self.h.stopping_features(good)["kept"])

    def test_prior_and_undo(self):
        f = frame(context="去公元", undone=("gongyuan", "公元"), appended_undo=True)
        self.assertEqual(self.call(f, (0., .5)).winner, 0)
        self.assertEqual(self.call(f, (0., .6), model(intercept=-7.)).winner, 1)
        self.assertEqual(self.arguments[0], "去")
        self.assertTrue(self.h.ranking_features(f)[0]["undone"])
        other = frame(undone=("gong", "工"))
        self.assertEqual(self.call(other, (0., .6)).winner, 0)
        bad = frame(undone=("gong", "工"), appended_undo=True)
        self.assertEqual(self.call(bad).winner, 0)

    def test_only_same_request_and_healthy_pending_can_use_retry_path(self):
        f = frame(undone=("gongyuan", "公元"))
        stale = frame(undone=("gongyuan", "公元"))
        for evidence in (None, "error", Pending(stale), Ready(stale, (0., 40.)),
                         Ready(f, (40.,)), Ready(f, (True, 30.)),
                         Ready(f, (0., 1001.)), Ready(f, (0., math.nan))):
            d = propose(f, self.h, self.m, evidence, zero)
            self.assertEqual(d.winner, 0)
            self.assertFalse(d.scored)
        for evidence in (Pending(f), Ready(f, (0., 20.))):
            result = propose(f, self.h, self.m, evidence, zero)
            self.assertEqual((result.reason, result.winner, result.scored), ("retry", 1, True))
        self.assertEqual(propose(self.f, self.h, self.m, Pending(self.f), zero).winner, 0)

    def test_bad_local_scores_preserve_order_in_both_paths(self):
        f = frame(undone=("gongyuan", "公元"))

        def error(*args):
            raise RuntimeError("公园")

        def oov(*args):
            raise UnsupportedCandidates("公园")

        for view in (Pending(f), Ready(f, (0., 20.))):
            with self.subTest(worker=type(view).__name__, case="unsupported"):
                result = propose(f, self.h, self.m, view, oov)
                self.assertEqual((result.reason, result.winner, result.scored),
                                 ("unsupported_vocabulary", 0, False))
                self.assertNotIn("公园", repr(result))

        for failed in (error, None, lambda *_: (),
                       lambda *_: ((math.nan, 0.), (0., 0.)),
                       lambda *_: ((-1., 2.), (0., math.inf)),
                       lambda *_: ((0., 0.), (True, 1.)),
                       lambda *_: ((0., 0.), (1.,)), lambda *_: ((-1e7, 0.), (1., 1.))):
            for view in (Pending(f), Ready(f, (0., 20.))):
                d = propose(f, self.h, self.m, view, failed)
                self.assertEqual(d.winner, 0)
                self.assertNotIn("公园", repr(d))

    def test_model_and_training_limits(self):
        for before in (-1, True, 1.5):
            with self.assertRaises(ValueError):
                model(start=before)
        for bad in (True, math.nan, -math.inf, 1e12):
            with self.assertRaises(ValueError):
                model(first=bad)
        with self.assertRaises(ValueError):
            replace(self.m, stopping=self.m.stopping[:-1])
        self.assertFalse(self.call(weights=model(start=3)).scored)
        self.assertEqual(self.call(weights=model(start=2)).winner, 1)

    def test_clipping_local_terms_and_raw_quality(self):
        f = self.f
        pair = ((-100., 10.), (-40., -1.))
        reply = Ready(f, (0., 0.))
        fn = lambda *_: pair
        # Clipped differences are 16 and 19.
        self.assertEqual(propose(f, self.h, model(source=1., prior=-1.), reply, fn).winner, 0)
        self.assertEqual(propose(f, self.h, model(source=1., prior=-.5), reply, fn).winner, 1)
        f = replace(f, qualities=(1., .25))
        self.assertEqual(self.call(f, (0., 6.), model(quality=1.)).winner, 0)

    def test_history_before_selection_and_reset(self):
        q = self.f.query
        h = self.h
        self.assertEqual(self.call(values=(0., 0.), weights=model(last=3.)).winner, 0)
        for event, rank, text in ((True, 0, "公元"), (-1, 0, "公元"), (1, True, "公园"),
                                  (1, 1, "公元"), (1, 5, "工")):
            with self.assertRaises(ValueError):
                h.observe(event, q, rank, text)
        h.observe(2, q, 1, "公园")
        with self.assertRaises(ValueError):
            h.observe(2, q, 1, "公园")
        self.assertFalse(self.call().scored)
        view = frame(event=3)
        x = h.ranking_features(view)
        self.assertGreater(x[1]["mass"], x[0]["mass"])
        self.assertGreater(x[1]["after1"], x[0]["after1"])
        self.assertGreater(x[1]["confirmed"], 0)
        self.assertGreater(x[0]["prior_wrong"], 0)
        self.assertEqual(self.call(view, (0., 0.), model(last=3.)).winner, 1)
        h.clear()
        self.assertEqual(self.call(view, (0., 0.), model(last=3.)).winner, 0)

    def test_retention_and_prefix_continuation(self):
        h = ContextHistory(capacity=2, depth=2)
        for i, code in enumerate(("gong", "gong", "yuan", "shijian")):
            h.observe(i, frame(code=code).query, 0, "公元")
        self.assertFalse(h._choices.choices("gong"))
        self.assertLessEqual(len(h._prefix), 2)
        self.assertLessEqual(len(h._same), 2)
        for i in range(2):
            self.h.observe(i, self.f.query, 1, "公园")
        self.assertEqual(self.call(frame(code="gong")).reason, "continuation")
        self.assertEqual(self.seen, 0)
        # Independent evidence that the shorter spelling is sometimes final.
        self.h.observe(2, frame(code="gong").query, 0, "公元")
        self.assertEqual(self.call(frame(event=3, code="gong")).winner, 1)


if __name__ == "__main__":
    unittest.main()
