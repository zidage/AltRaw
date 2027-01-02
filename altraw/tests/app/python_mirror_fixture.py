#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Test-only transport for the packaged pip. No edits to the application runtime."""

import os
import sys
from pathlib import Path
from urllib.parse import urlsplit

from pip._internal.network.session import PipSession

request = PipSession.request
root = Path(sys.prefix)
index = sys.argv[sys.argv.index("--index-url") + 1] if "--index-url" in sys.argv else ""


def fixture(self, method, url, *args, **kwargs):
    """Serve local index pages and real wheel files through pip's file adapter."""
    if urlsplit(index).hostname != "mirror.invalid":
        return request(self, method, url, *args, **kwargs)
    assert url.startswith(index + "/"), url
    assert sys.flags.isolated and sys.dont_write_bytecode
    assert not any(k in os.environ for k in ("PYTHONPATH", "PIP_INDEX_URL", "PIP_EXTRA_INDEX_URL"))
    assert os.environ["PIP_CONFIG_FILE"] == os.devnull
    for flag in ("--no-input", "--isolated", "--require-hashes", "--no-deps",
                 "--no-cache-dir", "--only-binary=:all:", "--disable-pip-version-check"):
        assert flag in sys.argv, flag
    assert sys.argv.count("--index-url") == 1 and "--extra-index-url" not in sys.argv
    with (root / "requests.txt").open("a", encoding="utf8") as log:
        print(Path.cwd(), url, sep="\t", file=log)
    mode, name = urlsplit(url).path.strip("/").split("/")
    if name.endswith(".whl"):
        source = Path("@actions_downloads@") / name
        if mode == "wrong" and name.startswith("pillow"):
            source = Path.cwd() / "corrupt.whl"
            source.write_bytes(b"incorrect content")
    else:
        source = Path.cwd() / "index.html"
        if mode == "missing":
            source.write_text("")
        else:
            wheel = {"numpy": "@actions_numpy@", "pillow": "@actions_pillow@"}[name]
            source.write_text(f'<a href="{index}/{wheel}">{wheel}</a>')
    return request(self, method, source.as_uri(), *args, **kwargs)


PipSession.request = fixture
