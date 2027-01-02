#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Develop the first photo of an existing project and copy the result."""

import argparse
import shutil
from pathlib import Path

import altraw

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("project", type=Path)
parser.add_argument("output", type=Path)
args = parser.parse_args()
with altraw.launch(args.project) as client, client.control.acquire("Develop"):
    element = client.call("library.list", limit=1)["items"][0]["element_id"]
    photo = client.photo(element)
    info = photo.info()
    print(info.get("camera_model"), info.get("iso"))
    client.call("editor.open", element_id=element)
    client.call("editor.set", field="exposure", value=0.5)
    with photo.render() as path, args.output.open("xb") as output, path.open("rb") as source:
        shutil.copyfileobj(source, output)
