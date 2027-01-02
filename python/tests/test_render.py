#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

import shutil
import tempfile
import unittest
from pathlib import Path

from PIL import Image, ImageCms

import altraw
from altraw._photo import Photo


class Export:
    """Write only at task completion, as the real writer publishes a temporary file."""

    def __init__(self, mode="RGB", profile="sRGB", state="succeeded"):
        self.mode, self.profile, self.state = mode, profile, state

    def call(self, method, **params):
        self.request = (method, params)
        self.path = Path(params["out_dir"], "render.png")
        return dict(task_id="export", queued=1, skipped=0)

    def wait(self, task_id):
        if self.state == "failed":
            raise altraw.TaskError(dict(state="failed", task_id=task_id))
        icc = ImageCms.ImageCmsProfile(ImageCms.createProfile(self.profile)) if self.profile else None
        Image.new(self.mode, (17, 13)).save(self.path, icc_profile=icc.tobytes() if icc else None)
        return dict(state="succeeded", task_id=task_id,
                    counts=dict(succeeded=1, failed=0, skipped=int(self.state == "partial")))


class RenderTests(unittest.TestCase):
    def test_render_preserves_caller_files_and_replacements(self):
        for replace in (False, True):
            with self.subTest(replace=replace), Photo(Export(), 9).render() as path:
                self.addCleanup(shutil.rmtree, path.parent, ignore_errors=True)
                note = path.with_name("note.txt")
                note.write_bytes(b"caller")
                if replace:
                    note.replace(path)
            self.assertEqual((path if replace else note).read_bytes(), b"caller")
            if not replace:
                self.assertFalse(path.exists())

    def test_path_lifetime_and_full_size_request(self):
        export = Export()
        with tempfile.TemporaryDirectory() as root:
            other = Path(root, "render.png")
            other.write_bytes(b"untouched")
            with self.assertRaisesRegex(RuntimeError, "consumer"), Photo(export, 9).render() as path:
                self.assertTrue(path.exists())
                method, params = export.request
                self.assertEqual(method, "export.run")
                self.assertEqual(params["element_ids"], [9])
                self.assertEqual(params["resize_mode"], "original")
                self.assertEqual(params["output_color"], "srgb")
                self.assertTrue(params["require_rgb8_png"])
                raise RuntimeError("consumer")
            self.assertEqual(other.read_bytes(), b"untouched")
            self.assertFalse(export.path.parent.exists())

    def test_wrong_channels_depth_profile_or_partial_export_never_yields_pixels(self):
        for export in [Export("RGBA"), Export("I;16"), Export(profile=None), Export(profile="LAB"),
                       Export(state="failed"), Export(state="partial")]:
            error = altraw.RenderError if export.state == "succeeded" else altraw.TaskError
            with self.subTest(export=export), self.assertRaises(error), Photo(export, 9).render():
                self.fail()
            self.assertFalse(export.path.parent.exists())
