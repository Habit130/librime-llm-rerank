#!/usr/bin/env python3
"""Ctrl-C while a CLI command starts its detached executor.

The commands print the operation before they spawn the executor, so a user (or
a script reading the started envelope) can interrupt before the executor
exists. The interrupt must only detach: the executor still starts, and the exit
code is 130. The executor is a stand-in here, so no native helper is needed.
"""

import contextlib
import io
import os
import shutil
import signal
import sys
import tempfile
import threading
import unittest
from unittest import mock

DAEMON_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, DAEMON_DIR)

import cli  # noqa: E402
import rebuild_operation  # noqa: E402
from operations import OperationStore  # noqa: E402


def interrupt():
    os.kill(os.getpid(), signal.SIGINT)


class InterruptingStream(io.StringIO):
    """Sends SIGINT as soon as the started line is written."""

    def __init__(self, marker):
        super().__init__()
        self._marker = marker

    def write(self, text):
        written = super().write(text)
        if self._marker is not None and self._marker in text:
            self._marker = None
            interrupt()
        return written


class StandInExecutor:
    def __init__(self, on_start=None):
        self.argvs = []
        self.sigint_at_start = None
        self._on_start = on_start

    def __call__(self, argv, **kwargs):
        self.argvs.append(argv)
        self.sigint_at_start = signal.getsignal(signal.SIGINT)
        if not kwargs.get("start_new_session"):
            raise AssertionError("the executor must get its own session")
        if self._on_start is not None:
            self._on_start()
        return self

    def poll(self):
        return None


class DetachDuringStartTest(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="cli_detach_")
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        os.chmod(self.root, 0o700)
        environment = mock.patch.dict(
            os.environ, {"SQUIRREL_SEMANTIC_MEMORY_ROOT": self.root})
        environment.start()
        self.addCleanup(environment.stop)
        # What the commands read before they create the operation needs the
        # native helper, a backup or a configured representation.
        for target, name, value in (
                (cli, "_read_clear_identity", None),
                (cli, "_read_restore_plan", (None, None, {
                    "backup_id": "b1",
                    "hlc_high_water": {"physical_ms": 1, "logical": 0}})),
                (rebuild_operation.RebuildSpec, "preview", {
                    "refuse": None, "build_id": "g1",
                    "already_current": False})):
            patch = mock.patch.object(target, name, return_value=value)
            patch.start()
            self.addCleanup(patch.stop)
        previous = signal.signal(signal.SIGINT, signal.default_int_handler)
        self.addCleanup(signal.signal, signal.SIGINT, previous)

    def commands(self):
        yield "backup.create", ["backup", "create", "--json", "--output",
                                os.path.join(self.root, "out.zip")]
        yield "migrate", ["migrate", "--json"]
        yield "clear", ["clear", "--yes", "--expect-store-epoch", "",
                        "--json"]
        yield "restore", ["restore", "--json", "--yes", "--expect-no-store",
                          "--discard-current", "--from",
                          os.path.join(self.root, "backup.zip")]
        yield "rebuild", ["rebuild", "--json"]
        yield "rebuild", ["rebuild", "--json", "--wait"]

    def assert_detached(self, kind, argv, executor, stderr):
        store = OperationStore(self.root)
        before = set(store.list_ids())
        with mock.patch.object(cli.subprocess, "Popen", executor), \
                contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(stderr):
            code = cli.main(argv)
        self.assertEqual(130, code, stderr.getvalue())
        created, = set(store.list_ids()) - before
        self.assertEqual(kind, store.load(created)["type"])
        self.assertEqual(1, len(executor.argvs))
        self.assertEqual(created, executor.argvs[0][-1])
        self.assertIn("detached from operation %s" % created,
                      stderr.getvalue())
        self.assertIs(signal.default_int_handler,
                      signal.getsignal(signal.SIGINT))

    def test_interrupt_right_after_the_started_line(self):
        for kind, argv in self.commands():
            with self.subTest(argv=argv):
                self.assert_detached(kind, argv, StandInExecutor(),
                                     InterruptingStream(kind))

    def test_interrupt_while_the_executor_is_spawned(self):
        for kind, argv in self.commands():
            with self.subTest(argv=argv):
                self.assert_detached(kind, argv, StandInExecutor(interrupt),
                                     io.StringIO())

    def test_interrupt_while_a_retry_executor_is_spawned(self):
        with mock.patch.object(cli.subprocess, "Popen", StandInExecutor()), \
                contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(0, cli.main(["rebuild", "--json"]))
        operation_id, = OperationStore(self.root).list_ids()
        for extra in ([], ["--wait"]):
            with self.subTest(extra=extra):
                executor = StandInExecutor(interrupt)
                stderr = io.StringIO()
                with mock.patch.object(cli.subprocess, "Popen", executor), \
                        contextlib.redirect_stdout(io.StringIO()), \
                        contextlib.redirect_stderr(stderr):
                    code = cli.main(["rebuild", "--retry", "g1", "--json"]
                                    + extra)
                self.assertEqual(130, code, stderr.getvalue())
                argv, = executor.argvs
                self.assertEqual(["--retry", operation_id], argv[-2:])
                self.assertIn("detached from operation %s" % operation_id,
                              stderr.getvalue())


class DeferredSigintTest(unittest.TestCase):
    def setUp(self):
        previous = signal.getsignal(signal.SIGINT)
        self.addCleanup(signal.signal, signal.SIGINT, previous)

    def test_failed_spawn_restores_the_handler_and_reports_the_error(self):
        signal.signal(signal.SIGINT, signal.default_int_handler)
        interrupts = cli._DeferredSigint()
        interrupt()
        with mock.patch.object(cli.subprocess, "Popen",
                               side_effect=OSError("no executor")):
            with self.assertRaises(OSError):
                interrupts.spawn(["executor"])
        self.assertIs(signal.default_int_handler,
                      signal.getsignal(signal.SIGINT))

    def test_ignored_sigint_stays_ignored(self):
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        executor = StandInExecutor()
        interrupts = cli._DeferredSigint()
        with mock.patch.object(cli.subprocess, "Popen", executor):
            interrupts.spawn(["executor"])
        interrupts.deliver()
        self.assertEqual(signal.SIG_IGN, executor.sigint_at_start)
        self.assertEqual(signal.SIG_IGN, signal.getsignal(signal.SIGINT))

    def test_other_threads_leave_the_handler_alone(self):
        signal.signal(signal.SIGINT, signal.default_int_handler)
        executor = StandInExecutor()

        def run():
            cli._DeferredSigint().spawn(["executor"])

        with mock.patch.object(cli.subprocess, "Popen", executor):
            thread = threading.Thread(target=run)
            thread.start()
            thread.join(10)
        self.assertIs(signal.default_int_handler, executor.sigint_at_start)


if __name__ == "__main__":
    unittest.main()
