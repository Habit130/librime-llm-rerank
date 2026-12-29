import unittest
from dataclasses import replace

if __package__:
    from .choice_history import Candidate, Query
    from .choice_cue import CueReplay, Signal
    from .choice_cue_model import FEATURES, CueModel
else:
    from choice_history import Candidate, Query
    from choice_cue import CueReplay, Signal
    from choice_cue_model import FEATURES, CueModel


def frame(code, top="公园", other="公元", context="去"):
    return Query(code, context, tuple(Candidate(text, 0, len(code), "phrase", True)
                                      for text in (top, other)))


KEY = frame("gong", "工", "公")
NEXT = frame("gongy")
END = frame("gongyuan")


def confirm(stream, query=END, rank=0, followed=False):
    stream.finish(query, rank=rank, selected=query.page[rank].text, followed=followed)


def train(stream, event=0, session=1, rank=0, previous=False):
    stream.begin(event, session, previous_withdrawn=previous)
    stream.consider(KEY)
    stream.consider(NEXT)
    confirm(stream, rank=rank)


def accept_all(lead=1, before=0):
    high = (5.,) + (0.,) * (len(FEATURES) - 1)
    return CueModel(lead, before, (high,) * 3)


class ChoiceCuesTest(unittest.TestCase):
    def setUp(self):
        self.stream = CueReplay(context_rule=True)

    def prepare(self):
        train(self.stream)
        self.stream.begin(1, 1, previous_withdrawn=False)
        notice = self.stream.consider(KEY)
        self.assertIsInstance(notice, Signal)
        self.assertEqual(notice.kind, "prepare")
        self.assertNotIn("公园", repr(notice))
        self.assertTrue(self.stream.delivered(notice, KEY))
        self.assertFalse(self.stream.delivered(notice, KEY))

    def check(self):
        result = self.stream.consider(NEXT)
        self.assertEqual(result.kind, "check")
        self.assertTrue(self.stream.delivered(result, NEXT))

    def test_proposed_delivered_checked_then_followed(self):
        self.prepare()
        self.check()
        confirm(self.stream, NEXT, followed=True)
        self.stream.begin(2, 1, previous_withdrawn=False)
        self.assertIsNotNone(self.stream.consider(KEY))
        # Neither a shortened form nor a second observation was learned.
        self.assertEqual(len(self.stream._history[KEY.code]), 1)
        self.assertEqual(len(self.stream._history[NEXT.code]), 1)

    def test_ambiguous_compliance_is_not_fresh_support(self):
        self.prepare()
        self.check()
        confirm(self.stream)
        self.stream.begin(2, 1, previous_withdrawn=False)
        self.assertEqual(len(self.stream._history[KEY.code]), 1)

    def test_no_acknowledgement_no_later_choice(self):
        train(self.stream)
        self.stream.begin(1, 1, previous_withdrawn=False)
        notice = self.stream.consider(KEY)
        self.assertFalse(self.stream.delivered(Signal("prepare"), KEY))
        self.assertIsNone(self.stream.consider(NEXT))
        self.assertFalse(self.stream.delivered(notice, KEY))
        with self.assertRaises(ValueError):
            confirm(self.stream, NEXT, followed=True)
        confirm(self.stream, NEXT)
        self.stream.begin(2, 1, previous_withdrawn=False)
        self.assertFalse(self.stream._veto)

    def test_missing_confirmation_acknowledgement(self):
        self.prepare()
        self.assertEqual(self.stream.consider(NEXT).kind, "check")
        with self.assertRaises(ValueError):
            confirm(self.stream, NEXT, followed=True)

    def test_candidate_must_still_be_first_and_exact(self):
        for q in (frame("gongy", "公元", "公园"),
                  replace(NEXT, page=(replace(NEXT.page[0], end=4),)),
                  replace(NEXT, page=(replace(NEXT.page[0], exact=False),)),
                  replace(NEXT, page=(replace(NEXT.page[0], source_type="sentence"),)),
                  replace(NEXT, page=()), frame("gongy", "公园", "公园")):
            self.setUp()
            self.prepare()
            self.assertIsNone(self.stream.consider(q))
            self.assertIsNone(self.stream.consider(frame("gongyu")))

    def test_page_change_consumes_signal(self):
        self.prepare()
        result = self.stream.consider(NEXT)
        self.assertFalse(self.stream.delivered(result, frame("gongy", "公元", "公园")))
        self.assertFalse(self.stream.delivered(result, NEXT))
        with self.assertRaises(ValueError):
            confirm(self.stream, NEXT, followed=True)

    def test_expired_and_new_session(self):
        self.prepare()
        self.check()
        self.stream.consider(END)
        with self.assertRaises(ValueError):
            confirm(self.stream, END, followed=True)
        confirm(self.stream, END)
        self.stream.begin(2, 1, previous_withdrawn=False)
        stale = self.stream.consider(KEY)
        confirm(self.stream, END)
        self.stream.begin(3, 2, previous_withdrawn=False)
        self.assertFalse(self.stream.delivered(stale, KEY))

    def test_no_learning_across_unknown_boundaries(self):
        for event, session, undone in ((2, 1, False), (1, 2, False), (1, 1, True)):
            s = CueReplay(context_rule=True)
            train(s)
            s.begin(event, session, previous_withdrawn=undone)
            self.assertIsNone(s.consider(KEY))
            self.assertFalse(s._history)

    def test_conflict_in_same_context_blocks_rule(self):
        train(self.stream)
        train(self.stream, 1, rank=1)
        self.stream.begin(2, 1, previous_withdrawn=False)
        self.assertIsNone(self.stream.consider(KEY))

    def test_withdrawn_confirmation_needs_six_new_opportunities(self):
        self.prepare()
        self.check()
        confirm(self.stream, NEXT, followed=True)
        for i in range(2, 8):
            self.stream.begin(i, 1, previous_withdrawn=i == 2)
            self.assertIsNone(self.stream.consider(KEY))
            self.stream.consider(NEXT)
            confirm(self.stream)
        self.stream.begin(8, 1, previous_withdrawn=False)
        self.assertEqual(self.stream.consider(KEY).kind, "prepare")

    def test_prior_choice_needs_a_shorter_confirmable_code(self):
        for earlier in (END, frame("gongy", "公元", "公园"), frame("gongy", "公", "工")):
            s = CueReplay(model=accept_all())
            s.begin(0, 1, previous_withdrawn=False)
            s.consider(earlier)
            confirm(s)
            s.begin(1, 1, previous_withdrawn=False)
            self.assertIsNone(s.consider(KEY))

    def test_misses_and_privacy_reset(self):
        self.prepare()
        self.stream.finish(NEXT, rank=None, selected=None, followed=False)
        self.stream.begin(2, 1, previous_withdrawn=False)
        self.assertIsNone(self.stream.consider(KEY))
        self.assertTrue(self.stream._veto)
        self.stream.clear()
        self.assertFalse(self.stream._history)
        self.assertFalse(self.stream._veto)
        self.stream.begin(0, 1, previous_withdrawn=False)
        self.assertIsNone(self.stream.consider(KEY))

    def test_boundaries_and_scope(self):
        for q in (replace(KEY, schema="other"), replace(KEY, first_page=False),
                  replace(KEY, at_end=False), replace(KEY, preceding=""),
                  replace(KEY, preceding="甲" * 65), replace(KEY, undone=("gong", "工")),
                  replace(KEY, appended_undo=True), replace(KEY, code="1"),
                  replace(KEY, page=(None,)), replace(KEY, page=KEY.page * 3)):
            s = CueReplay(model=accept_all())
            train(s)
            s.begin(1, 1, previous_withdrawn=False)
            self.assertIsNone(s.consider(q))

    def test_inconsistent_stream_and_wrong_offset(self):
        for q in (replace(NEXT, preceding="换"), frame("go"), KEY, frame("gongyu")):
            self.setUp()
            self.prepare()
            self.assertIsNone(self.stream.consider(q))
            with self.assertRaises(ValueError):
                confirm(self.stream, NEXT, followed=True)

    def test_distinct_two_letter_horizon(self):
        s = CueReplay(model=accept_all(2), lead=2)
        train(s)
        s.begin(1, 1, previous_withdrawn=False)
        start = frame("gon", "公", "工")
        self.assertTrue(s.delivered(s.consider(start), start))
        self.assertIsNone(s.consider(KEY))
        self.assertEqual(s.consider(NEXT).kind, "check")

    def test_capacity_and_depth(self):
        s = CueReplay(capacity=4, depth=2)
        for i in range(5):
            train(s, i)
        self.assertLessEqual(len(s._history), 4)
        self.assertTrue(all(len(bucket) <= 2 for bucket in s._history.values()))

    def test_unordered_and_malformed_completion(self):
        train(self.stream)
        with self.assertRaises(ValueError):
            self.stream.begin(0, 1, previous_withdrawn=False)
        self.stream.begin(1, 1, previous_withdrawn=False)
        with self.assertRaises(ValueError):
            self.stream.begin(2, 1, previous_withdrawn=False)
        for rank, text in ((0, "不同"), (True, "公园"), (-1, "公园"),
                           (None, "公园"), (3, "公园")):
            with self.assertRaises(ValueError):
                self.stream.finish(END, rank=rank, selected=text, followed=False)
        confirm(self.stream)
        with self.assertRaises(ValueError):
            self.stream.consider(KEY)

    def test_only_veto_survives_a_page_change_after_notice(self):
        changed = frame("gongy", "公元", "公园")
        for case in ("delivery", "commit", "invalid", "withdrawal"):
            with self.subTest(case=case):
                self.setUp()
                self.prepare()
                s = self.stream
                if case == "delivery":
                    self.assertFalse(s.delivered(s.consider(NEXT), changed))
                    s.finish(changed, rank=None, selected=None, followed=False)
                elif case in ("commit", "withdrawal"):
                    self.check()
                    confirm(s, changed)
                else:
                    self.assertIsNone(s.consider(KEY))
                    confirm(s)
                self.assertFalse(s._veto)
                self.assertEqual(s.begin(2, 1, previous_withdrawn=case == "withdrawal"), ())
                self.assertEqual(len(s._history[KEY.code]), 1)
                self.assertIsNone(s.consider(KEY))
                s.consider(NEXT)
                confirm(s)
                for i in range(3, 8):
                    s.begin(i, 1, previous_withdrawn=False)
                    self.assertIsNone(s.consider(KEY))
                    s.consider(NEXT)
                    confirm(s)
                s.begin(8, 1, previous_withdrawn=False)
                self.assertEqual(s.consider(KEY).kind, "prepare")

    def test_invalid_notice_is_discarded_at_unknown_boundary(self):
        for event, session in ((3, 1), (2, 2)):
            self.setUp()
            self.prepare()
            self.check()
            confirm(self.stream, frame("gongy", "公元", "公园"))
            self.stream.begin(event, session, previous_withdrawn=False)
            self.assertEqual(self.stream.consider(KEY).kind, "prepare")
            self.assertEqual(len(self.stream._history[KEY.code]), 1)

    def test_same_code_requires_the_whole_page_even_without_following(self):
        tail = Candidate("工", 0, 1, "sentence", False)
        end = replace(END, page=END.page + (tail,))
        changes = (
            replace(end, page=END.page + (replace(tail, text="公"),)),
            replace(end, page=END.page + (replace(tail, start=False),)),
            replace(end, page=(replace(end.page[0], source_type="user_phrase"),)
                    + end.page[1:]),
            END,
        )
        for changed in changes:
            self.assertEqual(end.leading_words(), changed.leading_words())
            for mode in ("collect", "prepare", "check"):
                with self.subTest(mode=mode, changed=changed.page):
                    s = CueReplay(context_rule=mode != "collect")
                    train(s)
                    s.begin(1, 1, previous_withdrawn=False)
                    prepare = s.consider(KEY)
                    if mode != "collect":
                        self.assertTrue(s.delivered(prepare, KEY))
                    check = s.consider(NEXT)
                    if mode == "check":
                        self.assertTrue(s.delivered(check, NEXT))
                    s.consider(end)
                    confirm(s, changed)
                    self.assertEqual(s.begin(2, 1, previous_withdrawn=False), ())
                    self.assertEqual(len(s._history[KEY.code]), 1)
                    self.assertEqual(KEY.code in s._veto, mode != "collect")
                    self.assertIsNone(s.consider(KEY))

    def test_changed_source_on_check_is_not_confirmation(self):
        self.prepare()
        self.check()
        changed = replace(NEXT, page=(replace(NEXT.page[0], source_type="user_phrase"),
                                      NEXT.page[1]))
        with self.assertRaises(ValueError):
            confirm(self.stream, changed, followed=True)
        confirm(self.stream, changed)
        self.stream.begin(2, 1, previous_withdrawn=False)
        self.assertIsNone(self.stream.consider(KEY))
