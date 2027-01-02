#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Check native imports, provenance, notices and installed bytes without network access."""

import sys
from pathlib import Path


def verify(root):
    if not sys.flags.isolated or not sys.dont_write_bytecode:
        raise RuntimeError("Run the installed interpreter with -I -B")
    if Path(sys.prefix).resolve() != root or Path(sys.executable).resolve().parent not in (
        root, root / "bin"
    ):
        raise RuntimeError(f"Unexpected Python installation: {sys.executable}")
    if sys.version_info[:3] != (3, 13, 18) or "t" in getattr(sys, "abiflags", ""):
        raise RuntimeError(sys.version)
    for path in sys.path:
        if not Path(path).resolve().is_relative_to(root):
            raise RuntimeError(f"External import path: {path}")

    import altraw
    import numpy
    import pip
    from PIL import Image
    from importlib.metadata import distribution

    versions = (("altraw", "1.0.0"), ("numpy", "2.6.0"), ("pillow", "13.0.0"), ("pip", "26.3.1"))
    for package, version in versions:
        dist = distribution(package)
        if dist.version != version or not any(
            "dist-info/licenses/LICENSE" in str(p) and dist.locate_file(p).is_file()
            for p in dist.files
        ):
            raise RuntimeError(f"Check {package} {version} and its license")
    if altraw.API_VERSION != 1:
        raise RuntimeError("Unexpected AltRaw API")
    for module in (altraw, numpy, pip, Image):
        if not Path(module.__file__).resolve().is_relative_to(root):
            raise RuntimeError(module.__file__)
    license_file = "LICENSE.txt" if sys.platform == "win32" else "lib/python3.13/LICENSE.txt"
    if not (root / license_file).is_file():
        raise RuntimeError("Missing CPython license")
    if Image.fromarray(numpy.array([[17]], dtype=numpy.uint8)).getpixel((0, 0)) != 17:
        raise RuntimeError("NumPy and Pillow pixel transfer failed")
    size = sum(p.stat().st_size for p in root.rglob("*") if not p.is_symlink() and p.is_file())
    print(f"CPython {sys.version.split()[0]}, pip {pip.__version__}, NumPy {numpy.__version__}, "
          f"Pillow {Image.__version__}: {size} bytes in {root}")


if __name__ == "__main__":
    verify(Path(sys.argv[1]).resolve())
