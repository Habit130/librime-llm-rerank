import json
import sys
import tempfile
import threading
import unittest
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

    def read(self, context):
        self.contexts.append(context)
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
                if reader._done is not None:
                    return
            threading.Event().wait(.01)
        self.fail("The background reader did not finish")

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
