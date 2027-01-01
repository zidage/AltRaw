# Spot Healing with alcedo-cli

Open the photo with `editor.open`. Use `--session <name>` to select a session.
In a GUI session, acquire control before you write and release it when you finish.
Finish the current tool before you send a repair command.

## Coordinates

Run `repairs.list` first. Its `width` and `height` describe the full reference image.
Measure positions in pixels from the top left before the user's crop and rotation.
Do not use coordinates from a resized preview. The radius is in reference pixels
from 1 through 128. A point at (0.5, 0.5) is the center of the first pixel.

## Add a repair

These PowerShell examples use an open photo with enough room around each point.
The first command asks Vulkan to find texture. The second uses the specified source.

```powershell
alcedo-cli --json call repairs.list
alcedo-cli --json call repairs.add '{"points":[{"x":300,"y":210}],"radius":8,"note":"Remove dust"}'
alcedo-cli --json call repairs.add '{"points":[{"x":320,"y":260},{"x":350,"y":280}],"radius":6,"source":{"x":320,"y":320},"mode":"clone"}'
```

- One point makes a disc. Two or more points make a stroke. The editor samples
  the segments at the same spacing as the Spot Healing brush.
- `heal` is the default. It matches the source texture to the target boundary.
  `clone` copies the source directly. Clone and initially disabled repairs require a source.
- `source` corresponds to the first point. The offset applies to the whole stroke.
  Allow space for the translated stroke and its sampling boundary.

## Inspect and change a repair

Each single write returns `repair_id` and `head_commit`. Replace `ID` with the returned ID.

```powershell
alcedo-cli --json call repairs.list '{"repair_id":"ID","offset":0,"limit":100}'
alcedo-cli --json call repairs.update '{"repair_id":"ID","radius":9,"enabled":true}'
alcedo-cli --json call repairs.update '{"repair_id":"ID","source":{"x":255,"y":190},"mode":"heal"}'
alcedo-cli --json call repairs.find_source '{"repair_id":"ID"}'
alcedo-cli --json call repairs.remove '{"repair_id":"ID"}'
```

Without an ID, `list` pages through repairs in document order. Each row includes
the first target point, the saved source, the radius, mode, enabled state and sample count.
With an ID, `offset` and `limit` page through that repair's sampled centers instead.
Offsets start at zero. The default limit is 256 and the maximum is 4096.
`total` always counts the repairs on the active Version.

`update` changes only the specified fields. To replace a path, supply `points`.
Moving the target keeps the saved source. Only `find_source` repeats the search
for an existing repair. It preserves the path, mode and position in the list.

## Apply several edits together

```powershell
$edits = @(
  @{ action = 'add'; points = @(@{ x = 300; y = 210 }); radius = 8 }
  @{ action = 'add'; points = @(@{ x = 410; y = 280 }); radius = 6; source = @{ x = 440; y = 290 } }
)
$params = @{ edits = $edits; note = 'Clean the cheek' } | ConvertTo-Json -Depth 8 -Compress
alcedo-cli --json call repairs.batch $params
```

Each of the 1 to 1024 entries has an `action` of `add`, `update`, `find_source` or
`remove` and the fields of that command. Set one optional `note` on the batch.
The result gives `repair_ids` in request order and one `head_commit`.
Use `editor.undo` or `editor.redo` for the entire edit. No change writes no commit.

For a long list, send one request on standard input to avoid command-line length
limits. Use this form instead of the preceding call. The outer `batch` reads one
JSON request per line. The inner `repairs.batch` groups the edits into one history entry.

```powershell
$request = @{ method = 'repairs.batch'; params = @{ edits = $edits; note = 'Clean the cheek' } }
$request | ConvertTo-Json -Depth 10 -Compress | alcedo-cli --json --timeout 240000 batch
```

An invalid edit or failed search cancels the batch before publication.
If the frame fails after publication, the error includes the committed head and IDs.
After a timeout or a lost reply, check `repairs.list` and `editor.history` before
you submit another add. Save with `editor.close` and `project.save`.
