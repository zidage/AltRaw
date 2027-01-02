# Portrait Retouch

Open a photo. Select **Portrait** in the editor rail. Each button adds editable Grades to
the current version. Undo operates on each command. A failure stops the action and keeps
the completed edits. Close the current mask tool before you run another action.

**Local Smooth** prepares a Soft Grade. Paint on its empty mask with a soft brush at
20% flow. **Dodge & Burn** prepares two parallel Grades with the same input. Paint on
Dodge at 5% flow to increase exposure. Select the Burn mask to decrease exposure.
The exposure adjustments are +0.5 and −0.5 EV. Both masks start with zero coverage.

For the other five buttons, choose **All Skin**, **Face Skin** or **Body Skin**.
Install AI Mask model set v2 in Settings first. Check the mask after detection.
Use a subtractive brush to exclude eyes, lips, brows or other areas when necessary.

| Button | Adjustment |
| --- | --- |
| Natural | Apply the Natural preset. |
| Soft | Apply the Soft preset. |
| Brighten | Set skin brightness to +15. |
| Rosy | Set skin rosiness to 12. |
| Even Skin Tone | Apply the Even Skin Tone preset with zero smoothing. |

## Python

Use the same action in a connected session with a photo open. The following example
applies Natural to face skin. The result contains parallel arrays of Grade and mask IDs.

```python
with client.control.acquire("Retouch"):
    result = client.call("plugins.execute", command="org.altraw.portrait.natural",
                         params={"area": "face_skin"})
    grade, mask = result["node_ids"][0], result["mask_ids"][0]
```

Use the command suffixes `local_smooth`, `dodge_burn`, `natural`, `soft`, `brighten`,
`rosy` and `even_tone`. The area values are `skin` (default), `face_skin` and `body_skin`.
The brush actions ignore the area. A headless call returns IDs without selecting a tool.
Dodge precedes Burn in the two arrays. Use `masks.update` to paint by ID.

## Extension text

A built-in package can name a JSON catalog in its manifest with `translations`.
List that file with the other verified resources. Supply the same nonempty message keys
in `en` and `zh-CN`. Use the keys for the package name, description, entry labels,
controls and choice labels. Each choice value stays the same in every language.
See the [example catalog](../../plugins/org.altraw.portrait/messages.json).

The host passes the effective application language as `ctx.language` to each action.
Use `ctx.tr("dodge")` to obtain the text for a key. A missing key raises an error.
The panel follows a language change immediately. Each action uses the language at launch.
A saved Grade name keeps the text the action wrote. Users can rename it.

## Project compatibility

Save and reopen unpainted brush masks with a build that supports empty brush masks.
Older builds can reject these records. Existing painted masks keep their stroke history.
