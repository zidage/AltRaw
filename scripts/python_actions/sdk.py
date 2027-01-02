#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Build a reproducible, pure Python wheel offline with the packaged interpreter."""

import base64
import csv
import hashlib
import io
import sys
import sysconfig
from pathlib import Path
from zipfile import ZipFile, ZipInfo, ZIP_DEFLATED


def build(destination):
    source = Path(__file__).resolve().parents[2]
    package = source / "python"
    info = "altraw-1.0.0.dist-info"
    modules = ("__init__.py", "_photo.py", "_rpc.py", "_session.py")
    files = {f"altraw/{name}": (package / "altraw" / name).read_bytes() for name in modules}
    files[f"{info}/licenses/LICENSE"] = (source / "LICENSE").read_bytes()
    files[f"{info}/METADATA"] = (
        b"Metadata-Version: 2.4\nName: altraw\nVersion: 1.0.0\n"
        b"Summary: Control a local AltRaw session\n"
        b"Requires-Python: >=3.11\nRequires-Dist: Pillow>=11\n"
        b"License-Expression: Apache-2.0\nLicense-File: LICENSE\n"
        b"Description-Content-Type: text/markdown\n\n" + (package / "README.md").read_bytes()
    )
    files[f"{info}/WHEEL"] = b"Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: py3-none-any\n"
    record = io.StringIO()
    rows = csv.writer(record)
    for name, data in files.items():
        digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=")
        rows.writerow([name, "sha256=" + digest.decode(), len(data)])
    rows.writerow([f"{info}/RECORD", "", ""])
    files[f"{info}/RECORD"] = record.getvalue().encode()
    with ZipFile(destination, "w") as wheel:
        for name, data in files.items():
            wheel.writestr(ZipInfo(name), data, compress_type=ZIP_DEFLATED)


if __name__ == "__main__":
    output = Path(sys.argv[1])
    build(output)
    if sys.argv[2:3] == ["--stage"]:
        if not sys.flags.isolated or Path(sys.prefix).resolve() != Path(sys.argv[3]).resolve():
            raise RuntimeError("Use the private interpreter to stage the SDK")
        with ZipFile(output) as wheel:
            wheel.extractall(sysconfig.get_path("purelib"))
