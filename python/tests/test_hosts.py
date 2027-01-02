#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Opt-in installed host checks. Use a desktop with Vulkan and GUI automation enabled."""

import json
import os
import subprocess
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

from PIL import Image

import altraw
from altraw._session import _await_host, _start, reap

CLI = os.environ.get("ALTRAW_TEST_CLI")
HOST = os.environ.get("ALTRAW_TEST_HOST")


@unittest.skipUnless(CLI and HOST, "Set ALTRAW_TEST_CLI and ALTRAW_TEST_HOST for live hosts")
class HostTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(patch.dict(os.environ, ALTRAW_CONTROL="must-not-authorize-batch"))

    def test_unknown_session_and_missing_project_leave_no_live_children(self):
        with self.assertRaises(altraw.ConnectionError):
            with altraw.connect("unknown", session_dir=self.root, cli=CLI):
                self.fail()
        with self.assertRaises(altraw.ConnectionError):
            with altraw.launch(self.root / "missing.alcd", cli=CLI, host=HOST, timeout_ms=15000):
                self.fail()

    def test_attached_gui_survives_exit_and_releases_disconnected_writer(self):
        gui = _start([HOST], subprocess.DEVNULL, subprocess.DEVNULL, subprocess.DEVNULL)
        self.addCleanup(reap, gui)
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            self.assertIsNone(gui.poll())
            records = json.loads(subprocess.check_output(
                [CLI, "--json", "session", "list"], timeout=10))
            matches = [r for r in records if r.get("pid") == gui.pid and r.get("host_mode") == "gui"]
            if matches:
                break
            time.sleep(0.2)
        else:
            self.fail("No session for the GUI process")
        name = matches[0]["session_name"]
        with altraw.connect(name, cli=CLI) as first:
            self.assertEqual(first.host_mode, "gui")
            state = first.call("control.acquire", holder_name="test")
            self.assertTrue(state["held"])
            self.assertNotIn("credential", state)
            with self.assertRaises(ValueError):
                first.call("session.shutdown")
            with altraw.connect(name, cli=CLI) as peer:
                with self.assertRaises(altraw.CommandError):
                    peer.call("control.release")
        self.assertIsNone(gui.poll())
        with altraw.connect(name, cli=CLI) as second:
            self.assertTrue(second.call("session.ping")["pong"])
            with second.control.acquire("test") as state:
                self.assertTrue(state["held"])
        self.assertIsNone(gui.poll())
        # Only the fixture closes the GUI it started. The public client has exited.
        auth = json.loads(subprocess.check_output(
            [CLI, "--session", name, "--json", "call", "control.acquire"],
            env={k: v for k, v in os.environ.items() if k != "ALTRAW_CONTROL"}, timeout=10))
        subprocess.run([CLI, "--session", name, "session", "stop"], check=True, timeout=30,
                       env=dict(os.environ, ALTRAW_CONTROL=auth["credential"]))
        self.assertEqual(gui.wait(10), 0)

    def test_committed_exposure_and_original_rgb_pixels_survive_owned_host_exit(self):
        import numpy

        raw = next(Path("altraw/tests/resources/sample_images/ci_rawfiles").glob("*DSC00800.ARW"))
        with tempfile.TemporaryFile() as log:
            creator = _start([HOST, "--headless", "--create", self.root, "sdk", "--session",
                              "create", "--session-dir", self.root, "--settings-dir", self.root],
                             subprocess.DEVNULL, subprocess.DEVNULL, log)
            record = self.root / "create.json"
            try:
                _await_host(creator, record, log, 60000)
                project = json.loads(record.read_bytes())["project_path"]
                subprocess.run([CLI, "--session-dir", self.root, "--session", "create",
                                "session", "stop"], check=True, timeout=30,
                               env={k: v for k, v in os.environ.items() if k != "ALTRAW_CONTROL"})
                self.assertEqual(creator.wait(10), 0)
            finally:
                reap(creator)

        children = []

        def track(*args):
            children.append(_start(*args))
            return children[-1]

        with patch("altraw._session._start", side_effect=track):
            with altraw.launch(project, cli=CLI, host=HOST) as client:
                self.assertEqual(client.host_mode, "headless")
                with client.control.acquire("Develop"):
                    job = client.call("library.import", paths=[str(raw.resolve())])
                    self.assertEqual(client.wait(job["task_id"])["counts"]["failed"], 0)
                    element = client.call("library.list", limit=1)["items"][0]["element_id"]
                    photo = client.photo(element)
                    info = photo.info()
                    self.assertTrue(info["camera_model"])
                    self.assertGreater(info["iso"], 0)
                    client.call("editor.open", element_id=element)
                    before = client.call("editor.history")["head_commit"]
                    client.call("editor.set", field="exposure", value=0.5)
                    head = client.call("editor.history")["head_commit"]
                    self.assertNotEqual(head, before)
                    output = self.root / "default"
                    job = client.call("export.run", element_ids=[element], out_dir=str(output),
                                      format="PNG", bit_depth=8, output_color="srgb", long_edge=512)
                    client.wait(job["task_id"])
                    with Image.open(next(output.glob("*.png"))) as original:
                        self.assertEqual(original.mode, "RGBA")
                    with photo.render() as path, Image.open(path) as image:
                        self.assertEqual(image.size, (5992, 3992))
                        self.assertEqual(image.mode, "RGB")
                        pixels = numpy.asarray(image)
                        self.assertEqual(pixels.dtype, numpy.uint8)
                        self.assertEqual(pixels.shape, (3992, 5992, 3))
                        self.assertGreater(pixels.max(), pixels.min())
                        print(info["camera_model"], info["iso"], head, pixels.shape, pixels.dtype)
                    self.assertFalse(path.parent.exists())
            self.assertEqual(len(children), 2)
            self.assertEqual(children[0].poll(), 0)
            self.assertIsNotNone(children[1].poll())
        with altraw.launch(project, cli=CLI, host=HOST) as reopened:
            reopened.call("editor.open", element_id=element)
            self.assertEqual(reopened.call("editor.get", fields=["exposure"])["values"]["exposure"],
                             0.5)

        # A timed-out read closes the batch. The SDK still owes the owned host a clean exit.
        with self.assertRaises(altraw.CommandError) as caught:
            with altraw.launch(project, cli=CLI, host=HOST) as writer:
                with writer.control.acquire("Deadline"):
                    writer.call("editor.open", element_id=element)
                    acknowledged = writer.call("editor.set", field="exposure", value=1.25)
                    task = next(t for t in writer.call("tasks.list")["tasks"]
                                if t.get("title") == "Deadline")
                    writer.wait(task["task_id"], timeout_ms=5)
        self.assertEqual(caught.exception.code, -32006)
        self.assertFalse(getattr(caught.exception, "__notes__", []))
        with altraw.launch(project, cli=CLI, host=HOST) as recovered:
            recovered.call("editor.open", element_id=element)
            self.assertEqual(recovered.call("editor.history")["head_commit"],
                             acknowledged["head_commit"])
            self.assertEqual(recovered.call("editor.get", fields=["exposure"])["values"]["exposure"],
                             1.25)
