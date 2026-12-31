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

PROTOCOL = b"READY 4\n"
IDLE_EXIT = 300
SESSION_PAUSE = 90.
MARGIN = 1.5
MAX_ROW = 4096
REFINED = 1 << 63


class BackgroundReader:
    """One worker. Actual input, rolling prefix, then possible next contexts."""

    def __init__(self, model):
        self._model = model
        self._changed = threading.Condition()
        self._running = self._active = self._prefix = self._notify = None
        self._preview = ()
        self._primary_only = False
        self._results = {}
        self._thread = threading.Thread(target=self._work, daemon=True)
        self._thread.start()

    def _jobs(self):
        return tuple(job for job in (self._active, self._prefix, *self._preview)
                     if job is not None)

    def _update(self):
        wanted = self._jobs()
        self._results = {job: state for job, state in self._results.items() if job in wanted}
        # Don't preempt an exact in-flight word adopted by begin(). A stale
        # or lower-priority projection gives way at the next model layer.
        if self._running and self._running[0] != self._next():
            self._running[1].set()
        self._changed.notify()

    def prefix(self, identity, context):
        """Keep at most one proposed cut while the suffix is changing."""
        with self._changed:
            self._prefix = identity, context
            self._update()

    def preview(self, jobs, notify, *, primary_only=False):
        """Jobs get fresh identities for this frame, even on a repeated word."""
        with self._changed:
            self._preview = tuple(jobs)
            self._notify = notify
            self._primary_only = primary_only
            self._update()

    def begin(self, identity, context, keep=()):
        with self._changed:
            # A real choice preempts speculation, adopting only an exact
            # match in the cache or the one read currently in flight.
            self._active = (identity, context) if context else None
            self._prefix = self._notify = None
            self._preview = tuple(keep)
            self._update()

    def _next(self):
        return next((job for job in self._jobs() if job not in self._results), None)

    def _work(self):
        while True:
            with self._changed:
                job = self._changed.wait_for(self._next)
                cancelled = threading.Event()
                self._running = job, cancelled
            try:
                state = self._model.read(job[1], cancelled=cancelled.is_set)
            except BaseException:
                os._exit(6)
            notify = None
            with self._changed:
                self._running = None
                if cancelled.is_set():
                    continue
                if state is None:
                    os._exit(6)
                if job in self._jobs():
                    self._results[job] = state
                    # Returning the primary context doesn't depend on a
                    # slower rival. A refinement includes the full batch.
                    required = self._preview[:1] if self._primary_only else self._preview
                    if (self._notify and job in required
                            and all(key in self._results for key in required)):
                        notify, self._notify = self._notify, None
            if notify:
                notify()

    def scores(self, identity, context, words):
        """Values relative to the first word, or None while still reading."""
        if not self._thread.is_alive():
            raise RuntimeError("Background reader stopped")
        with self._changed:
            if self._active != (identity, context):
                raise RuntimeError("Background result for another attempt")
            state = self._results.get(self._active)
        return None if state is None else self._model.scores(state, words)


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
        self._prepared = self._preview = self._prefix = self._reader_id = None
        self._frame = self._clauses = None

    def _expired(self, now):
        # The filter drops the context at the exact idle boundary.
        return now - self._seen >= SESSION_PAUSE

    def prefix(self, row):
        """Read through the first word even while the rest is incomplete."""
        marker, serial, word = row.decode("ascii").split()
        serial = int(serial)
        word = bytes.fromhex(word).decode()
        if marker != "P" or serial <= 0 or not valid_word(word) or len(word) > 4:
            raise ValueError("Invalid leading word")
        if (serial != self.serial or self._prepared
                or self._expired(time.monotonic())):
            return
        context = (self._context + word)[-64:]
        if self._prefix is None or self._prefix[0] != context:
            self._prefix = context, object()
            self._background.prefix(self._prefix[1], context)

    def preview(self, row, ready):
        """Read the context that would follow the still-visible first word."""
        marker, serial, word = row.decode("ascii").split()
        serial = int(serial)
        word = bytes.fromhex(word).decode()
        if marker != "F" or serial <= 0 or not valid_word(word):
            raise ValueError("Invalid preview")
        if (serial != self.serial or self._prepared or self._preview
                or self._expired(time.monotonic())):
            return
        if self._frame:
            if word not in self._frame.query.leading_words():
                return
            # A complete word can still be the start of a longer spelling.
            # Use the same causal stopping model as the ranking policy.
            features = self._history.stopping_features(self._frame)
            odds = sum(w * features[name] for w, name in
                       zip(self._profile.stopping, STOP_NAMES, strict=True))
            if odds < math.log(.3 / .7):
                return
        words = [word]
        if self._last:
            # Prepare the closest rival so a digit can use the same work.
            for other in self._last.leading_words():
                if other != word:
                    words.append(other)
                    break
        branches = {(self._context + text)[-64:]: object() for text in words}
        self._preview = self._session, branches
        jobs = [(identity, context) for context, identity in branches.items()]
        self._background.preview(jobs, lambda: ready(serial), primary_only=True)

    def refine(self, row, ready):
        """A fast first read can also prepare the next clause after punctuation."""
        marker, serial = row.decode("ascii").split()
        serial = int(serial)
        if marker != "R" or not 0 < serial < REFINED:
            raise ValueError("Invalid refinement")
        if (serial != self.serial or self._prepared or not self._preview
                or self._clauses or self._expired(time.monotonic())):
            return
        _, branches = self._preview
        base = next(iter(branches))
        clauses = {(base + mark)[-64:]: object() for mark in "，。"}
        self._clauses = base, clauses
        jobs = [(identity, context) for context, identity in
                (*branches.items(), *clauses.items())]
        self._background.preview(jobs, lambda: ready(REFINED | serial))

    def prepare(self, row):
        """Start reading after a short commit, without settling a choice."""
        marker, session, context = row.decode("ascii").split()
        session = int(session)
        context = bytes.fromhex(context).decode()
        if (marker != "W" or session <= 0 or not 0 < len(context) <= 64
                or any(ch < " " or ch == "\x7f" for ch in context)):
            raise ValueError("Invalid preparation")
        if session != self._session or self._expired(time.monotonic()):
            return
        # The next real frame still owns the attempt, serial and feedback.
        preview, self._preview = self._preview, None
        branches = preview[1] if preview and preview[0] == session else {}
        prefix, self._prefix = self._prefix, None
        identity = prefix[1] if prefix and prefix[0] == context else branches.get(context, object())
        self._prepared = session, context, identity
        # The next attempt can start immediately or after punctuation.
        keep = ()
        if self._clauses and self._clauses[0] == context:
            keep = [(key, text) for text, key in self._clauses[1].items()]
        else:
            self._clauses = None
        self._background.begin(identity, context, keep)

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
        if (not self.serial < serial < REFINED or session <= 0 or attempt <= 0 or undo not in (0, 1)
                or not valid_code(code) or len(fields) > 5 or len(context) > 64
                or any(ch < " " or ch == "\x7f" for ch in context)):
            raise ValueError("Invalid request")
        now = time.monotonic()
        self._frame = None
        clauses, self._clauses = self._clauses, None
        if session != self._session or self._expired(now):
            self._prepared = clauses = None
            self._history.clear()
            self._session, self._attempt, self._last = session, 0, None
        self._seen = now
        if attempt != self._attempt:
            self._prefix = None
            self._settle(previous, rank, undo, context)
            self._last, self._attempt, self._context = None, attempt, context
            prepared, self._prepared = self._prepared, None
            if prepared and prepared[:2] == (session, context):
                self._reader_id = prepared[2]
                if clauses:
                    self._background.preview((), None)
            else:
                self._reader_id = clauses[1].get(context, object()) if clauses else object()
                self._background.begin(self._reader_id, context)
        elif context != self._context or self._prepared:
            raise ValueError("Context changed within an attempt")
        elif self._preview:
            self._background.preview((), None)
        self._preview = None
        self.serial = serial
        if not fields:
            self._last = None
            return 0
        page, qualities = zip(*(_candidate(code, field) for field in fields))
        query = Query(code, context, page, undone=self._undone)
        earlier, self._last = self._last, query
        words = query.leading_words()
        event = self._profile.before_event + attempt
        previous_frame = None
        if earlier and earlier.code == code[:-1] and earlier.leading_words():
            previous_frame = Frame(event, earlier, (1.,) * len(earlier.leading_words()))
        frame = self._frame = Frame(event, query, qualities, previous_frame)
        if len(words) < 2 or not context and not self._undone:
            return 0
        values = None
        if context:
            values = self._background.scores(self._reader_id, context, words)
        evidence = Pending(frame) if values is None else Ready(frame, values)
        return propose(frame, self._history, self._profile, evidence, self._score,
                       margin=MARGIN, single_context_weight=.6).winner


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


