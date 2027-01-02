#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Access committed photo metadata and the export writer's full-size pixels."""

import io
from contextlib import contextmanager
from pathlib import Path
from tempfile import TemporaryDirectory

from PIL import Image, ImageCms

from ._rpc import AltRawError, TaskError, cleanup


class RenderError(AltRawError):
    """The export did not produce a usable SDR sRGB RGB8 PNG."""


def _validate(path):
    # Pillow exposes 16-bit truecolor as RGB too. Inspect original IHDR bytes.
    try:
        with path.open("rb") as stream:
            header = stream.read(26)
        if header[12:16] != b"IHDR" or header[24:26] != b"\x08\x02":
            raise RenderError("Expected PNG truecolor, 8 bits per channel")
        with Image.open(path, formats=["PNG"]) as image:
            if image.mode != "RGB" or "transparency" in image.info or image.is_animated:
                raise RenderError("Expected one opaque RGB image")
            profile = image.info.get("icc_profile")
            if not profile:
                raise RenderError("Missing sRGB profile")
            # The writer uses the system sRGB profile on macOS.
            icc = ImageCms.ImageCmsProfile(io.BytesIO(profile))
            if "srgb" not in ImageCms.getProfileDescription(icc).lower():
                raise RenderError("Expected an sRGB profile")
            image.verify()
    except (OSError, ValueError, SyntaxError, ImageCms.PyCMSError, Image.DecompressionBombError) as e:
        raise RenderError(f"Invalid PNG: {e}") from e


class Photo:
    """Reference by library element ID, valid in the selected project."""

    def __init__(self, session, element_id):
        self._session = session
        self.element_id = element_id

    def info(self):
        """Return library.info fields as supplied. Missing EXIF fields stay absent."""
        return self._session.call("library.info", element_ids=[self.element_id])["items"][0]

    @contextmanager
    def render(self):
        """Export one committed photo. Close all file handles before leaving this block."""
        directory = TemporaryDirectory(prefix="altraw-render-")
        with cleanup(directory.cleanup):
            root = Path(directory.name)
            job = self._session.call(
                "export.run", element_ids=[self.element_id], out_dir=str(root),
                file_name_pattern="render", format="PNG", bit_depth=8,
                require_rgb8_png=True, output_color="srgb", resize_mode="original",
                embed_icc_profile=True, include_metadata=False, include_gps=False,
            )
            task = self._session.wait(job["task_id"])
            counts = task["counts"]
            if (job["queued"] != 1 or job["skipped"] or counts["succeeded"] != 1
                    or counts["failed"] or counts["skipped"]):
                raise TaskError(task)
            files = list(root.iterdir())
            if (len(files) != 1 or files[0].name.lower() != "render.png"
                    or files[0].is_symlink() or not files[0].is_file()):
                raise RenderError("Expected one render.png")
            _validate(files[0])
            yield files[0]
