---
name: alcedo-qml-ui
description: >
  AltRaw QML UI implementation skill for the unified workspace and editor
  adjustment panels. Use when adding or editing QML under alcedo_main, AppTheme
  tokens, the visual identity guide, DESIGN.md, IconActionButton, adjustment panels (Tone/Look/LUT/…),
  snapshot load/restore, toolbar SVGs, or when the agent might reach for Material
  style, ad-hoc colors, or fragile selection bindings. Triggers: "QML panel",
  "LUT panel", "appTheme", "DESIGN.md", "VI", "adjustment stack", "Material",
  "selectedPath", "loadFromSnapshot", "/alcedo-qml-ui".
---

# AltRaw QML UI

Use this project skill for all AltRaw UI work, including mockups and reviews.

## Before a mockup, implementation or review

1. Read the [visual identity guide](../../../docs/VI/README.md) and the
   [QML design guide](../../../altraw/src/ui/alcedo_main/DESIGN.md).
2. Identify the shared control or AppTheme role for each part of the design.
   Keep Qt Quick Controls on Basic. Do not import Material or add local theme values.
3. Apply the [state rules](../../../altraw/src/ui/alcedo_main/DESIGN.md#showing-state)
   and the [icon approval rules](../../../altraw/src/ui/alcedo_main/DESIGN.md#actions-and-input)
   before changing a control or assigning artwork.
4. Add missing shared values to AppTheme. Edit a guide only if a reusable rule
   or the visual identity changes. Keep feature decisions and test results in the
   relevant plan or pull request. Do not add entries for individual QML files.

## Dense catalogs and segmented controls

- Invert the whole selected row, including secondary icons. For favorites use
  `editorListFavoriteIdleColor` and `editorListFavoriteActiveColor` on dark rows
  and their `OnSelectedColor` variants on the light selection. Keep the star
  free of a separate hover background.
- In the LUT list, inset the selection with `spaceXs`. Use a single highlight on
  `ListView.contentItem` so recycled rows do not interrupt motion. Move it for
  nearby changes and fade it at the destination for long jumps.
- Use one neutral thumb for segmented navigation. Define hit size and spacing
  from AppTheme before computing the track and thumb positions.

---

## QML module and structure

1. New panel file → add to `ALCEDO_MAIN_QML_FILES` in
   `altraw/src/ui/alcedo_main/CMakeLists.txt`.
2. Reconfigure/build after CMake list changes.
3. First-class navbar panels need a panel key in
   `EditorSessionController::NormalizeAdjustmentPanel` (e.g. `"lut"`). Unknown
   keys collapse to `"tone"`.
4. Keep StackLayout indices in sync with the navigation model in `EditorAdjustmentStack`.
5. Prefer panels as explicit StackLayout children (stable objectNames for tests),
   not anonymous Repeaters, when tests assert `editorAdjustmentPanel_*`.

---

## Panel snapshot load / selection restore (critical)

This failure mode has repeated across QML refactors: open image → select control
value → leave editor workspace → re-enter → UI does not show the restored
selection.

### Required pattern (every adjustment panel)

1. **Each panel owns** `loadFromSnapshot(snapshot)` (Tone / Look / LUT model).
2. Stack fans out on `AdjustmentSnapshotChanged` and session bind; **also**
   `Component.onCompleted` with `lastAppliedRevision = -1` so first frame loads
   when session is already set without a change signal.
3. Panel also loads on `onEditorSessionChanged` and when late-bound models
   arrive (`onLutModelChanged` / equivalent).
4. Load path uses **property write** (load-only), not user edit APIs:
   - Good: `model.selectedPath = path` / plain value setters
   - Bad: `selectPath()` / `editValue()` that submit history commits
5. Missing snapshot field → clear to default (e.g. empty LUT path → None), do not
   leave stale UI state.

### Selection highlight bindings

**Do not** hide the selected key only inside a JS helper:

```qml
// BAD — selectedPath access inside the function is often not tracked
readonly property bool entrySelected: root.isPathSelected(path, kind)
function isPathSelected(path, kind) {
    return path === root.lutModel.selectedPath  // dep may not invalidate
}
```

**Do** expose a panel-level alias the delegate binds:

```qml
// GOOD — binding re-evaluates when selection changes or snapshot loads
readonly property string selectedPath: lutModel ? String(lutModel.selectedPath || "") : ""
readonly property string selectedPathNormalized: normalizePath(selectedPath)

readonly property bool entrySelected: {
    var _dep = root.selectedPath  // establish dependency
    return root.isPathSelected(modelData.path, modelData.kind)
}
```

Normalize paths for compare (`\` → `/`, case) when OS path forms differ between
snapshot and catalog entries.

### Selection vs list rebuild / scroll

- User **click selection** must **not** rebuild the whole list or force
  `positionViewAtIndex(..., Contain)` (pins the row to the viewport bottom).
- Prefer: model emits `selectedPathChanged` **without** `entriesChanged` for
  highlight-only updates; QML derives selected from `selectedPath`.
- Structural rebuilds (catalog refresh, filter, sort, favorites-only) may
  preserve `contentY` and only scroll if the selected row is fully off-screen.
- When restoring an existing LUT path, skip the catalog refresh so the scroll
  position stays unchanged.

---

## Testing expectations

Use the [visual review checks](../../../altraw/src/ui/alcedo_main/DESIGN.md#review-and-maintenance).
For adjustment and catalog panels, check the model and its callers. Follow the repository
[test rules](../../../docs/dev/build_and_test.md#tests) for offscreen QML input.

1. **Model unit tests** — load-only vs submit, no spurious `entriesChanged` on
   select, favorites, filter.
2. **QML harness tests** (see `editor_lut_browser_panel_qml_test.cpp` pattern):
   - Load production QML via `Loader` + `appTheme` context
   - Controllable fake model when filesystem catalog is unnecessary
   - Assert `selectedPath` after `loadFromSnapshot`
   - Assert `contentY` stable after select / click
   - Assert VI tokens equal `AppTheme` getters (no literal drift)
3. **Workspace shell** — navbar keys and stack indices when adding a panel.
4. Register new test targets in `altraw/tests/ui/CMakeLists.txt`.
5. Name each test for the behavior it checks.

---

## Anti-patterns (from real incidents)

| Symptom | Cause | Fix |
| --- | --- | --- |
| UI fails to start after new QML | File not in `ALCEDO_MAIN_QML_FILES` | Register + reconfigure |
| LUT nav snaps to Tone | `NormalizeAdjustmentPanel` missing key | Add `"lut"` (etc.) |
| Icons explode / NaN layout | Missing `navHit` / spacing props | Define from `appTheme` |
| Material-looking padding / chrome | Material style or Material Button | Basic + IconActionButton |
| Selected row not restored | Binding / load ownership wrong | Panel `loadFromSnapshot` + `selectedPath` alias |
| Click jumps list to bottom | rebuild + `ListView.Contain` on select | No entries rebuild on select; preserve contentY |
| Star/badge invisible on selected | No invert tokens | `editorListFavorite*OnSelected` / badge invert |
| Toolbar icons look mismatched | Different stroke-width/color in SVG | Check the approved artwork and the shared icon style |

---

## Workflow for a new adjustment panel

1. Map the design to shared controls and AppTheme roles.
2. QML panel with `objectName`, theme props, `loadFromSnapshot`, selection alias.
3. Wire StackLayout + navbar + `NormalizeAdjustmentPanel`.
4. CMake QML list.
5. Model load-only vs submit APIs.
6. QML + model tests.
7. Manual: select → switch library/editor workspace → re-open → selection still
   shown; click mid-list → contentY stable.

---

## Canonical references

- Visual identity: `docs/VI/README.md`
- QML design: `altraw/src/ui/alcedo_main/DESIGN.md`
- Tokens: `altraw/src/include/ui/alcedo_main/app_theme.hpp`
- Style: `altraw/src/ui/alcedo_main/main.cpp` (`QQuickStyle::Basic`)
- Icon action: `qml/IconActionButton.qml`
- Stack fan-out: `qml/EditorAdjustmentStack.qml`
- Example panels: `qml/EditorLutBrowserPanel.qml` (rail page over a C++ list model),
  `qml/EditorTonePanel.qml` (adjustment page)
- Example tests: `tests/ui/editor_lut_browser_panel_qml_test.cpp`,
  `tests/ui/editor_look_model_test.cpp`
