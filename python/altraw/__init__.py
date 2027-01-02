#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""AltRaw local automation API."""

from ._rpc import AltRawError, CommandError, ConnectionError, TaskError
from ._session import connect, launch
from ._photo import RenderError

API_VERSION = 1
__all__ = ["API_VERSION", "AltRawError", "CommandError", "ConnectionError", "TaskError",
           "RenderError", "connect", "launch"]
