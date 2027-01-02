#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Explicit sessions and private child process ownership."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
from contextlib import contextmanager
from pathlib import Path

from ._rpc import AltRawError, Channel, ConnectionError, TaskError, cleanup, reap
from ._photo import Photo


class _Control:
    def __init__(self, session):
        self._session = session

    @contextmanager
    def acquire(self, name):
        """Hold this connection's write access until block exit or revocation."""
        state = self._session.call("control.acquire", holder_name=name)
        with cleanup(lambda: self._session.call("control.release")):
            yield state


class Session:
    """Synchronous client. Use one thread and wait for each task before the next write."""

    def __init__(self, channel):
        self._channel = channel
        self.control = _Control(self)
        description = self.describe()
        if description.get("protocol_version") != 1 or not any(
            cmd["method"] == "export.run" and
            "require_rgb8_png" in cmd["params_schema"]["properties"]
            for cmd in description.get("commands", [])
        ):
            raise AltRawError("Expected AltRaw protocol 1 with RGB8 PNG support")
        self.host_mode = description["host_mode"]

    def call(self, method, **params):
        """Send one registry command once, keeping CLI parameter names and units."""
        if type(method) is not str or not method or method == "session.shutdown":
            raise ValueError("Use a command name other than session.shutdown")
        return self._channel.request(method, params)

    def describe(self):
        """Return the host version and current command schemas."""
        return self.call("session.describe")

    def wait(self, task_id, **params):
        """Return a successful task or raise TaskError with the terminal record."""
        task = self.call("tasks.wait", task_id=task_id, **params)
        if (task["task_id"] != task_id or task["state"] != "succeeded"
                or task.get("counts", {}).get("failed") or task.get("result", {}).get("failure_count")):
            raise TaskError(task)
        return task

    def photo(self, element_id):
        """Refer to an element in the current project without changing selection."""
        return Photo(self, element_id)


@contextmanager
def _from_pipe(reader, writer, disconnect, timeout_ms=120000):
    """Bind an official action to its host pipe, without invoking the CLI."""
    channel = Channel(reader, writer, disconnect, timeout_ms)
    with cleanup(channel.close):
        yield Session(channel)


def _start(args, stdin, stdout, stderr):
    env = os.environ.copy()
    env.pop("ALTRAW_CONTROL", None)
    try:
        return subprocess.Popen(args, stdin=stdin, stdout=stdout, stderr=stderr, env=env,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    except OSError as error:
        raise ConnectionError(f"Cannot start {args[0]}: {error}") from error


@contextmanager
def connect(session, *, session_dir=None, cli="alcedo-cli", timeout_ms=120000):
    """Attach to a named host. Exit closes only this client's batch process."""
    if not isinstance(session, str) or not session.strip():
        raise ValueError("An explicit session name is required")
    args = [cli, "--session", session]
    if session_dir is not None:
        args.extend(["--session-dir", Path(session_dir).resolve()])
    with tempfile.TemporaryFile() as log:
        batch = _start([*args, "batch"], subprocess.PIPE, subprocess.PIPE, log)

        def disconnect():
            with cleanup(batch.stdout.close), cleanup(batch.stdin.close):
                reap(batch)

        try:
            with _from_pipe(batch.stdout, batch.stdin, disconnect, timeout_ms) as client:
                yield client
        except ConnectionError as error:
            log.seek(max(0, log.tell() - 2048))
            if detail := log.read().decode(errors="replace").strip():
                error.add_note(detail)
            raise


def _await_host(host, record, log, timeout_ms):
    deadline = time.monotonic() + timeout_ms / 1000
    while not record.exists():
        if host.poll() is not None:
            log.seek(max(0, log.tell() - 2048))
            raise ConnectionError(f"Headless startup exited ({host.returncode}): "
                                  + log.read().decode(errors="replace"))
        if time.monotonic() >= deadline:
            raise ConnectionError("Headless startup timed out")
        time.sleep(0.05)
    try:
        data = json.loads(record.read_bytes())
    except (ValueError, OSError) as error:
        raise ConnectionError("Invalid headless session file") from error
    if data.get("pid") != host.pid or data.get("host_mode") != "headless":
        raise ConnectionError("Session does not belong to the launched headless process")


@contextmanager
def launch(project, *, cli="alcedo-cli", host=None, timeout_ms=120000):
    """Open an existing project in an owned headless host and reap it on every exit."""
    if type(timeout_ms) is not int or not 1 <= timeout_ms <= 2_000_000_000:
        raise ValueError("Invalid timeout_ms")
    executable = shutil.which(cli)
    if not executable:
        raise ConnectionError(f"Cannot find {cli}")
    if host is None:
        directory = Path(executable).resolve().parent
        name = "alcedo_main.exe" if os.name == "nt" else "alcedo_main"
        if sys.platform == "darwin" and directory.name == "MacOS":
            name = directory.parent.parent.stem
        host = directory / name
    session = uuid.uuid4().hex
    directory = tempfile.TemporaryDirectory(prefix="altraw-")
    root = directory.name
    with cleanup(directory.cleanup), tempfile.TemporaryFile() as log:
        process = _start([host, "--headless", "--project", Path(project).resolve(),
                          "--session", session, "--session-dir", root],
                         subprocess.DEVNULL, subprocess.DEVNULL, log)
        with cleanup(lambda: reap(process)):
            _await_host(process, Path(root, session + ".json"), log, timeout_ms)
            with connect(session, cli=executable, session_dir=root, timeout_ms=timeout_ms) as client:
                if client.host_mode != "headless" or process.poll() is not None:
                    raise ConnectionError("Lost the launched headless host")

                def shutdown():
                    client._channel.request("session.shutdown", {"timeout_ms": min(timeout_ms, 10000)})
                    try:
                        status = process.wait(timeout=10)
                    except subprocess.TimeoutExpired as error:
                        raise ConnectionError("Headless shutdown timed out") from error
                    if status:
                        raise ConnectionError(f"Headless host exited with status {status}")

                with cleanup(shutdown):
                    yield client
