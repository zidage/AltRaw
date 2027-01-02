#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""One ordered JSON line exchange at a time on an owned connection."""

import json
import threading
from concurrent.futures import Future
from contextlib import contextmanager
from subprocess import TimeoutExpired


class AltRawError(Exception):
    """Base for session, protocol, command and output failures."""


class ConnectionError(AltRawError):
    """The connection cannot be used again. A write may have completed."""


class CommandError(AltRawError):
    """The registry's complete error, including any committed IDs in data."""

    def __init__(self, error):
        self.error = error
        self.code = error["code"]
        self.data = error.get("data")
        self.reason = self.data.get("reason") if isinstance(self.data, dict) else None
        super().__init__(error["message"])


class TaskError(AltRawError):
    """A terminal task with its original counts and message."""

    def __init__(self, task):
        self.task = task
        super().__init__(f"{task['task_id']} {task['state']}: {task.get('message', '')}")


@contextmanager
def cleanup(action):
    """Keep the initiating exception if cleanup also fails."""
    try:
        yield
    except BaseException as error:
        try:
            action()
        except Exception as secondary:
            error.add_note(f"Cleanup failed: {secondary}")
        raise
    else:
        action()


def reap(process):
    """Stop only the child for which we hold a process handle."""
    if process.poll() is None:
        process.kill()
    try:
        process.wait(timeout=5)
    except TimeoutExpired as error:
        raise ConnectionError(f"Process {process.pid} did not stop") from error


_LIMIT = 16 * 1024 * 1024


class Channel:
    """Own the binary streams and disconnect callback for batch or an action pipe."""

    def __init__(self, reader, writer, disconnect, timeout_ms):
        self.reader, self.writer = reader, writer
        self._disconnect = disconnect
        self.timeout_ms = timeout_ms
        self._id = 0
        self._busy = threading.Lock()

    @property
    def closed(self):
        return self._disconnect is None

    def close(self):
        if self._disconnect:
            disconnect, self._disconnect = self._disconnect, None
            disconnect()

    def _exchange(self, line, reply):
        try:
            self.writer.write(line)
            self.writer.flush()
            raw = self.reader.readline(_LIMIT + 1)
            if len(raw) > _LIMIT or not raw.endswith(b"\n"):
                raise ConnectionError("Missing, incomplete or oversized reply")
            reply.set_result(json.loads(raw))
        except Exception as error:
            reply.set_exception(error)

    def request(self, method, params):
        if not self._disconnect or not self._busy.acquire(False):
            raise ConnectionError("Session closed or already processing a command")
        try:
            return self._request(method, params)
        finally:
            self._busy.release()

    def _request(self, method, params):
        timeout = params.setdefault("timeout_ms", self.timeout_ms)
        if type(timeout) is not int or not 1 <= timeout <= 2_000_000_000:
            raise ValueError("timeout_ms must be a positive integer up to 2000000000")
        self._id += 1
        line = json.dumps(dict(id=self._id, method=method, params=params),
                          allow_nan=False).encode() + b"\n"
        if len(line) > _LIMIT:
            raise ValueError("Request exceeds 16 MiB")
        reply = Future()
        # Bound both pipe writes and reads, including a blocked or dead CLI.
        worker = threading.Thread(target=self._exchange, args=(line, reply), daemon=True)
        worker.start()
        try:
            try:
                response = reply.result(timeout / 1000 + 1)
            except TimeoutError as error:
                raise ConnectionError(f"{method} timed out waiting for batch") from error
            except (ValueError, OSError) as error:
                raise ConnectionError(f"{method}: {error}") from error
            if (not isinstance(response, dict) or type(response.get("id")) is not int
                    or response["id"] != self._id or ("error" in response) == ("result" in response)):
                raise ConnectionError("Unexpected batch reply or ID")
            if "result" in response:
                return response["result"]
            error = response["error"]
            if (not isinstance(error, dict) or type(error.get("code")) is not int
                    or not isinstance(error.get("message"), str)):
                raise ConnectionError("Invalid batch error")
            raise CommandError(error)
        except CommandError as error:
            if error.code == -32006:
                with cleanup(self.close):
                    raise
            raise
        except BaseException:
            with cleanup(self.close):
                raise
        finally:
            worker.join(timeout=1)
