#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import altraw
from altraw._session import _from_pipe

DESCRIPTION = {"protocol_version": 1, "host_mode": "gui", "commands": [
    {"method": "export.run", "params_schema": {"properties": {"require_rgb8_png": {}}}}
]}


def answers(*replies):
    return io.BytesIO(b"".join(json.dumps(dict(id=i, **reply)).encode() + b"\n"
                              for i, reply in enumerate(replies, 1)))


class PipeTests(unittest.TestCase):
    def setUp(self):
        self.sent = io.BytesIO()
        self.closed = 0

    def close(self):
        self.closed += 1

    def pipe(self, *replies):
        return _from_pipe(answers({"result": DESCRIPTION}, *replies), self.sent, self.close)

    def test_missing_capture_fields_remain_absent_and_shutdown_never_reaches_gui(self):
        with self.pipe({"result": {"items": [{"element_id": 7}]}}) as client:
            self.assertEqual(client.photo(7).info(), {"element_id": 7})
            with self.assertRaises(ValueError):
                client.call("session.shutdown")
        self.assertEqual(self.closed, 1)
        requests = [json.loads(line) for line in self.sent.getvalue().splitlines()]
        self.assertEqual([r["method"] for r in requests], ["session.describe", "library.info"])
        self.assertEqual(requests[-1]["params"]["element_ids"], [7])

    def test_incompatible_protocol_or_missing_export_option_closes_before_write(self):
        for desc in [dict(DESCRIPTION, protocol_version=2), dict(DESCRIPTION, commands=[])]:
            with self.assertRaises(altraw.AltRawError):
                with _from_pipe(answers({"result": desc}), self.sent, self.close):
                    self.fail()
        self.assertEqual(self.closed, 2)

    def test_malformed_description_metadata_and_task_raise_sdk_errors(self):
        for desc in (None, [], {}, dict(DESCRIPTION, commands=[None]),
                     dict(DESCRIPTION, protocol_version=True)):
            with self.subTest(description=desc), self.assertRaises(altraw.AltRawError):
                with _from_pipe(answers({"result": desc}), self.sent, self.close):
                    self.fail()
        with self.pipe({"result": {"items": []}}, {"result": {"task_id": "wrong"}}) as client:
            with self.assertRaises(altraw.ConnectionError):
                client.photo(7).info()
            with self.assertRaises(altraw.ConnectionError):
                client.wait("t")

    def test_nested_control_cannot_release_the_outer_writer(self):
        with self.pipe({"result": {"held": True}}, {"result": {"held": False}}) as client:
            with client.control.acquire("same"):
                with self.assertRaises(altraw.AltRawError), client.control.acquire("same"):
                    self.fail()
                self.assertNotIn(b"control.release", self.sent.getvalue())
        self.assertEqual(self.sent.getvalue().count(b"control.acquire"), 1)
        self.assertEqual(self.sent.getvalue().count(b"control.release"), 1)

    def test_context_does_not_release_a_later_manual_acquisition(self):
        with self.pipe({"result": {"held": True}}, {"result": {"held": False}},
                       {"result": {"held": True}}) as client:
            with client.control.acquire("first"):
                client.call("control.release")
                client.call("control.acquire", holder_name="second")
            with self.assertRaises(altraw.AltRawError), client.control.acquire("second"):
                self.fail()
        self.assertEqual(self.sent.getvalue().count(b"control.release"), 1)

    def test_stop_preserves_commits_and_requires_explicit_reacquisition(self):
        error = dict(code=-32004, message="Stopped", data=dict(reason="Stop", committed_ids=[8]))
        with self.pipe({"result": {"held": True}}, {"error": error},
                       {"result": {"held": True}}, {"result": {"held": False}}) as client:
            with self.assertRaises(altraw.CommandError) as caught:
                with client.control.acquire("A"):
                    client.call("editor.set", field="exposure", value=0.5)
            self.assertEqual(caught.exception.error, error)
            self.assertEqual(caught.exception.reason, "Stop")
            self.assertNotIn(b"control.release", self.sent.getvalue())
            self.assertEqual(self.sent.getvalue().count(b"control.acquire"), 1)
            with client.control.acquire("A") as state:
                self.assertTrue(state["held"])

    def test_command_failure_preserves_commits_even_when_release_fails(self):
        error = dict(code=-32007, message="Failed", data=dict(reason="Failed", committed_ids=[8]))
        with self.pipe({"result": {"held": True}}, {"error": error},
                       {"error": dict(code=-32003, message="No control")}) as client:
            with self.assertRaises(altraw.CommandError) as caught:
                with client.control.acquire("A"):
                    client.call("editor.set", field="exposure", value=0.5)
        self.assertEqual(caught.exception.error, error)
        self.assertEqual(caught.exception.reason, "Failed")
        self.assertIn("No control", caught.exception.__notes__[0])

    def test_task_error_keeps_partial_result(self):
        task = dict(task_id="t", state="failed", counts={"succeeded": 1}, result={"applied_ids": [9]})
        with self.pipe({"result": task}) as client, self.assertRaises(altraw.TaskError) as caught:
            client.wait("t")
        self.assertEqual(caught.exception.task, task)

    def test_success_state_with_failed_items_retains_result(self):
        task = dict(task_id="paste", state="succeeded", result={"applied_ids": [1], "failure_count": 1})
        with self.pipe({"result": task}) as client, self.assertRaises(altraw.TaskError) as caught:
            client.wait("paste")
        self.assertEqual(caught.exception.task, task)

    def test_timeout_revokes_channel_and_never_replays_write(self):
        with self.pipe({"error": dict(code=-32006, message="expired")}) as client:
            with self.assertRaises(altraw.CommandError) as caught:
                client.call("editor.set", field="exposure", value=1, timeout_ms=10)
            self.assertEqual(caught.exception.code, -32006)
            self.assertEqual(self.closed, 1)
            with self.assertRaises(altraw.ConnectionError):
                client.describe()
        self.assertEqual(self.sent.getvalue().count(b"editor.set"), 1)
        self.assertEqual(self.closed, 1)

    def test_lost_or_wrong_reply_closes_pipe(self):
        for reply in [b"", b"{", b"malformed\n", b'{"id":2,"result":{}}\n']:
            with self.assertRaises(altraw.ConnectionError):
                with _from_pipe(io.BytesIO(reply), self.sent, self.close):
                    self.fail()
        self.assertEqual(self.closed, 4)

    def test_unresponsive_batch_is_reaped_after_deadline(self):
        child = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(30)"],
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        with patch("altraw._session._start", return_value=child):
            with self.assertRaisesRegex(altraw.ConnectionError, "timed out"):
                with altraw.connect("silent", timeout_ms=10):
                    self.fail()
        self.assertIsNotNone(child.poll())
        self.assertTrue(child.stdin.closed and child.stdout.closed)

    def test_launch_timeout_reaps_owned_child_and_removes_private_directory(self):
        child = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(30)"])
        with patch("altraw._session._start", return_value=child) as start:
            with self.assertRaisesRegex(altraw.ConnectionError, "startup timed out"):
                with altraw.launch("missing", cli=sys.executable, timeout_ms=10):
                    self.fail()
        self.assertIsNotNone(child.poll())
        self.assertFalse(Path(start.call_args.args[0][-1]).exists())

    def test_shutdown_refusal_preserves_original_error_and_reaps_owned_host(self):
        child = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(30)"])
        client = Mock(host_mode="headless")
        client._channel.closed = False
        client.call.return_value = {"idle": True}
        client._channel.request.side_effect = altraw.CommandError(dict(code=-32005, message="Busy"))
        with patch("altraw._session._start", return_value=child), patch(
            "altraw._session._await_host"
        ), patch("altraw._session.connect") as connect:
            connect.return_value.__enter__.return_value = client
            with self.assertRaisesRegex(ValueError, "original") as caught:
                with altraw.launch("project", cli=sys.executable):
                    raise ValueError("original")
            self.assertIn("Busy", caught.exception.__notes__[0])
            self.assertIsNotNone(child.poll())
            client._channel.request.assert_called_once()

    def test_connect_requires_named_session(self):
        with self.assertRaises(ValueError), altraw.connect(" "):
            self.fail()
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaises(altraw.ConnectionError), altraw.connect(
                    "unknown", session_dir=root, cli=Path(root, "absent")):
                self.fail()
