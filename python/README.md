<!-- SPDX-License-Identifier: Apache-2.0 -->

# AltRaw Python SDK 1

Use Python 3.11 or later, Pillow 11 or later and AltRaw 0.4.0 with protocol 1
and the `require_rgb8_png` export option. Use the matching desktop and CLI
from one installation. The wheel does not contain the application.
Put the directory with `alcedo-cli` on PATH or pass its full path as `cli=`.
Use `host=` for a separately located desktop executable with `launch`.

The application build creates the wheel and installs its contents into the
private Python runtime. For an external virtual environment run from the repository root

```sh
python -m pip install build/debug/altraw-1.0.0-py3-none-any.whl
python python/examples/describe.py gui
```

Use `alcedo-cli session list` to find the exact name. The GUI must have automation
enabled. For a custom directory pass `session_dir=`. Each client uses one connection.
Use it from one thread and keep write access until asynchronous tasks finish.
Acquire once per sequence. A nested acquisition on the same client raises
`AltRawError` and leaves the outer writer in control.

```python
import altraw
from PIL import Image

with altraw.connect("gui") as client:
    item = client.call("library.list", limit=1)["items"][0]
    photo = client.photo(item["element_id"])
    print(photo.info().get("iso"))
    with client.control.acquire("Inspect"), photo.render() as path:
        with Image.open(path) as image:
            print(image.size, image.mode)
```

Use an open project with at least one photo. Missing capture fields stay absent.
Rendering exports the committed version at its developed dimensions, including crops.
The temporary SDR sRGB RGB8 PNG exists only inside the render block. Close files
inside it. Save copies elsewhere. If you add another file to this directory,
the SDK leaves that file and the directory in place. With NumPy installed,
use `numpy.array(image)` inside the block to retain the pixels.
HDR output is refused. Rendering uses write access.

`python python/examples/render.py project.alcd copy.png` opens an existing project
in a private headless process, **commits +0.5 EV on the first photo** and writes a
new PNG. Use a test project. Only launch shuts down its own host.

`client.describe()` lists command fields and units. Use `client.wait(task_id)` for a
returned task ID. Set `timeout_ms=` on connect or launch (default 120000 per command)
or override it on call or wait. Catch `altraw.AltRawError` or a specific subclass.
`CommandError` retains code, reason, data and the entire error. `TaskError.task`
retains terminal state, counts and any partial result. `RenderError` reports a
file mismatch. A timeout or lost connection closes the channel. On exit from
`launch`, the SDK checks the private host identity again if the channel closed.
It uses a new connection only to wait for pending work and request a clean exit.
It never replays the edit. Inspect committed edits and task state before continuing.
After user Stop, wait for permission before acquiring again.
