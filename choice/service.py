"""Private scorer process behind the selective_choice filter.

It talks only over the socket inherited as standard input and output, keeps
everything in memory, logs nothing and exits on any error. The filter then keeps
the engine's order. docs/selective-choice.md describes the runtime directory.
"""

import hashlib
import json
import math
import os
import resource
import select
import sys
import threading
import time
from pathlib import Path

if __name__ == "__main__":
    # Isolated mode leaves the runtime directory out of the import path.
    sys.path.insert(0, str(Path(__file__).resolve().parent))

from eval.choice_context import (RANK_NAMES, STOP_NAMES, ContextHistory, ContextModel,
                                 Frame, Pending, Ready, propose)
from eval.choice_history import WORD_TYPES, Candidate, Query, valid_code, valid_word

PROTOCOL = b"READY 3\n"
IDLE_EXIT = 300
SESSION_PAUSE = 90.
MARGIN = 1.5
MAX_ROW = 4096


class BackgroundReader:
    """Reads the preceding text once per attempt, off the request path."""

    def __init__(self, model):
        self._model = model
        self._changed = threading.Condition()
        self._active = self._todo = self._done = None
        self._thread = threading.Thread(target=self._work, daemon=True)
        self._thread.start()

    def begin(self, identity, context):
        with self._changed:
            self._active = identity, context
            self._done = None
            self._todo = self._active if context else None
            self._changed.notify()

    def _work(self):
        while True:
            with self._changed:
                self._changed.wait_for(lambda: self._todo is not None)
                job, self._todo = self._todo, None
            try:
                state = self._model.read(job[1])
            except BaseException:
                os._exit(6)
            with self._changed:
                if job == self._active:
                    self._done = job, state

    def scores(self, identity, context, words):
        """Values relative to the first word, or None while still reading."""
        if not self._thread.is_alive():
            raise RuntimeError("Background reader stopped")
        with self._changed:
            done = self._done
        if done is None:
            return None
        if done[0] != (identity, context):
            raise RuntimeError("Background result for another attempt")
        return self._model.scores(done[1], words)


def load_profile(path):
    """The privately fitted coefficients. They never belong in a repository."""
    data = json.loads(Path(path).read_text())
    if (data.keys() != {"version", "before_event", "stopping", "ranking"}
            or data["version"] != 1 or data["stopping"].keys() != set(STOP_NAMES)
            or data["ranking"].keys() != set(RANK_NAMES)):
        raise ValueError("Unsupported profile")
    return ContextModel(data["before_event"],
                        tuple(data["stopping"][name] for name in STOP_NAMES),
                        tuple(data["ranking"][name] for name in RANK_NAMES))


def _candidate(code, field):
    text, source, quality = field.split(",")
    text, quality = bytes.fromhex(text).decode(), float(quality)
    if not valid_word(text) or source not in WORD_TYPES or not math.isfinite(quality):
        raise ValueError("Invalid candidate")
    return Candidate(text, 0, len(code), source, True), quality


def _continues(context, preceding, chosen):
    """Whether the word still stands in the text, perhaps with more after it."""
    return any(context == (preceding + chosen + context[end:])[-64:]
               for end in range(len(chosen), len(context) + 1))


class Service:
    """Turns request rows into the index of the word to put first."""

    def __init__(self, profile, foreground, background):
        self._profile = profile
        self._foreground = foreground
        self._background = BackgroundReader(background)
        self._history = ContextHistory(capacity=1024)
        self._session = self._attempt = self.serial = 0
        self._context = ""
        self._last = self._undone = None
        self._seen = time.monotonic()

    def _score(self, context, words):
        return tuple(tuple(map(float, self._foreground(text, words)))
                     for text in (context[-24:], ""))

    def _settle(self, previous, rank, undo, context):
        """Learn from the choice that ended the previous attempt."""
        self._undone = None
        if not previous or self._last is None or previous != self.serial:
            return
        words = self._last.leading_words()
        if not 0 <= rank < len(words):
            return
        chosen = words[rank]
        if undo:
            if len(chosen) == 1 and self._last.preceding == context:
                self._undone = self._last.code, chosen
        elif _continues(context, self._last.preceding, chosen):
            self._history.observe(self._profile.before_event + self._attempt,
                                  self._last, rank, chosen)

    def step(self, row):
        serial, session, attempt, previous, rank, undo, context, code, *fields = (
            row.decode("ascii").split())
        serial, session, attempt, previous, rank, undo = map(
            int, (serial, session, attempt, previous, rank, undo))
        context = "" if context == "-" else bytes.fromhex(context).decode()
        if (serial <= self.serial or session <= 0 or attempt <= 0 or undo not in (0, 1)
                or not valid_code(code) or len(fields) > 5 or len(context) > 64
                or any(ch < " " or ch == "\x7f" for ch in context)):
            raise ValueError("Invalid request")
        now = time.monotonic()
        if session != self._session or now - self._seen > SESSION_PAUSE:
            self._history.clear()
            self._session, self._attempt, self._last = session, 0, None
        self._seen = now
        if attempt != self._attempt:
            self._settle(previous, rank, undo, context)
            self._last, self._attempt, self._context = None, attempt, context
            self._background.begin((session, attempt), context)
        elif context != self._context:
            raise ValueError("Context changed within an attempt")
        self.serial = serial
        if not fields:
            self._last = None
            return 0
        page, qualities = zip(*(_candidate(code, field) for field in fields))
        query = Query(code, context, page, undone=self._undone)
        earlier, self._last = self._last, query
        words = query.leading_words()
        if len(words) < 2 or not context and not self._undone:
            return 0
        event = self._profile.before_event + attempt
        previous_frame = None
        if earlier and earlier.code == code[:-1] and earlier.leading_words():
            previous_frame = Frame(event, earlier, (1.,) * len(earlier.leading_words()))
        frame = Frame(event, query, qualities, previous_frame)
        values = None
        if context:
            values = self._background.scores((session, attempt), context, words)
        evidence = Pending(frame) if values is None else Ready(frame, values)
        return propose(frame, self._history, self._profile, evidence, self._score,
                       margin=MARGIN).winner


def verify(root):
    """Every file of the runtime, the models included, must match its manifest."""
    manifest = json.loads((root / "manifest.json").read_text())
    for name, expected in manifest.items():
        with open(root / name, "rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
                raise ValueError("Runtime file changed")
    actual = {str(path.relative_to(root)) for path in root.rglob("*") if not path.is_dir()}
    if actual != manifest.keys() | {"manifest.json"}:
        raise ValueError("Unexpected runtime files")


def main():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    os.umask(0o077)
    root = Path(__file__).resolve().parent
    verify(root)
    sys.path.insert(0, str(root / "lib"))
    from background import BackgroundModel
    from eval.keystroke_model import KeystrokeModel

    foreground = KeystrokeModel(root / "keystroke", "8M").raw_scores
    foreground("一起去", ("公园", "公元"))
    background = BackgroundModel(root / "background", root / "kernels.dylib")
    background.read("输入法示例")
    service = Service(load_profile(root / "profile.json"), foreground, background)
    os.write(1, PROTOCOL)
    # The filter sends one request at a time.
    while select.select([0], [], [], IDLE_EXIT)[0]:
        row = sys.stdin.buffer.readline(MAX_ROW + 1)
        if not row:
            break
        if len(row) > MAX_ROW or not row.endswith(b"\n"):
            raise ValueError("Invalid request")
        choice = service.step(row)
        os.write(1, b"%d %d\n" % (service.serial, choice))


if __name__ == "__main__":
    try:
        main()
    except BaseException:
        os._exit(5)
    os._exit(0)
