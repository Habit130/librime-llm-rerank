import json
import os
import sys
import tempfile
import threading
import unittest
from unittest import mock
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT), str(ROOT / "choice")]

import service as scorer  # noqa: E402
from eval.choice_context import RANK_NAMES, STOP_NAMES, ContextModel  # noqa: E402


def encode(text):
    return text.encode().hex() or "-"


def request(serial, attempt=1, code="gongyuan", words=("公元", "公园"), context="去",
            session=1, previous=0, rank=-1, undo=0):
    fields = [f"{encode(word)},phrase,1" for word in words]
    head = [serial, session, attempt, previous, rank, undo, encode(context), code]
    return (" ".join(map(str, head + fields)) + "\n").encode()


class Background:
    """Prefers one word once it is allowed to finish reading."""

    def __init__(self, favorite="公园"):
        self.favorite = favorite
        self.allowed = threading.Event()
        self.allowed.set()
        self.contexts = []
        self.started = threading.Event()

    def read(self, context, *, cancelled=None):
        self.contexts.append(context)
        self.started.set()
        self.allowed.wait(5)
        return context

    def scores(self, state, words):
        return tuple(20. if word == self.favorite else 0. for word in words)


class ServiceTest(unittest.TestCase):
    def setUp(self):
        self.background = Background()
        self.foreground = []

        def foreground(context, words):
            self.foreground.append(context)
            return (0.,) * len(words)

        profile = ContextModel(100, (0.,) * len(STOP_NAMES), (0.,) * len(RANK_NAMES))
        self.service = scorer.Service(profile, foreground, self.background)

    def settle(self):
        reader = self.service._background
        for _ in range(500):
            with reader._changed:
                if reader._active in reader._results:
                    return
            threading.Event().wait(.01)
        self.fail("The background reader did not finish")

    def prepare(self, context, session=1):
        self.service.prepare(f"W {session} {encode(context)}\n".encode())

    def preview(self, serial, word, notice):
        self.service.preview(f"F {serial} {encode(word)}\n".encode(), notice)

    def refine(self, serial, notice):
        self.service.refine(f"R {serial}\n".encode(), notice)

    def test_refinement_prepares_the_next_clause_once(self):
        done = threading.Event()
        replies = []

        def notice(serial):
            replies.append(serial)
            done.set()

        self.service.step(request(1, context=""))
        self.refine(1, notice)  # no first read
        self.preview(1, "公园", notice)
        self.assertTrue(done.wait(3))
        done.clear()
        self.refine(2, notice)  # not this frame
        self.refine(1, notice)
        self.refine(1, notice)
        self.assertTrue(done.wait(3))
        self.assertEqual([1, scorer.REFINED | 1], replies)
        self.assertEqual(["公园", "公元", "公园，", "公园。"], self.background.contexts)
        self.prepare("公园")
        self.assertEqual(1, self.service.step(request(2, attempt=2, context="公园，")))
        self.assertEqual(4, len(self.background.contexts))
        self.assertEqual((), self.service._history._choices.choices("gongyuan"))
        self.service.step(request(3, attempt=3, context="公园。"))
        self.settle()
        self.assertEqual(5, len(self.background.contexts))

    def test_a_different_commit_or_session_drops_the_clause_cache(self):
        for i in (1, 3):
            done = threading.Event()
            self.service.step(request(i, attempt=i, context=""))
            self.preview(i, "公园", lambda serial: done.set())
            self.assertTrue(done.wait(3))
            done.clear()
            self.refine(i, lambda serial: done.set())
            self.assertTrue(done.wait(3))
            self.prepare("公元" if i == 1 else "公园")
            self.service.step(request(i + 1, attempt=i + 1, context="公园。",
                                      session=1 if i == 1 else 2))
            self.settle()
            self.assertEqual(i + 1, self.background.contexts.count("公园。"))

    def test_typing_on_cancels_the_refinement(self):
        wait = threading.Event()
        self.service.step(request(1, context="", words=()))
        self.preview(1, "公园", lambda serial: wait.set())
        self.assertTrue(wait.wait(3))
        self.background.started.clear()
        self.background.allowed.clear()
        replies = []
        self.refine(1, replies.append)
        self.assertTrue(self.background.started.wait(3))
        self.service.step(request(2, code="gongyuana", context="", words=()))
        self.background.allowed.set()
        self.service.step(request(3, attempt=2, context="公园啊"))
        self.settle()
        self.assertEqual(["公园", "公园，", "公园啊"], self.background.contexts)
        self.assertEqual([], replies)
        for serial in (-1, 0, scorer.REFINED):
            with self.assertRaises(ValueError):
                self.refine(serial, replies.append)
        with self.assertRaises(ValueError):
            self.service.step(request(scorer.REFINED))

    def test_leading_word_survives_the_next_key_and_serves_the_cut(self):
        self.service.step(request(1, code="womenj", context="", words=()))
        self.background.allowed.clear()
        self.service.prefix(f"P 1 {encode('我们')}".encode())
        self.assertTrue(self.background.started.wait(3))
        self.service.step(request(2, code="womenji", context="", words=()))
        self.service.prefix(f"P 2 {encode('我们')}".encode())
        self.service.prefix(f"P 1 {encode('旧')}".encode())  # stale frame
        replies = []
        self.preview(2, "我们机", replies.append)
        self.prepare("我们")
        self.service.step(request(3, attempt=2, context="我们"))
        self.background.allowed.set()
        self.settle()
        self.assertEqual(["我们"], self.background.contexts)
        self.assertEqual([], replies)
        self.assertEqual(1, self.service.step(request(4, attempt=2, context="我们")))
        self.service.step(request(5, attempt=3, context="我们", session=2))
        self.settle()
        self.assertEqual(["我们", "我们"], self.background.contexts)

    def test_prefix_and_preview_validate_their_input(self):
        self.service.step(request(1, context=""))
        self.preview(1, "其他", lambda serial: None)
        self.assertIsNone(self.service._preview)
        for word in ("a", "好" * 5):
            with self.assertRaises(ValueError):
                self.service.prefix(f"P 1 {encode(word)}".encode())
        self.assertIsNone(self.service._prefix)

    def test_busy_wake_follows_reply_and_never_reports_a_word(self):
        with mock.patch.object(os, "write", return_value=8) as write:
            scorer.serve(self.service, [request(1, context="", words=()), b"B\n"])
            self.assertEqual(write.call_args_list, [
                mock.call(1, b"1 0\n"), mock.call(3, bytes(8))])
            self.assertEqual(1, self.service.serial)
            self.assertIsNone(self.service._preview)

    def test_reader_notifies_only_the_inherited_pipe_and_drops_a_busy_notice(self):
        with mock.patch.object(os, "write", return_value=8) as write:
            scorer.notify_ready(0)
            scorer.notify_ready(37)
            self.assertEqual(write.call_args_list, [
                mock.call(3, bytes(8)), mock.call(3, (37).to_bytes(8, sys.byteorder))])
            write.side_effect = BlockingIOError
            scorer.notify_ready(38)
            self.assertEqual(3, write.call_count)

    def test_current_read_is_not_replaced_by_an_incomplete_prefix(self):
        self.background.allowed.clear()
        self.service.step(request(1, code="go", context="去", words=()))
        self.assertTrue(self.background.started.wait(3))
        self.service.prefix(f"P 1 {encode('公')}".encode())
        self.service.step(request(2, code="gongyuan", context="去"))
        self.background.allowed.set()
        self.settle()
        self.assertEqual(1, self.service.step(request(3, context="去")))
        self.assertEqual("去", self.background.contexts[0])

    def test_superseding_a_projection_interrupts_the_model(self):
        started, release = threading.Event(), threading.Event()
        retired = []

        def read(context, *, cancelled):
            if context == "旧":
                started.set()
                release.wait(5)
                retired.append(cancelled())
                return None if retired[-1] else context
            return context

        self.background.read = read
        self.service.step(request(1, context="", words=()))
        notices = []
        self.preview(1, "旧", notices.append)
        self.assertTrue(started.wait(3))
        self.service.step(request(2, attempt=2, context="新"))
        release.set()
        self.settle()
        self.assertEqual([True], retired)
        self.assertEqual([], notices)
        self.assertEqual(1, self.service.step(request(3, attempt=2, context="新")))

    def test_adopting_a_read_keeps_the_same_model_call(self):
        started, release = threading.Event(), threading.Event()
        retired = []

        def read(context, *, cancelled):
            started.set()
            release.wait(5)
            retired.append(cancelled())
            return context

        self.background.read = read
        self.service.step(request(1, context="", words=()))
        self.preview(1, "我们", lambda serial: None)
        self.assertTrue(started.wait(3))
        self.prepare("我们")
        self.service.step(request(2, attempt=2, context="我们"))
        release.set()
        self.settle()
        self.assertEqual([False], retired)

    def test_primary_can_finish_before_the_rival(self):
        rival, release, ready = threading.Event(), threading.Event(), threading.Event()
        read = self.background.read

        def delayed(context, *, cancelled=None):
            if context == "公元":
                rival.set()
                release.wait(5)
            return read(context)

        self.background.read = delayed
        self.service.step(request(1, context=""))
        self.preview(1, "公园", lambda serial: ready.set())
        try:
            self.assertTrue(rival.wait(3))
            self.assertTrue(ready.is_set())
            self.prepare("公园")
            self.assertEqual(1, self.service.step(request(2, attempt=2, context="公园")))
        finally:
            release.set()

    def test_short_choices_can_use_a_stronger_context(self):
        self.background.scores = lambda state, words: (0., 2.8)
        self.service.step(request(1, words=()))
        self.settle()
        self.assertEqual(1, self.service.step(request(2, code="li", words=("里", "力"))))
        self.assertEqual(0, self.service.step(request(3)))

    def test_a_manual_override_uses_the_projected_rival(self):
        self.service.step(request(1, context="", code="li", words=("里", "力", "离")))
        done = threading.Event()
        self.preview(1, "里", lambda serial: done.set())
        self.assertTrue(done.wait(3))
        self.prepare("力")
        self.settle()
        self.assertEqual(1, self.service.step(request(
            2, attempt=2, context="力", previous=1, rank=1)))
        self.assertEqual(["里", "力"], self.background.contexts)
        self.assertEqual(("力",), self.service._history._choices.choices("li"))

    def test_a_new_key_cancels_the_rest_of_a_batch(self):
        self.service.step(request(1, context="", code="li", words=("里", "力")))
        self.background.allowed.clear()
        replies = []
        self.preview(1, "里", replies.append)
        self.assertTrue(self.background.started.wait(3))
        self.service.step(request(2, context="", code="lian", words=("连", "脸")))
        self.background.allowed.set()
        self.service.step(request(3, attempt=2, context="连"))
        self.settle()
        self.assertEqual([], replies)
        self.assertEqual(["里", "连"], self.background.contexts)

    def test_completed_preview_serves_the_next_attempt_without_a_second_read(self):
        done = threading.Event()
        replies = []
        self.service.step(request(1))
        self.settle()

        def notice(serial):
            replies.append(serial)
            done.set()

        self.preview(1, "公园", notice)
        self.assertTrue(done.wait(3))
        self.assertEqual([1], replies)
        self.assertEqual(1, self.service.serial)
        self.assertEqual((), self.service._history._choices.choices("gongyuan"))
        self.prepare("去公园")
        self.assertEqual(1, self.service.step(request(2, attempt=2, context="去公园")))
        self.assertEqual(["去", "去公园"], self.background.contexts[:2])
        self.assertEqual(1, self.background.contexts.count("去公园"))
        self.assertEqual((), self.service._history._choices.choices("gongyuan"))

    def test_typing_on_preserves_the_active_read_and_drops_the_old_preview(self):
        self.service.step(request(1, code="gong"))
        self.settle()
        self.background.started.clear()
        self.background.allowed.clear()
        replies = []
        self.preview(1, "公园", replies.append)
        self.assertTrue(self.background.started.wait(3))
        self.assertEqual(1, self.service.step(request(2)))
        self.preview(1, "公园", replies.append)  # superseded serial
        self.assertIsNone(self.service._preview)
        self.background.allowed.set()
        self.service.step(request(3, attempt=2, context="去过"))
        self.settle()
        self.assertEqual([], replies)
        self.assertEqual(["去", "去公园", "去过"], self.background.contexts)

    def test_manual_confirmation_can_adopt_an_inflight_preview(self):
        self.service.step(request(1, context=""))
        self.background.allowed.clear()
        replies = []
        self.preview(1, "公园", replies.append)
        self.assertTrue(self.background.started.wait(3))
        self.prepare("公园")
        self.service.step(request(2, attempt=2, context="公园", previous=1, rank=1))
        self.background.allowed.set()
        self.settle()
        self.assertEqual([], replies)
        self.assertEqual(["公园"], self.background.contexts)
        self.assertEqual(("公园",), self.service._history._choices.choices("gongyuan"))

    def test_preview_never_replaces_a_different_commit_or_crosses_sessions(self):
        self.service.step(request(1, context=""))
        done = threading.Event()
        self.preview(1, "公园", lambda serial: done.set())
        self.assertTrue(done.wait(3))
        self.prepare("公元")
        self.settle()
        self.service.step(request(2, attempt=2, context="公元", session=2))
        self.settle()
        self.assertEqual(["公园", "公元", "公元"], self.background.contexts)
        self.service._seen -= scorer.SESSION_PAUSE + 1
        self.preview(2, "公园", lambda serial: None)
        self.assertIsNone(self.service._preview)
        for word in ("abc", "好" * 9, "去\n"):
            with self.assertRaises(ValueError):
                self.preview(2, word, lambda serial: None)

    def test_likely_continuation_gets_no_forecast(self):
        profile = ContextModel(100, (-2.,) + (0.,) * (len(STOP_NAMES) - 1),
                               (0.,) * len(RANK_NAMES))
        self.service._profile = profile
        self.service.step(request(1, context=""))
        self.preview(1, "公园", lambda serial: None)
        self.assertIsNone(self.service._preview)
        self.assertEqual([], self.background.contexts)

    def test_preparation_readies_the_first_frame_and_preserves_feedback(self):
        self.service.step(request(1, context=""))
        self.prepare("公园")
        self.settle()
        history = self.service._history._choices
        self.assertEqual((1, 1), (self.service.serial, self.service._attempt))
        self.assertEqual((), history.choices("gongyuan"))
        self.assertEqual(1, self.service.step(request(
            2, attempt=2, context="公园", previous=1, rank=1)))
        self.assertEqual(("公园",), history.choices("gongyuan"))
        self.assertEqual(["公园"], self.background.contexts)
        # A later attempt with the same context may not reuse the preparation.
        self.service.step(request(3, attempt=3, context="公园"))
        self.settle()
        self.assertEqual(["公园", "公园"], self.background.contexts)

    def test_keeps_the_inflight_read_without_waiting(self):
        self.service.step(request(1, context=""))
        self.background.allowed.clear()
        self.prepare("去")
        self.assertTrue(self.background.started.wait(3))
        self.assertEqual(0, self.service.step(request(2, attempt=2)))
        self.background.allowed.set()
        self.settle()
        self.assertEqual(1, self.service.step(request(3, attempt=2)))
        self.assertEqual(["去"], self.background.contexts)

    def test_rejects_stale_preparation_after_undo_session_change_or_pause(self):
        self.service.step(request(1, context="", code="li", words=("里", "力")))
        self.prepare("里")
        self.settle()
        self.service.step(request(2, attempt=2, context="", previous=1, rank=0, undo=1))
        self.assertEqual(("li", "里"), self.service._undone)
        self.prepare("公园")
        self.settle()
        self.service.step(request(3, attempt=3, context="去"))
        self.settle()
        self.prepare("去过")
        self.settle()
        self.service.step(request(4, attempt=4, context="去过", session=2))
        self.settle()
        self.prepare("今天", session=2)
        self.settle()
        self.service._seen -= scorer.SESSION_PAUSE + 1
        self.service.step(request(5, attempt=5, context="今天", session=2))
        self.settle()
        self.assertEqual(["里", "公园", "去", "去过", "去过", "今天", "今天"],
                         self.background.contexts)

    def test_all_speculative_work_expires_at_the_same_boundary_as_the_filter(self):
        with mock.patch.object(scorer, "time") as clock:
            clock.monotonic.return_value = 100.
            self.service.step(request(1, context=""))
            clock.monotonic.return_value = 100. + scorer.SESSION_PAUSE
            self.service.prefix(f"P 1 {encode('公园')}".encode())
            self.assertIsNone(self.service._prefix)
            self.preview(1, "公园", lambda serial: None)
            self.assertIsNone(self.service._preview)
            self.prepare("公园")
            self.assertIsNone(self.service._prepared)

            self.service.step(request(2, attempt=2, context=""))
            self.preview(2, "公园", lambda serial: None)
            self.assertIsNotNone(self.service._preview)
            clock.monotonic.return_value += scorer.SESSION_PAUSE
            self.refine(2, lambda serial: None)
            self.assertIsNone(self.service._clauses)
            self.service.step(request(3, attempt=3, previous=2, rank=1, context="公园"))
            self.assertEqual((), self.service._history._choices.choices("gongyuan"))

    def test_preparation_cannot_create_or_extend_a_session(self):
        self.prepare("去")
        self.assertIsNone(self.service._prepared)
        self.service.step(request(1, context=""))
        self.prepare("去", session=2)
        self.assertIsNone(self.service._prepared)
        self.service._seen -= scorer.SESSION_PAUSE + 1
        self.prepare("去")
        self.assertIsNone(self.service._prepared)
        for text in ("", "去" * 65, "去\n"):
            with self.assertRaises(ValueError):
                self.prepare(text)

    def test_reads_both_lines_in_a_single_write_and_bounds_each_row(self):
        def rows(data):
            read_fd, write_fd = os.pipe()
            self.addCleanup(os.close, read_fd)
            with os.fdopen(write_fd, "wb") as output:
                output.write(data)
            return list(scorer.requests(read_fd))

        hint = b"W 1 e58ebb\n"
        self.assertEqual([hint, request(1)], rows(hint + request(1)))
        self.assertEqual([hint, b"x" * (scorer.MAX_ROW - 1) + b"\n"],
                         rows(hint + b"x" * (scorer.MAX_ROW - 1) + b"\n"))
        for data in (hint + b"bad", b"x" * scorer.MAX_ROW + b"\n"):
            with self.assertRaises(ValueError):
                rows(data)

    def test_uses_the_context_only_after_it_was_read(self):
        self.background.allowed.clear()
        self.assertEqual(0, self.service.step(request(1)))
        self.assertEqual([], self.foreground)
        self.background.allowed.set()
        self.settle()
        self.assertEqual(1, self.service.step(request(2)))
        self.assertEqual(["去"], self.background.contexts)
        self.assertEqual(["去", ""], self.foreground)

    def test_reads_each_attempt_again(self):
        self.service.step(request(1))
        self.settle()
        self.service.step(request(2, attempt=2, context="去过"))
        self.settle()
        self.assertEqual(["去", "去过"], self.background.contexts)

    def test_keeps_the_order_without_context_or_a_choice(self):
        self.assertEqual(0, self.service.step(request(1, context="")))
        self.assertEqual(0, self.service.step(request(2, attempt=2, words=("公园",))))
        self.assertEqual(0, self.service.step(request(3, attempt=3, words=())))
        self.assertEqual([], self.foreground)

    def test_learns_only_a_choice_that_follows_from_the_last_page(self):
        history = self.service._history._choices
        self.service.step(request(1))
        self.service.step(request(2, attempt=2, code="li", words=("里", "力"),
                                  context="去公园", previous=1, rank=1))
        self.assertEqual(("公园",), history.choices("gongyuan"))
        # A stale page, a context that doesn't continue it, or an impossible rank.
        for serial, previous, rank, context in ((3, 1, 0, "去公园里"), (4, 3, 0, "别处"),
                                                (5, 4, 7, "去公园里")):
            self.service.step(request(serial, attempt=serial, code="li", words=("里", "力"),
                                      context=context, previous=previous, rank=rank))
        self.assertEqual((), history.choices("li"))

    def test_learns_a_choice_with_more_text_after_it(self):
        history = self.service._history._choices
        self.service.step(request(1))
        self.settle()
        self.service.step(request(2, attempt=2, code="li", words=("里", "力"),
                                  context="去公园，ok ", previous=1, rank=1))
        self.assertEqual(("公园",), history.choices("gongyuan"))
        self.settle()
        self.assertEqual(["去", "去公园，ok "], self.background.contexts)

    def test_continues_only_from_the_whole_word(self):
        long = "，".join("天地玄黄宇宙洪荒" * 4)[-64:]
        for preceding, chosen, context, expected in (
                ("", "公园", "公园", True), ("去", "公园", "去公园。", True),
                (long, "公园", (long + "公园")[-64:], True),
                (long, "公园", (long + "公园，好")[-64:], True),
                ("去", "公园", "去公", False), ("去", "公园", "", False),
                ("去", "公园", "来公园", False), (long, "公园", long, False)):
            self.assertIs(scorer._continues(context, preceding, chosen), expected)

    def test_undo_marks_the_word_and_teaches_nothing(self):
        self.service.step(request(1, code="li", words=("里", "力")))
        self.service.step(request(2, attempt=2, code="li", words=("里", "力"),
                                  previous=1, rank=0, undo=1))
        self.assertEqual(("li", "里"), self.service._undone)
        self.assertEqual((), self.service._history._choices.choices("li"))

    def test_forgets_everything_with_a_new_session_or_a_pause(self):
        def learned(serial, session):
            self.service.step(request(serial, attempt=serial, session=session))
            self.service.step(request(serial + 1, attempt=serial + 1, session=session,
                                      context="去公园", previous=serial, rank=1))
            return self.service._history._choices.choices("gongyuan")

        self.assertEqual(("公园",), learned(1, 1))
        self.service.step(request(3, attempt=3, session=2))
        self.assertEqual((), self.service._history._choices.choices("gongyuan"))
        self.assertEqual(("公园",), learned(4, 2))
        self.service._seen -= scorer.SESSION_PAUSE + 1
        self.service.step(request(6, attempt=6, session=2))
        self.assertEqual((), self.service._history._choices.choices("gongyuan"))

    def test_rejects_malformed_requests(self):
        self.service.step(request(5))
        for row in (request(5), request(6, context="other"), request(6, code="GONG"),
                    request(6, context="去过"), request(6, attempt=0),
                    request(6, words=("公元",) * 6), request(6, words=("abc",)),
                    request(6, undo=2), request(6, attempt=2, context="去\n"),
                    request(6, attempt=2, context="去" * 65), b"6 1\n"):
            with self.assertRaises(Exception, msg=row):
                self.service.step(row)


class RuntimeTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def profile(self, **changes):
        data = {"version": 1, "before_event": 7,
                "stopping": {name: 1. for name in STOP_NAMES},
                "ranking": {name: 2. for name in reversed(RANK_NAMES)}}
        path = self.root / "profile.json"
        path.write_text(json.dumps(dict(data, **changes)))
        return path

    def test_profile_layout_is_exact(self):
        model = scorer.load_profile(self.profile())
        self.assertEqual((7, (1.,) * len(STOP_NAMES), (2.,) * len(RANK_NAMES)),
                         (model.before_event, model.stopping, model.ranking))
        for changes in ({"version": 2}, {"stopping": {}}, {"ranking": {"first": 1.}},
                        {"extra": 1}):
            with self.assertRaises(ValueError):
                scorer.load_profile(self.profile(**changes))

    def test_manifest_covers_every_file(self):
        import hashlib

        (self.root / "lib").mkdir()
        (self.root / "lib/a.py").write_text("a")
        manifest = {"lib/a.py": hashlib.sha256(b"a").hexdigest()}
        (self.root / "manifest.json").write_text(json.dumps(manifest))
        scorer.verify(self.root)
        (self.root / "lib/b.py").write_text("b")
        with self.assertRaises(ValueError):
            scorer.verify(self.root)
        (self.root / "lib/b.py").unlink()
        (self.root / "lib/a.py").write_text("changed")
        with self.assertRaises(ValueError):
            scorer.verify(self.root)


if __name__ == "__main__":
    unittest.main()
