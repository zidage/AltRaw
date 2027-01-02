#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Access committed photo metadata and the export writer's full-size pixels."""

import errno
import io
import os
from contextlib import contextmanager
from pathlib import Path
from tempfile import mkdtemp

from PIL import Image, ImageCms

from ._rpc import AltRawError, ConnectionError, TaskError, cleanup


class RenderError(AltRawError):
    """The export did not produce a usable SDR sRGB RGB8 PNG."""


@contextmanager
def _output_path():
    """Remove the export only. A consumer can save other files beside it."""
    root = Path(mkdtemp(prefix="altraw-render-"))
    directory = root.stat()
    path = root / "render.png"
    published = None

    def remove():
        if not root.exists() or not os.path.samestat(root.lstat(), directory):
            return
        if path.is_file() and not path.is_symlink():
            if published is None or os.path.samestat(path.stat(), published):
                path.unlink()
        try:
            root.rmdir()
        except OSError as error:
            if error.errno not in (errno.ENOTEMPTY, errno.EEXIST):
                raise

    with cleanup(remove):
        # Record the exported file before giving the caller access to its path.
        def identify():
            nonlocal published
            published = path.stat()

        yield path, identify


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
        record = self._session.call("library.info", element_ids=[self.element_id])
        items = record.get("items") if isinstance(record, dict) else None
        if (not isinstance(items, list) or len(items) != 1 or not isinstance(items[0], dict)
                or items[0].get("element_id") != self.element_id):
            raise ConnectionError("Expected metadata for the selected photo")
        return items[0]

    @contextmanager
    def render(self):
        """Export one committed photo. Close all file handles before leaving this block."""
        with _output_path() as (path, identify):
            root = path.parent
            job = self._session.call(
                "export.run", element_ids=[self.element_id], out_dir=str(root),
                file_name_pattern="render", format="PNG", bit_depth=8,
                require_rgb8_png=True, output_color="srgb", resize_mode="original",
                embed_icc_profile=True, include_metadata=False, include_gps=False,
            )
            if not isinstance(job, dict) or not isinstance(job.get("task_id"), str) or not job["task_id"]:
                raise RenderError("Missing export task ID")
            task = self._session.wait(job["task_id"])
            counts = task.get("counts", {})
            if (job.get("queued") != 1 or job.get("skipped") != 0 or counts.get("succeeded") != 1
                    or counts.get("failed") != 0 or counts.get("skipped") != 0):
                raise TaskError(task)
            files = list(root.iterdir())
            if files != [path] or path.is_symlink() or not path.is_file():
                raise RenderError("Expected one render.png")
            identify()
            _validate(path)
            yield path