def requests(fd):
    """A one-way preparation and the next query may arrive in a single read."""
    pending = b""
    while select.select([fd], [], [], IDLE_EXIT)[0]:
        chunk = os.read(fd, MAX_ROW)
        if not chunk:
            break
        pending += chunk
        while b"\n" in pending:
            row, _, pending = pending.partition(b"\n")
            if len(row) >= MAX_ROW:
                raise ValueError("Invalid request")
            yield row + b"\n"
        if len(pending) >= MAX_ROW:
            raise ValueError("Invalid request")
    if pending:
        raise ValueError("Incomplete request")


def notify_ready(serial):
    # The inherited completion pipe is nonblocking. A busy or gone frontend
    # simply gets no notice. Only the serial crosses back, never any text.
    try:
        os.write(3, serial.to_bytes(8, sys.byteorder))
    except OSError:
        pass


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
    background.read("输入法示例", cancelled=None)
    service = Service(load_profile(root / "profile.json"), foreground, background)
    os.write(1, PROTOCOL)
    notify_ready(0)  # Startup edge only. A word always needs its own read.
    serve(service, requests(0))


def serve(service, rows):
    for row in rows:
        if row == b"B\n":
            # A newer frame wants the socket. Only wake the main queue
            # after the previous ranking reply has been written.
            notify_ready(0)
            continue
        if row.startswith(b"W "):
            service.prepare(row)
            continue
        if row.startswith(b"P "):
            service.prefix(row)
            continue
        if row.startswith(b"F "):
            service.preview(row, notify_ready)
            continue
        if row.startswith(b"R "):
            service.refine(row, notify_ready)
            continue
        choice = service.step(row)
        os.write(1, b"%d %d\n" % (service.serial, choice))


if __name__ == "__main__":
    try:
        main()
    except BaseException:
        os._exit(5)
    os._exit(0)
