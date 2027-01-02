#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""List the commands of an explicit session without changing it."""

import argparse

import altraw

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("session")
parser.add_argument("--session-dir")
args = parser.parse_args()
with altraw.connect(args.session, session_dir=args.session_dir) as client:
    for command in client.describe()["commands"]:
        print(command["method"], command["description"])
