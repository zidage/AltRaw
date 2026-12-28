<!-- Copyright 2026 Yurun Zi -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Edit parallel corrections in Nodes and Layers

2026-12-26. **Implementation complete on Windows.** [#1737](https://github.com/zidage/AltRaw/issues/1737), plan 3 of 3.
Implementation progress **10/10** on `feature/mixer-editor` in [PR #1744](https://github.com/zidage/AltRaw/pull/1744).
ME5a covers the two views. ME5b covers changes to the graph from Layers. Keep ME6–ME9 in their original order.
Audit revision [a341f9054](https://github.com/zidage/AltRaw/commit/a341f90549efdacd68185ace78299cf4494788d2) on [#1743](https://github.com/zidage/AltRaw/pull/1743).
See [ME9](#me9-completion-record-2026-12-26) for Windows results, failures and unavailable platform checks.

[CLI automation for nodes and masks, #1745](https://github.com/zidage/AltRaw/issues/1745) uses the ME1 and ME2 editing operations.
Its three phases cover named graph connections, masks on a specific Grade and repeatable tests through the CLI.
Track those results in #1745. ME9 retains the editor checks below.

## Product decisions

A photographer can adjust sky, mountain and water independently from one balanced image.
Show the same edits as connections in Nodes and as groups in Layers.
Keep one document, one selection and one history. Moving a card changes only its position.

- Keep the vertical canvas in the existing left rail. Use compact name rows and curved connections.
- Show a Mask drawer below each masked Grade. Keep operation changes in Layers and the Mask controls.
- Offer three illustrated Add commands on right-click. Show the current shortcut on the right of each command.
  Use the same commands from the switch menu and keyboard. Create complete, connected branches in one edit.
- Show Mixer controls on the right only for the selected Mixer or its group.
  Keep adjustments, Mix, visibility and masks on the source Grades.
- Keep Compare in the top left of the photograph. Use the existing Compare SVG without a text caption.
- Put a small GPU indicator in the top toolbar beside the background task lamp.
  Leave the photograph and tool rail free of GPU controls. Show memory figures only on inspection.

### Prerequisites and boundaries

| Plan | Dependency |
| --- | --- |
| [Scene graph compilation](scene_graph_compilation_plan.md), [#1724](https://github.com/zidage/AltRaw/issues/1724) | CG1–CG6 supply named connections and traversal. Keep the compiler and schedule unchanged. |
| [Scene Mixers](scene_mixer_plan.md), [#1736](https://github.com/zidage/AltRaw/issues/1736) | MX1–MX6 supply both models, history, validation and Vulkan execution. Extend the editing commands only. |
| [Render memory](render_memory_plan.md), [#1741](https://github.com/zidage/AltRaw/issues/1741) | RM1–RM9 supply inspection and shared limits. Add presentation and the user setting assigned to #1737. Keep placement and export decisions in the pipeline. |
| [Nodes](node_mask_editor/phase_nm5_nodes_panel_plan.md) and [Mask Groups](node_mask_editor/phase_nm9_mask_group_panel_plan.md) | Replace the single chain layout and flat group order. Keep selection, locks, editing, history and mask identity. |
| [Keyboard](../ui/configurable_keyboard_shortcut_registry_plan.md) and [Compare](../ui/editor_adjustment_comparison_plan.md) | Extend scoped commands. Change only the entry control for Compare. |

The prerequisite plans record their own results on the stacked branches. Verify the base before each commit.
Keep open platform checks separate from editor acceptance. Do not change document 7, batch 4 or the project format.
Retain the first Mixer write rule for project version 0.19.0. Keep explicit transfer and preset errors.
Do not flatten a group for copy, paste or save. Preserve serial projects and existing mask assets.
Exclude new blend equations, image backends, disk swap, extra renders, export prompts and quality changes.

## Interface

```text
[Library  Editor]  File  Settings                  [task activity] [GPU]   window controls
 Nodes   Nodes  [tree  layers]     +     | [Compare]                       | adjustment stack
         Develop                          |                                 |
           |                              |                                 |
         Balance                          |                                 |
        /    |    \                       |                                 |
     Sky   Rock   Lake                    |           photograph            | Mixer
        \    |    /                       |                                 | Parallel   Layer
         Parallel                         |                                 | Inputs
           |                              |                                 | Sky  Rock  Lake
         DRT/Post                         |                                 |
```

The diagram shows connectivity. Draw cubic curves. Give the left rail one Nodes entry.
Use the same resizable panel for both views. Keep the existing minimum width of the viewport.
Use one icon action without a panel title. Show the destination view with sitemap or
box-multiple. Keep keyboard focus, accessible names and tooltips. Right-click the switch
for insertion actions even when the canvas has no free space.

### Card geometry and navigation

Use logical pixels. Add the new dimensions to AppTheme and [DESIGN.md](../../../../altraw/src/ui/alcedo_main/DESIGN.md) together.
Use Basic controls, the existing UI family, body text, small corner radius and 1 px internal selection outline.
Use `graphCanvasColor`, `cardSurfaceColor`, `graphNodeBorderColor` and `graphSelectionOutlineColor`.
Keep the canvas uniform. Omit grids, shadows, animation on wires and blue selection frames.

| Element | Geometry and content |
| --- | --- |
| Grade | Center the sliders. Use a 36 px icon row and a passive lock when protected. Only masked Grades have a drawer. |
| Mixer | Center the columns for Parallel or the stack for Layer. |
| Develop and DRT/Post | 96 × 32. Keep their names and only the valid port. |
| Branches | Use widths from 66 to 122 px. Reserve 20 px above each card for an 11 px name. Hide it if it does not fit. Expose full names on hover and to assistive technology. |
| Ports | Keep the hollow green 8 px squares above the caption and below the card. Keep at least 16 px between centers and a 16 px pointer target. Center the row. Widen a Mixer to at least 16 × input count plus 8 px. Never hide an input. |
| Wires | Use the existing neutral 2 px stroke. Use the candidate ink for a proposed edge. Brighten the relevant path on hover or keyboard focus. Keep all other paths visible. |

1. Compute rank from the longest incoming path. Place all readers below their producers.
   Place sibling branches in input order. Center a join below the occupied span. Allocate nested spans inside out.
   Reserve one position per shared producer. Put detached Grades outside the connected span.
2. Measure the board after padding. Use 8 px between branches and 56 px between ranks.
   Use the tallest card in each rank. Keep the next rank clear when a drawer opens or closes.
   Fit three branches at 260 px and four at 320 px. Use the available width at 460 px.
   For wider graphs, preserve card sizes and allow panning. Fit changes the view on request.
3. Keep user positions, pan and zoom by project, image and Version in `EditorNodeLayoutStore`.
   Place new nodes in free slots near the affected edge. Never rearrange manual positions on reorder, mode change or resize.
   Do not write geometry to history. Reopening from disk restores the graph and computes initial positions.
4. Start the curve at the output boundary. End it at the actual input boundary.
   For downward edges use vertical tangents of length `max(14, 0.55 × vertical separation)`.
   For a return edge route two cubic segments past the nearer free side of both cards.
   Keep aligned ports aligned. Use the same geometry for drawing, hover, right-click and the live connector.
   Recompute after drag, zoom, dock movement and port changes. Hit test in view pixels within 6 px of the curve.
   Prefer a port over its card, then a card over an edge. Resolve equal edge distances by stable edge identity.
5. Show only the caption and icon row when the Grade has no Masks. Start nonempty drawers open.
   Keep the header when folded. Show each source type on the left and the Layers operation diagram on the right.
   Use the Add diagram for the first operand. Keep group parentheses and the separate Invert icon.
   Reverse the ink on selected rows. Show the operation name on hover and to assistive technology.
   Click a Mask to select it. Move Delete into its context menu. Keep operation editing in Layers.
   The Nodes context menu can expand or collapse all drawers. Do not render coverage on node cards.
   Clicking a card selects its owner. Dragging does not submit edits or start renders.

### Right-click menus and shortcuts

Use `AppContextMenu` and `AppIconMenuItem`. Show the three Add rows directly, in this order.
Left align the SVG and localized label. Right align `KeyCapCombo` in one column.
Use the primary effective binding. Leave unbound rows without caps. Refresh open menus after a binding or language change.
Keep complete labels and caps at 260 px. Let the popup use the window overlay and clamp it to the window.
Use the 16 px icon gutter. Put caps at the trailing edge. Keep one text baseline across the row.
Use the following English layout for the default Windows bindings. The first column names each SVG.

```text
sliders       Add Serial Node        Alt + S
columns-3     Add Parallel Node      Alt + P
stack         Add Layer Node         Alt + L
```

Place Fit or Rename and Delete below a separator where applicable. Do not create another menu style.

| Command and proposed ID | Approved SVG | Windows and Linux | macOS | Result for a selected connected Grade |
| --- | --- | --- | --- | --- |
| Add Serial Node, `nodes.addSerial` | [adjustments.svg](../../../../altraw/src/config/panel_icons/adjustments.svg) | Alt+S | Option+S | Insert a clean Grade after the selected node. |
| Add Parallel Node, `nodes.addParallel` | [Tabler columns-3](https://tabler.io/icons/icon/columns-3) | Alt+P | Option+P | Add a sibling Grade with equal priority. Create or extend a Parallel Mixer. |
| Add Layer Node, `nodes.addLayer` | [Tabler stack-2](https://tabler.io/icons/icon/stack-2) | Alt+L | Option+L | Add a foreground Grade. Create or extend a Layer Mixer. |

Blackmagic documents these Windows and macOS commands in *The Colorist Guide to DaVinci Resolve 20*,
[serial](https://documents.blackmagicdesign.com/UserManuals/DaVinci-Resolve-20-Colorist-Guide.pdf#page=78),
[parallel](https://documents.blackmagicdesign.com/UserManuals/DaVinci-Resolve-20-Colorist-Guide.pdf#page=225)
and [layer](https://documents.blackmagicdesign.com/UserManuals/DaVinci-Resolve-20-Colorist-Guide.pdf#page=228).
Linux uses the AltRaw Windows defaults. The action rules below specify AltRaw behavior.
Keep the existing `nodes.addColorGrade` bindings, including Ctrl+Plus, for a detached Grade.
Expose that distinct action below the three commands on the canvas. Do not change saved bindings.

**Choose the target before changing the graph.**

| Invocation | Target rule |
| --- | --- |
| Right-click a Grade | Select it if outside the current selection. A press inside a set preserves the set. For a single-node Add use the pressed node. Keep batch Delete explicit. |
| Right-click a curve | Capture both node IDs and both port IDs. Insert Serial on this edge. For Parallel or Layer use its source Grade and only this consumer. |
| Blank canvas | Retain the selection. With no usable anchor, enter a visible pick mode for a source or connection. Place the new card near the canvas point. Esc cancels. |
| Switch menu or keyboard | Right-click the switch to open the same Add choices. A chord executes its command directly on the focused selection. Ask for a target in the canvas when ambiguous. |
| Several consumers | List the destination names and port positions before insertion. On a curve use that exact consumer. Never choose the first edge by storage order. |
| Develop or a Mixer output | Insert Serial on the chosen outgoing edge. For a new group split that output into two clean Grades and replace only that edge. On a matching Mixer offer Add Input for a new sibling. |
| DRT/Post | Use its incoming edge for insertion before DRT. Never add an output. |
| Unconnected Grade or unfinished draft | Keep Connect, Cancel and existing draft tools available. Explain why connected Add needs a complete path. Do not silently attach to another node. |

For `R → A → D`, Serial makes `R → A → B → D`. Parallel and Layer keep `R → A`.
They add `R → B`, bind A and B to M, then replace `A → D` with `M → D`.
Here D identifies one destination port. Select B. For two new Grades select the second.
If A already feeds the requested Mixer directly, append B from that group's resolved split.
Repeated Add then creates a third input. A different Mixer type inserts a nested group on that connection.
Never convert the enclosing group implicitly. Label the action outcome in its tooltip.
A new Layer input is the last saved input. An enabled identity layer can cover earlier work.
Explain this in the Layer tooltip. Never change Mix, masks or visibility on existing Grades.

Use the same eligibility check on open and activation. Capture graph identities and the insertion point in graph coordinates.
On target removal, a changed connection, photo change or Version switch, dismiss the menu and reject the obsolete action.
An empty or loading session shows its existing message. Disable structural edits during publication, read-only operation or an incompatible tool.
Show a specific reason for unavailable actions. Hover, opening a menu and dismissal create no edits.

**Focus and conflict policy.** Register all three actions with `RegisterNodesPanelShortcuts`.
Resolve them through `commandIdForKey("editor.nodes", ...)`. Ignore auto-repeat.
Alt+P already toggles `editor.toggleColorProbe`. The editor and Nodes scopes can overlap.
Default validation, rebinding and saved binding checks must use the same narrow rule.

- Compare the command pair and the individual conflicting chord. Allow only Add Parallel and Toggle Color Probe to share Alt+P.
  Keep the general scope overlap rules intact. Check every binding in each list.
  On upgrade, keep a previously valid custom binding that occupies a new default.
  Leave the conflicting new command unbound and explain the conflict in Settings.
  Never overwrite a saved entry or change conflict handling for unrelated commands.
- When the graph owns keyboard focus, reserve the shared Alt+P chord for Add Parallel.
  Accept the matching shortcut override before Qt activates the window shortcut. Dispatch once on key press.
  If the target is invalid, show the node reason. Do not toggle the probe.
- Outside the canvas keep the probe binding. Merely opening Nodes does not take the chord.
  Release the reservation when either command no longer shares Alt+P. Respect custom bindings and unbinding.
  Keep other conflicts illegal. Explain this focus rule in Keyboard settings.
  Check Shift extension only on navigation commands. Do not turn Alt+Shift+P into Alt+P by stripping Shift.
- Keep native text editing, shortcut capture, dialogs, Mask editing and Compare ahead of graph input.
  Let an open menu own arrows, Enter and Escape. Support the keyboard context menu at the focused node.
  Escape dismisses the innermost action first. Restore focus without opening a second menu.
- Keep Home, End, Fit, F2, Delete and extended selection. Use Up and Down along the active path.
  Use Left and Right for sibling inputs in declared order. C starts a connection.
  Let keyboard users select the destination input before Enter. Register new navigational keys through the same registry.
  Give each port an accessible producer, destination, position and applicable priority.

### Layers and the contextual card

Read the same topology as Nodes. Show Develop first and DRT/Post last in both views.
Keep the ME2 walk from output to input. Display each serial run in processing order.
Keep the order of sibling inputs separate from the order inside each run.
Show the common source once above its branches. Put the Mixer below them.
Give the source and Mixer the same width. Inset the branches on both sides at each level.
Connect each branch to the common source with a guide. Collapse nested groups independently.
Use [link.svg](../../../../altraw/src/config/panel_icons/link.svg) to locate the sole editable owner of a direct or repeated source.
Show detached Grades separately. Keep the existing path to locate unfinished nodes in Nodes.

```text
Nodes    Layers  [tree  layers]           +
          Develop
          Balance ------------------------
            |  Sky
            |  Cloud detail
            |  Landscape ---------------
            |    |  Ridge
            |    |  Lake
            |  Parallel Mixer ----------
            |  [link] Balance
          Layer Mixer --------------------
          DRT/Post
```

Balance supplies three inputs through the sky branch, the landscape branch and a direct connection.
Each branch contributes only its final output. Use Add Input to request another input on the Mixer.
To build this example, use Add Layer Node on Balance. Name the new Grade Landscape.
Drag the Balance output to the Landscape input. Keep the direct connection to the first Mixer port.
Use Add Input on the Layer Mixer for Sky. Insert Cloud detail after Sky and Ridge after Landscape.
Use Add Parallel Node on Ridge for Lake. Keep the existing Add commands and manual connections.

Allow any input count that the Mixer accepts. A shared source or nested group alone cannot disable Layers.
If the view cannot represent every connection and its priority, cover only the Layers content with a gray overlay.
Explain the limitation. Keep the switch to Nodes available. Block all edits through the covered view.
Restore Layers when the current graph permits it. Never flatten the graph or show stale editable rows.
Keep graph validation unchanged. An invalid edit still follows the existing rejection path.

- Parallel shows declaration order. Give all inputs equal visual weight. Omit mode and priority controls.
- Layer displays the reverse of saved order. The top row is foreground.
  Map visible index `i` to `n - 1 - i`. Move the whole input by drag or accessible Move Up and Move Down actions.
  Submit the full permutation of existing PortIds. Disable boundary moves. No-op drops create no history.
  Reject drops across group boundaries. Keep serial moves inside one unambiguous segment.
- Select the group with its name. The chevron changes expansion only. Selecting a hidden descendant in Nodes reveals its ancestors.
  Keep expansion local to the layout. Preserve scroll and focus on content updates. Keep Grade locks, eye, Mix and mask actions.
  Clicking a reference selects the original owner. Use occurrence paths for row identity and NodeId for selection.
- A single selected Mixer opens the transient Mixer page in the adjustment stack.
  Use a two-way Parallel and Layer selector. List sources with type or coverage icon and name.
  Show one Composite Mode selector for Layer. Offer Normal, Color, Luminosity, Multiply, Add, Screen, Soft Light and Difference.
  Switching to Layer starts with Normal. Switching to Parallel removes the mode. Undo restores the exact prior mode.
- Add Input can create a clean Grade at the split or connect an existing valid producer.
  Reconnect replaces one named input. Show its proposed source before committing. Preserve its port ID.
  Keep at least two inputs. When removing an input, preserve other consumers.
  For an exclusive Grade chain, detach its Grades by removing only its exclusive connections. Retain every Grade and mask.
  Reject any edit that would strand a Mixer. Identify the blocking group.
- Remove Mixer requires an explicit surviving producer for each consumer. Show the proposed bypass and any detached Grades.
  Commit only the complete valid change. Cancel leaves the graph intact. Reject implicit Grade deletion.
  Keep protected Grade and mask deletion checks. In Nodes preserve draft deletion. In Layers bridge only a valid serial segment.
- Selecting a source switches to its controls. Remove the Mixer page on deselection, multiple selection or change of kind away from Mixer.
  Finish an active Mask edit through its owner before switching. Compare takes temporary priority.
  On return, resolve the current selection again. Never send a Mixer selection to Tone or an arbitrary Grade.
  A Mixer has no mask action, Mix, independent eye or Grade fields. Loading controls sends no command.

### Compare and GPU status

Replace the Compare text control with `IconActionButton` and the existing
[compare.svg](../../../../altraw/src/config/panel_icons/compare.svg). Keep the compact 40 px target and 8 px viewport inset.
Preserve visibility, refusal reasons, accessibility, the Compare session and the before/after action.

After the task lamp, show only the 16 px GPU icon in a 28 × 28 px area.
Keep the bars and values in the hover report. Show measured edit use and
the estimated export peak, both in device bytes. Compare them on the same scale.
Show swap separately. Mark current GPU headroom on the export bar. Hatch the excess.
Show no segment for a missing reading. A DeviceLimit result describes the present
budget. Keep the known no-swap peak visible and explain that export checks again.
Keep RAM and swap limits distinct and retain their diagnostic details.

These are advisory results. A prediction cannot disable export, queueing, saving or editing.
Only the real request can fail. Keep the normal export error path. Add no memory check to export.

1. Open on pointer dwell or keyboard focus. Keep the report open across the short pointer gap.
   Close on exit, blur, Escape, photo change or workspace exit. Clamp to the window.
   Place the most useful reason first. Expose the same status to assistive technology.
2. Show **Current edit** with measured device use, retained subset, current swap and the last frame peak.
   Mark an earlier measurement when `matches_preview` is false. Distinguish a pending request from measured usage.
3. Show **Full-resolution export** for the live preview with document crop, rotation and display transform.
   Show extent, peak with and without swaps, available capacity, swap demand and effective allowance when known.
   Distinguish headroom from total capacity. Keep provider heaps separate. Never sum shared physical memory twice.
4. Show the largest contributors with their stage and node where available. Use a compact disclosure for details.
   Label estimates and lower bounds correctly. A failed placement has no planned peak.
   Preserve the original reason. Never use zero for a missing number. Format binary units with locale-aware values.
5. In Settings > Acceleration, put **GPU memory swap** below the Vulkan device and start check.
   Offer Automatic or a whole MiB limit. Zero disables swap. Use checked conversion to unsigned bytes.
   Keep Automatic distinct from zero. Show the effective restriction for unified memory.
   Save only when the user selects Done. Escape discards pending edits. A failed write keeps the old policy and reports the error.
   The application owns this preference. No project field, export control or per-photo override is required.

### Resources and localization

Reuse the approved source geometry above. Use the same type icon in menus, cards, group rows and type selectors.
Use 24 × 24 source coordinates and 1.5 px strokes for the menu set. Keep the GPU legible at 16 px.
Use `ColorImage` and theme ink. Keep the exclamation distinct at native scale.
Register new files in [resource.qrc](../../../../altraw/src/config/resource.qrc) under `panel_icons/`.
Record the upstream name, URL and license. Preserve attribution and update notices where necessary.
Use the existing Compare and adjustment resources once. Do not draw substitute paths.
Include English and Simplified Chinese in each UI commit. Give the three Add actions distinct localized verbs or nouns.
Translate tooltips, accessible names, scope descriptions, reason strings and input positions.
Keep names supplied by photographers unchanged. Use the existing native key formatter.

## Source audit and ownership

Paths below start at [altraw/src](../../../../altraw/src/).
`UI` means [ui/alcedo_main](../../../../altraw/src/ui/alcedo_main/).
`Backend` means its `album_backend/` directory. Headers mirror the source directories under `include/`.
Apply the same file map to the phase steps. Proposed names below describe new work.

| Area | Current owner and evidence | Required change |
| --- | --- | --- |
| Scene | [scene_topology.hpp](../../../../altraw/src/include/edit/graph/scene_topology.hpp) exposes `TraverseScene`, `VisitSceneInputs` and `ResolveMixerSplit`. | Use the original split before hidden nodes disappear. Never infer a split from layout. |
| Edits | [mixer_edit.cpp](../../../../altraw/src/app/mixer_edit.cpp) builds one topology change. Create and Add take existing producers. `CheckBindings` assumes the edited Mixer ID for removals. | Support new Grades and all affected edges together. Check actual removed IDs. |
| History | [editor_session_service.cpp](../../../../altraw/src/app/editor_session_service.cpp) runs `EditMixer` on the owner and calls `EditNodeGraph`. | Preserve one command and the existing history publication. |
| Draft | [editor_node_graph_draft.cpp](../../../../altraw/src/app/editor_node_graph_draft.cpp) indexes one outgoing edge. Connect displaces both ends. Validity requires a chain of image ports. | Track named inputs and all readers. Validate complete changes with the graph owner. |
| Projection | [editor_node_graph_projection.cpp](../../../../altraw/src/app/editor_node_graph_projection.cpp) already publishes Mixer types, input IDs, mode and edge endpoints. `BuildMaskGroups` emits a flat Grade list. | Add structural rows to the existing projection. Keep payloads on their owners. |
| Selection | Backend `editor_node_controller.cpp` owns selection and draft promotion. `SameTopology` omits declared input order. Group moves assume one chain. | Include order changes. Distinguish mode-only edits. Scope moves by branch. |
| Canvas | Backend `alcedo_qan_graph.cpp` keys edges by all endpoints but inserts single image ports. `qan_delegate_library.cpp` selects Grade or endpoint. | Use named inputs, shared outputs and a Mixer component. Preserve QuickQanava ownership. |
| Layout | Backend `editor_node_layout_store.cpp` uses drawer heights. `EditorNodeEdgeDelegate.qml` selects Straight. `EditorNodesPanel.qml` has canvas Fit and node Rename and Delete. | Replace drawer geometry and paths. Extend both menus and wire picking. |
| Layers | `EditorWorkspaceRail.qml` already shares one controller between Nodes and `EditorMaskGroupsPanel.qml`. `EditorMaskGroupDelegate.qml` reads final coverage. | Reuse the panel, controller, thumbnail coordinator and mask rows. |
| Adjustments | `app/editor_adjustment_context.cpp` returns empty panel sets for Mixers. `editor_session_controller.cpp` normalizes page keys. `EditorAdjustmentStack.qml` has transient Mask and Compare pages. | Add a transient Mixer capability. Keep the field rejection. |
| Keys | UI `shortcut_registration.cpp` registers Nodes and the probe. `shortcut_registry.cpp` rejects coactive conflicts. `Main.qml` enables the probe window shortcut. | Resolve only the focused overlap. Reuse `AppIconMenuItem.qml`, `KeyCapCombo.qml` and live settings. |
| Inspection | Backend `application_module_host.cpp` constructs the scheduler. `editor_session_render_scheduler_port.cpp` runs `ScheduleMemoryInspection` on its worker. | Bind that instance to a GUI receiver. Keep the callback off QML objects. |
| Memory | [render_memory_service.hpp](../../../../altraw/src/include/app/render_memory_service.hpp) exposes both reports. `vulkan/vulkan_context.cpp` creates one static host with Automatic policy. | Present typed results. Change the cap through the same host under its existing lock. |
| Shell | `TopToolbar.qml` ends with task activity and the Library inspector. `EditorWorkspace.qml` uses a text Compare button. | Keep the window drag area, task expansion and comparison availability intact. |
| Build | [UI CMake](../../../../altraw/src/ui/alcedo_main/CMakeLists.txt) registers `AlcedoQanGraph`, `AlbumBackendLib` and `ALCEDO_MAIN_QML_FILES`. [App tests](../../../../altraw/tests/app/CMakeLists.txt) and [UI tests](../../../../altraw/tests/ui/CMakeLists.txt) register the suites below. | Add sources to the owning targets. Keep production QML and test resources consistent. |

### Publication and lifetime

- `PipelineDocument` owns all graph data. Use session operations for writes. Send identities and the requested delta only.
  Never serialize the document to populate a menu. Reuse the existing projections and draft.
- The session owner validates the live document and constructs the complete reversible change.
  Apply once through history. Preserve original indices, port IDs, name counter, primary Grade and mask ownership.
  Validate every affected consumer. A rejected operation emits no changed document or preview.
- On success install Nodes and Layers data for the same document before either view observes selection changes.
  Resolve the current selected identity once. Publish to the stack and canvas. Refresh the normal preview.
  If only presentation fails after commit, show the error and rebuild from committed data. Never issue the command twice.
- GUI state belongs to `EditorNodeController` and `EditorNodeLayoutStore`. A menu keeps its target only while open.
  The adjustment page reads the selected projection. A closed Loader owns no selection, document or pending render.
  Preserve fold and scroll state per live layout. Rebuild after a real photo or Version change.
- Keep one accepted memory inspection at a time. Request it after the first presented frame and settled preview changes.
  Refresh on inspection, policy changes and release of relevant task claims. Coalesce repeated requests.
  Do no work per paint or per pointer move. Keep the newest outstanding need when a frame arrives during inspection.
  Do not block the GUI on the executor lock.
- The worker returns an optional `EditorMemoryReport`. Move it to the GUI through a lifetime-bound queued delivery.
  Use existing session, image and preview ownership. Clear obsolete facts immediately on replacement.
  A worker can finish for A before the GUI switches to B, then deliver A after the switch.
  Drive that order in a test. Also change the preview on the same image before delivery.
  Reuse the existing owner identity or withdraw the obsolete result on the observed change. Do not introduce another counter.
  Release the pending slot on refusal, empty completion and shutdown. Do not wait for GUI delivery from the worker.

## Implementation sequence

Read [AGENTS.md](../../../../AGENTS.md) and the applicable skills again before implementation.
Read the current design, architecture, code style and build rules. Use the phase execution and QML skills.
Keep all commits on #1737. Update the phase record, issue and draft PR after each commit.
The estimates include additions and deletions across source, tests, resources, registration and documentation.
Keep each commit below 2,000 changed lines. Track cumulative additions against the PR limit of 10,000.
On 2026-12-26 the maintainer allowed a small overrun for the remaining work on #1744 only.
Recheck the estimate before starting each step. Split oversized work into smaller commits on this PR.
Reduce duplication if the PR estimate grows. Never drop tests to meet the limit.

At `84068c9cc`, the branch has 5,009 additions against the local `feature/render-client-memory` base, including the plan.
Reserve 4,780 more for ME5a through ME9. Count revisions to this plan against the remaining PR limit.
Check the cumulative diff against the immediate base after each commit. Reallocate unused lines between steps if necessary.

| Step | Deliverable | Estimated lines | Addition budget | Reason for the boundary |
| --- | --- | ---: | ---: | --- |
| ME1 | Atomic connected edits | 850–1,250 | 1,000 | Prove history before UI routing. |
| ME2 | Port-aware drafts and projection | 900–1,350 | 1,100 | Replace the chain assumptions once. |
| ME3 | Canvas, ports and curves | 1,050–1,550 | 1,250 | Prove geometry independently of menu actions. |
| ME4 | Add menus, input commands and shortcuts | 950–1,400 | 1,160 | Test keyboard and pointer dispatch together. |
| ME5a | Shared view switch and grouped rows | 850–1,450 | 950 | Verify ownership and navigation before changing connections. |
| ME5b | Layer input and branch edits | 600–1,050 | 650 | Verify each change and its reversal through history. |
| ME6 | Mixer card and priority | 800–1,200 | 960 | Check selection and ownership across pages. |
| ME7 | GPU report and Compare | 750–1,150 | 940 | Separate inspection from resource policy. |
| ME8 | Swap preference | 450–800 | 650 | Test the shared limit independently of display. |
| ME9 | Integrated acceptance | 400–750 | 630 | Prove recovery, real inputs and cost. |

Each test name below specifies a proposed case in the listed target group.
Use the numbered command in [Verification](#verification) for the phase. Run all direct callers affected by the actual diff.
Put each result in the corresponding record. No phase is complete on the strength of this plan.

### ME1 — Create and change a complete group

**Input and output.** Start from MX2. Extend `app/mixer_edit.cpp`, its header and `app/editor_session_service.cpp`.
Deliver one undoable edit for one user action. Keep the existing `MixerEdit` variants for operations they already cover.

1. Add a typed request for connected insertion. Carry the action, source and consumer port identity.
   Resolve the exact edge again on the session owner. Reject a changed target before allocating IDs.
2. Use the clean Grade factory and existing name allocator. Reserve names within the change.
   Generate opaque IDs once. Retain them in the existing topology change for Redo.
3. Implement insertion, sibling creation, extension and nesting from the target table.
   Use `TraverseScene` to find the common input. Reject duplicate tips and partial overlaps.
   Keep the explicit input API for edits to the same Mixer. Preserve every unrelated edge.
4. Extend the existing change builder for several node insertions and removals.
   Validate the final delta through `CheckTopologyDelta`. Preserve indices for inverse replay.
   Do not publish a detached intermediate Grade or send consecutive history commands.
5. Resolve removal and bypass on the owner. Check deletion protection before any destructive edit.
   Keep detached Grades independent. Reject a partially connected island.

**Success.** Session command → live edge lookup → one topology change → `EditNodeGraph` → history → published preview.
**Failure.** Invalid binding or history refusal → original graph, selection, counters and preview → specific rejection.

Run `Test-MixerEditor 1`. Extend `PipelineGraphTopologyDeltaTest` and `EditorSessionNodeCommandTest`.

- `OneAddCreatesTwoInputsAndUndoesInOneStep` checks both kinds, saved IDs, indices and the name counter.
- `AddingAgainExtendsOnlyTheChosenGroup` checks a third input, a nested group and an unaffected second consumer.
- `RefusedHistoryWriteKeepsTheSourceGraph` injects a write failure and checks the entire prior edit.

- [x] Forward and inverse replay preserve exact bindings. One action creates one history entry.

##### ME1 completion record (2026-12-26)

**Complete** on `feature/mixer-editor` above `8e2594a7d`, based on `ffa345add` in #1743.
[Draft PR #1744](https://github.com/zidage/AltRaw/pull/1744) tracks the plan.

**Commands and ownership**

- `MixerEdit::Insert` captures both endpoints and their ports. The session owner checks the photo
  and the live binding before it assigns IDs. Serial replaces that edge with a clean Grade.
  A Grade gets a sibling at its input. Develop and Mixer outputs get two new Grades.
  A matching destination Mixer extends from its resolved split. A different kind creates a nested pair.
  `AddCleanMixerInput` explicitly extends the selected Mixer. The last Layer input has priority.
- The builder reserves names in the change. It stores the new IDs, both Mixer values on replacement,
  and the original and final indices. The document, batch and project formats stay unchanged.
  Each selected Mixer needs a bypass for every surviving consumer. An edge between two removed
  Mixers needs no bypass. The builder counts the remaining readers before it detaches an exclusive
  Grade chain. It rejects a protected exclusive Grade or a stranded Mixer. It never deletes a Grade.
- Success runs through `EditorSessionService::EditMixer` → `MakeMixerChange` →
  `CheckTopologyDelta` → `CommitNodeGraph` → history port `EditNodeGraph` → one journal entry
  and preview → one history revision and render request. The result identifies the last new Grade.
  The session passes the change directly to history so only the history owner builds the batch.
- A changed binding or invalid graph stops before the write. A journal refusal restores the
  document and leaves the head, name counter and previous preview intact. The session reports
  the error without a new selection target or render.

**Windows Debug verification**

The [verification commands](#verification) configured Vulkan, Brush and tests with exit 0.
`Test-MixerEditor 1` built each target and `alcedo_main` with four jobs and `/CGTHREADS:2`.
The additional callers used the same build, discovery and serial CTest commands.
The function stopped at the existing history failure (PowerShell exit 1). The isolated rerun returned CTest exit 8.
The remaining targets ran with the same per-target commands. All builds and discovery
commands returned 0. All other CTest calls returned 0.

| Target | Discovered | Passed | Failed | Skipped |
| --- | ---: | ---: | ---: | ---: |
| PipelineGraphTopologyDeltaTest | 22 | 22 | 0 | 0 |
| EditorSessionNodeCommandTest | 18 | 18 | 0 | 0 |
| EditorSessionHistoryPortTest | 153 | 152 | 1 | 0 |
| PipelineHistoryApplierTest | 18 | 18 | 0 | 0 |
| PipelineEditBatchTest | 30 | 30 | 0 | 0 |
| PipelineDocumentDefaultNameTest | 8 | 8 | 0 | 0 |
| GpuDagModelGraphTest | 292 | 292 | 0 | 0 |
| DocumentTransferTest | 42 | 42 | 0 | 0 |
| EditorNodeGraphProjectionTest | 19 | 19 | 0 | 0 |
| PresetFileTest | 27 | 26 | 0 | 1 |
| PresetPreviewImageTest | 5 | 5 | 0 | 0 |
| ExecutorSnapshotRenderTest | 13 | 13 | 0 | 0 |

No disabled tests. All 14 new cases passed. The Paste head and chain in
`CheckoutAndPasteHashesAreUnchanged` match the [earlier run](https://github.com/zidage/AltRaw/blob/8e2594a7d74d2f21f449becb5c5853dbc1552813/docs/roadmap/altraw/edit/scene_graph_compilation_plan.md#L1037-L1040)
for [#555](https://github.com/zidage/AltRaw/issues/555). The expected values are unchanged.
`SymbolicLinkPresetIsRefused` skipped because link creation failed. The Windows junction test passed.

| Test | Evidence |
| --- | --- |
| `OneAddCreatesTwoInputsAndUndoesInOneStep` | Both kinds retain the primary Grade, IDs, node order, ports and name counter across stored replay. |
| `AddingAgainExtendsOnlyTheChosenGroup` and `ExtendingADirectReferencePreservesItsOtherConsumer` | A third input uses the split. Nesting keeps the other readers and the Layer mode. |
| `DevelopAndMixerOutputsSplitIntoTwoFreshGradesOnOneEdge` | Both Grades use consecutive names. The result identifies the second Grade. |
| `ExplicitNestedRemovalRestoresBothMixerIndicesAndTheEdgeBetweenThem` | Undo restores both selected Mixers and their common edge. |
| `RefusedHistoryWriteKeepsTheSourceGraph` and `ChangedConsumerRejectsTheCapturedEdgeBeforeHistory` | A failed write or a changed edge during queue delivery publishes no insertion. |
| `ConnectedInsertionSurvivesAppendFailureUndoAndReopen` | A real journal refusal preserves the prior state. A successful write adds one commit. Undo and Redo work after checkpoint and reopen. |
| `RemovingAGroupKeepsTheDetachedGradeAndItsLockedMask` | The detached owner keeps its mask and Undo restores the group. |

The eight source and test files add 741 lines and remove 45. With the plan, this step adds 816 lines and removes 51.
The PR adds 1,518 lines against its base.
The existing session service and header exceed 1,000 lines. They retain queue and publication
responsibilities. The builder owns graph decisions and the pending change. No other edited file
exceeds 1,000 lines. No manual UI, macOS, Linux or full-suite run. ME2 owns draft and projection
changes. ME4 connects the new commands to input and selection.

### ME2 — Preserve every reader and project the group structure

**Input and output.** Use ME1 in `app/editor_node_graph_draft.cpp` and `app/editor_node_graph_projection.cpp`.
Extend their public types and the existing Backend `editor_node_controller.cpp` publication path.

1. Index incoming edges by destination node and port. Track all consumers of each output.
   Update construction, reversal, deletion, unfinished-node reporting, equality, delta calculation and promotion together.
2. Change Connect to address an exact input. Preserve the original serial move when the user moves one serial edge.
   Replacing an input never silently removes another reader. Preserve the chosen source when reconnecting another port.
3. Validate draft completeness with the shared topology rules. Keep incomplete edits local to Nodes.
   Restore the previous draft and affected adapter entries after a rejected mutation.
   Discard a cancelled draft without publishing it. Keep existing detached Grade support.
4. Extend the existing group projection with structural row kinds, owning IDs, branch ports and nesting.
   Reuse one traversal and index bindings once. Emit references for shared owners.
   Keep mask values in existing Grade rows. Never store duplicate Grade payloads for references.
5. Update `SameTopology` for input order. Install both projections before emitting change notifications.
   A mode-only edit refreshes controls without replacing the layout.

**Success.** Committed document → one traversal → Nodes and Layers projections → restored selection.
**Failure.** Invalid draft → local error and unfinished node list → existing committed Layers and preview.

Run `Test-MixerEditor 2`. Extend `EditorNodeGraphDraftTest` and `EditorNodeGraphProjectionTest`.

- `ReconnectKeepsTheOtherReaders` checks fan-out, a named input, reverse mutation and duplicate rejection.
- `NestedGroupsStopAtTheirSplit` checks direct references, detached Grades, hidden inputs and one editable owner.
- `PortOnlyMoveRefreshesBothViews` permutes inputs without changing the edge array.

- [x] Both views resolve identical owners. Existing serial creation, removal and draft recovery still pass.

##### ME2 completion record (2026-12-26)

**Complete** on `feature/mixer-editor` above `053006bef`, based on `ffa345add` in #1743.
[Draft PR #1744](https://github.com/zidage/AltRaw/pull/1744) tracks this change.

**Draft and publication**

- `EditorNodeGraphDraft` indexes each destination by node and port. Each image output keeps all
  its readers. A named connection changes only the specified input. The serial command can move
  an output with one serial reader. Restoring a binding also restores its original edge index.
- The draft checks required inputs from Develop to DRT and permits detached Grades.
  It uses the same `ResolveSceneGroup` as the document to check splits and branch overlap.
  Both callers lend the resolver their input identities for the duration of the check.
- Success runs through `requestConnect` → `Connect` → `ApplyMutation` → `MaybeSubmitDraft` →
  session history → `EditorNodeGraphProjection::Build`. One scene traversal supplies both views.
  The controller installs both before it notifies selection or view observers. A queued request
  keeps the draft until history publishes the edit. The existing operation ID identifies a refusal.
- `LayerRows` walks each branch back to its split. Parallel follows port order. Layer shows the
  last port first. A reference carries the owner ID, parent and port. Only the Grade owns masks.
  Changing port order changes topology. Changing only the mode preserves manual positions.
- An incomplete edit stays in Nodes. Cancellation restores the committed selection and edges.
  A rejected overlap restores the previous edit and its reversal. If Qan cannot bind an edge,
  it restores the affected visuals and the controller reverses the draft change. A refused
  history write keeps the draft available for correction and leaves Layers and the preview intact.

**Windows Debug verification**

Used the configured Vulkan and Brush build and the [verification commands](#verification) for
`Test-MixerEditor 2`. The additional callers used the same commands. Each build used four jobs
and `/CGTHREADS:2`. All builds including `alcedo_main` and final discovery calls returned 0.
Final CTest calls returned 0 except for `EditorSessionHistoryPortTest` (exit 8).

| Target | Discovered | Passed | Failed | Skipped |
| --- | ---: | ---: | ---: | ---: |
| EditorNodeGraphDraftTest | 29 | 29 | 0 | 0 |
| EditorNodeGraphProjectionTest | 20 | 20 | 0 | 0 |
| EditorNodeSelectionLayoutTest | 94 | 94 | 0 | 0 |
| EditorSessionNodeCommandTest | 18 | 18 | 0 | 0 |
| PipelineGraphTopologyDeltaTest | 22 | 22 | 0 | 0 |
| AlcedoQanGraphTest | 35 | 35 | 0 | 0 |
| MaskThumbnailCoordinatorTest | 10 | 10 | 0 | 0 |
| EditorNodeDelegateQmlTest | 24 | 24 | 0 | 0 |
| QanDelegateLibraryTest | 2 | 2 | 0 | 0 |
| GpuDagModelGraphTest | 292 | 292 | 0 | 0 |
| PipelineDocumentCheckpointTest | 33 | 33 | 0 | 0 |
| GpuDagRawInputTest | 356 | 355 | 0 | 1 |
| EditorSessionHistoryPortTest | 153 | 152 | 1 | 0 |
| **Total** | **1,088** | **1,086** | **1** | **1** |

All 218 required cases and all nine new cases passed. No disabled tests.
The first Qan checks failed to load `KeyCapCombo`. Three standalone test programs now register
the application shortcut type. Three delegate checks also assumed old behavior. They now check
the expanded and collapsed descriptions, the owning node on right-click and the multi-node
delete command. The production QML did not change.

Initial discovery stopped before `main` in `EditorSessionNodeCommandTest` (access violation).
`llvm-readobj --coff-imports` showed zero imports. Relinking that executable with
`_LINK_='/CGTHREADS:2 /INCREMENTAL:NO'` restored 18 imported libraries. Discovery and all 18 cases passed.

The Paste head and chain in `CheckoutAndPasteHashesAreUnchanged` match the
[recorded values](https://github.com/zidage/AltRaw/blob/8e2594a7d74d2f21f449becb5c5853dbc1552813/docs/roadmap/altraw/edit/scene_graph_compilation_plan.md#L1037-L1040)
for [#555](https://github.com/zidage/AltRaw/issues/555). The expected hashes are unchanged.
`FilmGrainPlanLabTest.LabValuesAreConfigured` skipped because `ALCEDO_FILM_PRINT_EXPECTED_DIR`
was unset.

| Passing test | What the test checks |
| --- | --- |
| `ReconnectKeepsTheOtherReaders` | A named edit retains the other readers. Duplicate tips and cycles are rejected. |
| `RebindingOnePortPreservesTheProducersSerialReaderAndOriginalIndices` | A restored edge and the final delta reproduce the same edge order. |
| `RemovingASplitRestoresEveryReaderAndBlockedInput` | Removal reports blocked descendants. Reversal restores all bindings. |
| `OverlappingBranchesRejectOnlyTheLastChange` | A rejected overlap leaves the earlier edit reversible. |
| `NestedGroupsStopAtTheirSplit` | Direct references, hidden and detached Grades share one mask owner per Grade. |
| `PortOnlyMoveRefreshesBothViews` | All three observers see the new order with unchanged edges. Mode changes keep the layout. |
| `OnlyACompleteNamedConnectionPublishesLayers` | Cancellation sends no edit. Completing the connection publishes once. |
| `QueuedDraftWaitsForPublishedHistoryOrRefusal` | The controller waits for publication and retains a refused draft. |
| `RejectedRewireRestoresTheAffectedInputAndKeepsTheSharedReader` | A failed bind preserves the other edge object and allows the next connection. |

The 19 source, test and resource files add 898 lines and remove 442. With this record, the
step adds 985 lines and removes 446. The PR adds 2,499 lines against its immediate base.
The existing controller and Qan adapter exceed 1,000 lines. They keep publication and visual
ownership respectively. The draft owns connection rules and the projection owns row order.
The other large files are the UI test list, translation catalogs and existing UI test suites.
No manual pointer, focus, macOS, Linux or full-suite run. ME3 owns named ports on the canvas.
ME5a owns the visible Layers groups.

### ME3 — Draw the compact graph

**Input and output.** Consume ME2 in Backend `alcedo_qan_graph.cpp`, `qan_delegate_library.cpp` and `editor_node_layout_store.cpp`.
Update `EditorNodeDelegate.qml`, `EditorEndpointNodeDelegate.qml`, `EditorNodePortDock.qml`,
`EditorNodePortDelegate.qml`, `EditorNodeEdgeDelegate.qml` and `EditorNodesPanel.qml`.
Add the proposed `EditorMixerNode.qml`. Update AppTheme, resources, DESIGN.md and QML registration.

1. Bind each input by PortId in declaration order. Keep inputs single and allow multiple output readers.
   Update initial construction, incremental changes, rollback and connector events. Keep all four fields of the edge key.
2. Register the approved type assets. Use the Mixer component for both Mixer kinds.
   Keep the Grade drawer. Use the same operand order and operation icons as Layers.
   Do not request a thumbnail for a node. Keep the Layers thumbnail cache.
3. Implement the rank, span and compact metrics above. Preserve stored positions across component recreation.
   Keep all input hit targets disjoint at normal scale. Provide the ordered input list for precise keyboard targeting.
4. Use a single cubic path definition for the edge item and connector preview.
   Keep QuickQanava endpoints authoritative. Map the curve into scene coordinates for picking.
   Test the actual stroke away from its chord. Avoid a full-canvas repaint for one dragged node.
5. Update attached edges on all dock changes. Map hover to the same port in the Mixer list.
   Do not let a hover change selection or trigger a preview.

**Success.** Published ports → adapter items → layout → dock endpoints → curves and selection outline.
**Failure.** Component or port creation fails → remove partial items → report the failure → restore the committed projection.

Run `Test-MixerEditor 3`. Extend `AlcedoQanGraphTest`, `EditorNodeSelectionLayoutTest` and `EditorNodeDelegateQmlTest`.

- `ThreeBranchesFitBothPanelWidths` measures bounds at 260, 320 and 460 px. Check four and eight inputs too.
- `CurveHitFollowsTheMovingDock` checks both endpoints, a return edge, empty chord space and the candidate stroke.
- `DrawerUsesExpressionOrderAndTheLayersOperationAreas` checks operand order, operation icons, inversion and selection.
- `DrawerHeightFollowsMasksAndFoldOnly` checks empty, multi-mask, AI and locked Grades.

- [x] Every visible port reaches its correct edge. A drag changes no document, frame request or history entry.

#### ME3 completion record (2026-12-26)

**Branch and revision.** `feature/mixer-editor`, the ME3 commit after `3b4043d73` in
[PR #1744](https://github.com/zidage/AltRaw/pull/1744). [Issue #1737](https://github.com/zidage/AltRaw/issues/1737)
records the commit ID. Complete.

**Implementation and decisions**

- The approved design keeps the Grade name and a drawer only for Grades with masks.
  The node projection uses the same expression order, grouping and inversion as Layers.
  The drawer shows the existing Add, Intersect, Subtract and XOR diagrams in the row ink.
  It uses no thumbnail. Layers retains the thumbnail service. A row menu deletes its own Mask.
- The Grade uses sliders. Layer uses the stack. Parallel uses three equal columns.
  The ports alone indicate the input count. The keyboard list follows the saved port order.
- The layout store uses the available board width, the longest incoming path and the tallest
  card in each rank. It reserves one position for a shared producer and keeps manual positions.
  Centering the occupied span fixed a 2 px overflow with four branches at 320 px.
  A manual connection keeps the endpoint positions so that a staged Grade cannot move DRT.
- The Qan adapter binds each named input and lets several edges use one output.
  The dock updates the endpoints when a drawer folds. The candidate and permanent edges use
  one QML delegate. The adapter maps the same cubic segments into scene coordinates for picking.
  A drop on the Mixer body has no input ID. The adapter rejects it before any document edit.
  A failed insertion removes the partial item. A failed bind restores the previous connections.
  The controller reverses the draft mutation and reports the error.

**Windows Debug verification**

The [verification commands](#verification) configured Vulkan and Brush and built the eight
ME3 targets, `EditorNodeGraphProjectionTest`, `EditorNodeGraphDraftTest` and `alcedo_main`.
Each build used four jobs and `/CGTHREADS:2`. Configure and all final builds returned 0.
The panel tests ran together in their runtime directory. CTest ran the other suites and the
application module check. Both commands used the Debug DLL path above.

```powershell
ctest --test-dir build/debug -j 1 -R '^((AlcedoQanGraphTest|EditorNodeDelegateQmlTest|EditorNodeSelectionLayoutTest|QanDelegateLibraryTest|EditorNodeGraphProjectionTest|EditorNodeGraphDraftTest|MaskThumbnailCoordinatorTest|MaskThumbnailServiceTest|QuickQanavaProductionIntegrationTest)\.|ProductionBinaryLoadsQuickQanavaModule$)' --no-tests=error --output-on-failure
$env:QT_QPA_PLATFORM = 'offscreen'
Push-Location build/debug/altraw/tests/ui/EditorNodesPanelQmlTest_runtime
.\EditorNodesPanelQmlTest.exe '--gtest_filter=*'
Pop-Location
```

CTest discovery (`-N` with the same expression plus `EditorNodesPanelQmlTest`) returned 0.
It listed 329 tests. All 328 enabled tests passed. Both commands returned 0. No failures or skips.
The existing `DeleteKeyRemovesSelectedGradeAndSelectsItsSuccessor` test remains disabled
because offscreen key delivery is unreliable. Controller tests cover deletion directly.

| Suite | Passed |
| --- | ---: |
| AlcedoQanGraphTest | 38 |
| EditorNodeDelegateQmlTest | 26 |
| EditorNodeSelectionLayoutTest | 95 |
| QanDelegateLibraryTest | 2 |
| EditorNodeGraphProjectionTest | 20 |
| EditorNodeGraphDraftTest | 29 |
| MaskThumbnailCoordinatorTest | 10 |
| MaskThumbnailServiceTest | 12 |
| QuickQanavaProductionIntegrationTest | 3 |
| ProductionBinaryLoadsQuickQanavaModule | 1 |
| EditorNodesPanelQmlTest | 92 |

| Case | Evidence |
| --- | --- |
| `ThreeBranchesFitBothPanelWidths` | Three, four and eight branches at 260, 320 and 460 px preserve input order and manual positions. |
| `MixerPortsFollowDeclarationOrderAndShareOneOutput` | Both Mixer kinds route by port ID, allow shared readers and reject drops on the body. |
| `EightInputsRemainDisjointAfterReorderingWithoutRewiring` | The eight hit regions fit the card in both orders. |
| `CurveHitFollowsTheMovingDock` | Both paths follow the dock. The stroke matches the preview and empty chord space misses. |
| `DrawerUsesExpressionOrderAndTheLayersOperationAreas` | The four diagrams, operand inversion, expression order and selected ink match Layers. |
| `DrawerHeightFollowsMasksAndFoldOnly` | Empty, protected, AI and multi-mask cards keep the intended height. |
| `GraphMovementAndDrawerFoldsDoNotStartPhotoRendering` | Moving a card, closing a drawer and fitting the graph leave edits, history and frame requests unchanged. |
| `ManualConnectKeepsEveryNodePosition` | A manual connection through a staged Grade preserves each position. |

The first timing run during compilation took up to 280 ms for one selection.
The final CTest run passed the unchanged 100 ms limit for each of 100 selections.
The curve test now updates the unbound candidate as a pointer move does.
The drawer keyboard tests use a Grade with a mask because empty Grades have no drawer.

The 31 implementation, design, resource and test files add 1,091 lines and remove 471.
With the plan, the 32 files add 1,201 lines and remove 495. The PR adds 3,672 lines against
its immediate base. Existing files above 1,000 lines keep their current responsibilities.
The Qan adapter owns visual identities. The controller applies the layout. AppTheme owns the
metrics. The other large files are resource catalogs, design notes and existing test suites.
No manual desktop input, display scaling, macOS, Linux, Release or full-suite run.
ME4 owns the Add actions on the canvas and curves. ME5a owns the visible groups in Layers.

### ME4 — Add by menu or keyboard

**Input and output.** Connect ME1–ME3 to `EditorNodesPanel.qml`, Backend `editor_node_controller.cpp`
and `editor_session_controller.cpp`. Extend UI `shortcut_registry.hpp`, `shortcut_registry.cpp`,
`shortcut_registration.cpp` and `Main.qml`. Use the existing menu and key cap components.

1. Implement one Add action table with command IDs, icons, translated labels and eligibility.
   Reuse it for the header, blank canvas, node and curve. Detect the hit before showing a popup.
   Consume each right press once. Account for pan, zoom, menu bounds and right-click on Mask rows.
2. Preserve existing Fit, Rename, Delete and detached creation. Add a keyboard-accessible destination list and pick mode.
   Keep no model pointers across a popup. Invalidate its context when its target changes.
3. Register the chords from the shortcut table. Implement the narrow overlap check in the registry.
   Apply it to defaults, edits, reset and restart. Check the focused path before window dispatch.
   Use the registry for key caps and repeat policy. Never match translated labels.
   Handle the shared chord in the graph's shortcut override and `dispatchGraphKey` paths.
   Use `ShortcutRegistry.shortcutKeyCaps` through the menu row. Keep portable settings serialization.
4. Route menu and key activation through the same controller action. Check user state and active command before submitting.
   Select the new Grade only after success. Preserve pending input handling and focus on rejection.
5. Route keyboard and pointer reconnect through the same target IDs. Use `ReconnectMixerInput` for an existing Mixer port.
   Keep preview wires temporary. Reject a stale port and show its owner and reason.

**Success.** Menu row or key → eligible target → session controller → ME1 → new selection and focus.
**Failure.** Cancel, repeated key, obsolete context or invalid input → no command or one rejection → original selection and graph.

Run `Test-MixerEditor 4`. Extend `ShortcutRegistryTest`, `EditorNodeSelectionLayoutTest` and `EditorNodesPanelQmlTest`.

- `FocusedParallelAndGlobalProbeNeverBothFire` tests focused graph, inactive panel, text, Mask, Compare and capture.
- `NewDefaultsPreserveExistingCustomBindings` loads old settings, checks the effective caps and reloads after reset.
- `AddRowsFollowRebindClearAndReset` checks SVG sources, cap order, saved custom keys, no binding and language changes.
- `EdgeMenuChangesOnlyThePressedInput` checks multi-reader selection, pointer coordinates, escape and replacement during a popup.
- `AddChordAndMenuProduceTheSameConnections` checks all three actions and repeat suppression.

- [x] The probe still works outside Nodes. All three actions work without a pointer. No other overlap becomes legal.

#### ME4 completion record (2026-12-26)

**Complete** on `feature/mixer-editor` after `318668bd9`. The links in #1737 and #1744
identify the verified commit. The user approved the menu mock before implementation.

**Interaction.** The header plus opens the same three commands as a right click on a node,
connection or empty canvas. The menu uses the card icons and the primary effective shortcut.
A right click inside a selection preserves the set for Delete. A single insertion uses the
pressed node. A right click on a Mask row still opens only its Delete menu.
Keep the detached Grade on Ctrl+Plus and the canvas menu. The picker keeps the canvas
point in graph coordinates. The layout store skips occupied cards at that position.

**Target and publication.** A connection supplies both node IDs and both port IDs.
DRT supplies its input. A node with multiple destinations opens an input list.
A Mixer also offers Add Input. The controller sends a reconnect to a named Mixer input
through `ReconnectMixerInput`. When a detached Grade still needs its own input, preserve
the incomplete connection in the existing draft until the user completes or cancels it.

```text
Header, right click or graph key
  -> EditorNodeAddMenu -> insertionTargets or the hit connection -> insertConnected
  -> EditorSessionController::SubmitMixerEdit -> pending adjustment boundary if necessary
  -> EditorSessionService::EditMixer -> MakeMixerChange -> CommitNodeGraph
  -> published result -> FinishConnected -> refreshFromSession -> select the returned Grade

Escape or changed photo, Version or topology -> close the picker or menu -> no write
Obsolete connection or unavailable session -> refuse the action -> preserve selection
Queued write failure -> SessionResultObserved -> clear busy state -> show the backend error
```

**Keyboard.** Only Add Parallel and Toggle Color Probe may share Alt+P. The graph accepts
the shortcut override only while it has focus and both commands use that chord.
The key press runs one action. A saved binding takes precedence over a new default.
Settings identifies the conflict. Reset checks each default before changing the saved entry.
Up and Down follow a path. Left and Right follow the order of the Mixer inputs.
Menu and Shift+F10 open the context menu. The port description names both owners,
the input position and the Layer priority where applicable.

**Corrections during verification.** The settings test used an old About index and omitted
the existing Comparison group. It now reads the About category and verifies Comparison
before Nodes. The rail fixture supplies an organization and application name so Qt can
write the test shortcuts in its temporary settings directory.

**Windows Debug verification.** Vulkan and Brush enabled. Used the configuration command,
DLL path and link limits in [Verification](#verification). Built the seven targets in
`$groups[4]` and `alcedo_main` separately with
`cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target`.
The panel executable ran all its enabled cases in one process.

```powershell
$names = 'EditorNodesPanelQmlTest|EditorNodeSelectionLayoutTest|AlcedoQanGraphTest|EditorSessionNodeCommandTest|ShortcutRegistryTest|RegisteredShortcutQmlTest|ShortcutSettingsQmlTest'
$pattern = "^(($names)\.|ProductionBinaryLoadsQuickQanavaModule$)"
ctest --test-dir build/debug -N -R $pattern
$pattern = $pattern.Replace('EditorNodesPanelQmlTest|','')
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
$env:QT_QPA_PLATFORM = 'offscreen'
Push-Location build/debug/altraw/tests/ui/EditorNodesPanelQmlTest_runtime
.\EditorNodesPanelQmlTest.exe '--gtest_filter=*'
Pop-Location
```

Configuration, builds and discovery returned 0. CTest passed 201/201 in 111.80 seconds.
The panel executable passed 97/97 enabled cases in 488.79 seconds. Both test commands returned 0.
Of 299 discovered cases, 298 passed with no failures or skips. The pre-existing offscreen
`DeleteKeyRemovesSelectedGradeAndSelectsItsSuccessor` test remains disabled.

| Suite | Passed |
| --- | ---: |
| ShortcutRegistryTest | 25 |
| RegisteredShortcutQmlTest | 5 |
| ShortcutSettingsQmlTest | 17 |
| EditorNodesPanelQmlTest | 97 |
| EditorNodeSelectionLayoutTest | 97 |
| EditorSessionNodeCommandTest | 18 |
| AlcedoQanGraphTest | 38 |
| ProductionBinaryLoadsQuickQanavaModule | 1 |

| Test | Behavior |
| --- | --- |
| `FocusedParallelAndGlobalProbeNeverBothFire` | A window shortcut and a focused graph share Alt+P. Repeat and Alt+Shift+P create no extra edit. Moving focus or clearing either binding releases the reservation. |
| `NewDefaultsPreserveExistingCustomBindings` | A saved Alt+S wins on upgrade. Reset fails during a conflict and survives restart after resolution. |
| `OnlyTheParallelAndProbePairCanShareAltP` | Other commands cannot share Alt+P. The pair cannot share F6. |
| `AddRowsFollowRebindClearAndReset` | The icons and key caps follow reassignment and clearing. The open menu changes language. |
| `EdgeMenuChangesOnlyThePressedInput` | Serial changes the selected consumer only. Reusing the old edge fails. |
| `SharedOutputAsksForDestinationAndClosesWhenItsEdgeChanges` | A two-way split opens a destination list. Changing a connection closes the list. |
| `CanvasPickCancelsWithoutAnEditAndKeepsGraphCoordinates` | Zoom and pan map the right press to a graph point. Escape cancels the pick. |
| `AddChordAndMenuProduceTheSameConnections` | Each command and its menu item insert a connected Grade in one edit. |
| `ConnectedSelectionWaitsForPublicationAndSurvivesRefusal` | The graph rejects repeated submission, selects only on success and follows ordered sibling inputs. |

The 26 implementation, test and design files add 1,249 lines and remove 130.
The new menu owns popup targeting and pick mode in 229 lines. The existing node controller
owns selection and publication. The adapter owns scene hit tests and port descriptions.
The session controller owns user admission. The registry owns shortcut conflicts.
These existing C++ files, the window, resource catalogs and several test suites exceed 1,000 lines.

**Limits.** The Qt tests use the offscreen platform. No manual desktop, native macOS or Linux,
display scaling, Release or full-suite run.

### ME5a — Switch views and navigate the same graph

**Input and output.** Use ME2–ME4. ME2 already supplies `LayerRows` with owner IDs, parent rows and named ports.
At `84068c9cc`, `EditorWorkspaceRail.qml` still has two entries. Both panels share one controller and layout store.
Deliver the [approved layout](#layers-and-the-contextual-card) without changing graph commands. Estimate 850–1,450 changed lines.

1. Keep one Nodes entry in `EditorWorkspaceRail.qml`. Share the view selector across `EditorNodesPanel.qml` and `EditorMaskGroupsPanel.qml`.
   Route existing requests for Mask Groups to Layers. Keep each view's scroll position and focus across Loader changes.
   Register the tree SVG and proposed `EditorMixerGroupRow.qml`. Update `DESIGN.md` and both translations.
2. In Backend `editor_node_graph_presentation.cpp`, derive visible rows from the existing projection.
   Preserve the split, port order, direct references and detached Grades. Reuse `EditorMaskGroupDelegate.qml` and its thumbnails.
   Keep one editable row per Grade. Keep the existing serial and mask actions within their valid scope.
3. Keep selection in `EditorNodeController`. Keep folds by occurrence path in `EditorNodeLayoutStore`.
   Select a Mixer by name. Use the chevron only for disclosure. Reveal the selected owner and its ancestors on view changes.
   Keep unrelated folds intact. Avoid rebuilding the list for a highlight change.
4. Check that each input maps to a complete branch or a reference with the correct owner.
   Report the first ambiguous group to Layers. Disable all Layers content beneath the overlay for pointer and keyboard input.
   Recheck on topology changes, Undo, Redo and checkout. Keep loading, empty and incomplete draft states distinct.

**Success.** Select Lake in Nodes → switch to Layers → expand its ancestors → reveal the same Grade and mask selection.

**Failure.** An ambiguous projection shows the overlay. Nodes stays usable. A representable projection restores the rows without a document write.

Run `Test-MixerEditor 5a`. Extend the projection, selection, rail and panel suites in that group.

- `ThreeInputsKeepOneEditableSplit` checks the Balance example, both widths, serial order and foreground order.
- `CollapsedNestedSelectionRevealsOneOwner` checks references, independent folds, view reopening and selection in both directions.
- `UnrepresentableRowsDisableOnlyLayers` supplies an ambiguous projection at the presentation boundary. Check recovery and zero writes.
  Separately check that the graph owner still rejects invalid overlaps.

- [x] Two, three, four and eight inputs remain usable. The rail has one entry in both languages.
- [x] Switching views or folding rows alone requests no history change or image render.

#### ME5a completion record (2026-12-26)

**Complete** on `feature/mixer-editor` above `84068c9cc`, with #1743 as the base.
The rail remembers the last view. Both headers use the same translated icon switch.
Layers shows the common source once, the ordered inputs, the Mixer and the output.
Detached Grades follow DRT/Post. Each reference takes focus to the editable owner.
Only the serial list permits the existing Grade moves. ME5b owns whole input moves.

**Selection.** Select Lake and its mask in Nodes → switch to Layers → `EditorNodeController::layerPresentation`
→ `PresentLayers` reads the committed rows, graph and Grade cards → `EditorNodeLayoutStore` opens the enclosing
paths and mask drawer → the list scrolls to the mask and restores focus. A name selects a Mixer.
A chevron changes one occurrence. Neither a fold nor a view change issues a document or render command.

**Failure.** A new projection changes a port or omits a branch → `PresentLayers` identifies the ambiguous
Mixer and returns no rows → Layers disables the list and Add and shows the reason. Nodes stays available.
Publishing matching rows removes the overlay. The graph owner still rejects overlapping branches.

| Case | Target | Result |
| --- | --- | --- |
| `ThreeInputsKeepOneEditableSplit` | EditorNodeGraphProjectionTest and EditorNodesPanelQmlTest | Passed. Balance, serial order, foreground first and equal insets at 260 and 320 px. |
| `CollapsedNestedSelectionRevealsOneOwner` | EditorNodesPanelQmlTest | Passed. Disclosure, independent paths, reference focus, selection, mask focus and unchanged edit counters. |
| `UnrepresentableRowsDisableOnlyLayers` | EditorNodesPanelQmlTest | Passed. Recovery without a write. |
| `EveryDeclaredInputHasOneVisibleBranchInPriorityOrder` and `IncompleteBranchesAndWrongReferencesIdentifyTheFirstAmbiguousMixer` | EditorNodeSelectionLayoutTest | Passed. Both kinds with 2, 3, 4 and 8 inputs and invalid rows. |
| `OneRailEntryRestoresTheLastGraphView` | EditorHistoryVersionsRailLifecycleQmlTest | Passed. One button, keyboard, close and reopen. |
| `OverlappingBranchesRejectOnlyTheLastChange` | EditorNodeGraphDraftTest | Passed. The draft retains the preceding edit. |

**Windows Debug.** Used the [configuration and build commands](#verification) for 5a with Vulkan and Brush.
Built the six targets, the draft and catalog tests and `alcedo_main` in sequence. Combined discovery and ran
the panel in one process as in ME4. Used `QT_QPA_PLATFORM=offscreen` and `QT_QUICK_CONTROLS_STYLE=Basic`.

```powershell
$names = 'EditorNodeGraphProjectionTest EditorNodeSelectionLayoutTest EditorHistoryVersionsRailLifecycleQmlTest EditorNodesPanelQmlTest EditorMasksPanelQmlTest MaskThumbnailCoordinatorTest EditorNodeGraphDraftTest SimplifiedChineseCatalogTest'
$pattern = '^(' + $names.Replace(' ','|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
$pattern = $pattern.Replace('EditorNodesPanelQmlTest|','')
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
Push-Location build/debug/altraw/tests/ui/EditorNodesPanelQmlTest_runtime
.\EditorNodesPanelQmlTest.exe '--gtest_filter=*'
Pop-Location
```

Configure, builds, discovery and both final test commands returned 0. Of 286 discovered cases, 285 passed,
none failed or skipped and the existing offscreen `DeleteKeyRemovesSelectedGradeAndSelectsItsSuccessor`
remained disabled. CTest passed 185/185 in 53.85 seconds. The panel passed 100/100 in 243.68 seconds.

| Suite | Passed |
| --- | ---: |
| EditorNodeGraphProjectionTest | 21 |
| EditorNodeSelectionLayoutTest | 99 |
| EditorHistoryVersionsRailLifecycleQmlTest | 8 |
| EditorNodesPanelQmlTest | 100 |
| EditorMasksPanelQmlTest | 6 |
| MaskThumbnailCoordinatorTest | 10 |
| EditorNodeGraphDraftTest | 29 |
| SimplifiedChineseCatalogTest | 12 |

The first panel run reported 98 passes and two failures. The default Grade was locked. A detached Grade
alone left the document complete. The tests now unlock before deletion and break a connection by removing
a Grade in the draft. The retry checks the journal error and waits for the button to move below the message.
The scroll case uses an overflowing list and checks the exact 60 px offset after reopening.
The tests find loaded rows in the visual tree. The new waits fail through GoogleTest on timeout (#526).
The fixture also notifies history on explicit mask completion, so the test measures switching on each side
of that command. The catalog check covers 375 messages. All seven focused panel cases passed on rerun.

The 27 files add 1,415 lines and remove 535. The PR adds 6,374 lines over `ffa345add` and leaves 3,626 additions
below 10,000. The view checks, fixtures and plan revision exceeded the estimate. Reuse these fixtures in
ME5b and ME9. Keep the remaining steps within the measured space, including their records.
The existing controller, build registration, design and plan, catalogs and two test files exceed 1,000 lines.
The presentation helper owns ordering and validation. Separate QML components own the switch and group row.

**Limits.** Older panel tests still use Qt waits that can return early (#526). Counts are runner results.
No manual desktop, display scaling, Release, macOS, Linux or full-suite run.

### ME5b — Edit whole inputs and preserve branch boundaries

**Input and output.** Use the ME5a owner and port mapping in Backend `editor_node_controller.cpp`,
`EditorMaskGroupsPanel.qml`, `EditorMixerGroupRow.qml` and `EditorMaskGroupDelegate.qml`.
Reuse the ME1 edit operations and ME4 Add commands. Estimate 600–1,050 changed lines.

1. Put one [grip-vertical.svg](../../../../altraw/src/config/panel_icons/grip-vertical.svg) handle on each Layer input.
   Move the complete branch, including nested groups and references. Give Parallel inputs no priority handles.
   Send drag and accessible Move Up or Move Down actions through the same controller operation.
2. Resolve the current Mixer and port IDs on release. Translate displayed priority to saved order once.
   Submit one complete permutation through `ReorderMixerInputs`. Ignore unchanged order. Reject stale ports and cross-group moves.
3. Check Add at the top, explicit Add Input and manual reconnection against the current graph.
   Preserve other readers. Keep serial moves and bridge deletion inside one unambiguous segment.
   Check locks and incomplete drafts before submission. Keep mask moves inside the owning Grade.
4. Refresh both views from the published edit. Restore focus by ID after Undo or Redo.
   On cancellation or refusal, discard the drag position. Restore the source and focus. Explain any refusal.
   Leave the right-hand Mixer controls and conversion to ME6.

**Success.** Move an input → resolve its port → submit one edit → publish both views → Undo restores every binding.

**Failure.** A protected deletion, invalid drop or rejected write preserves the prior order, selection, masks and history.

Run `Test-MixerEditor 5b`. Extend the controller, session, history and panel suites in that group.

- `ForegroundMoveReversesExactlyOnce` moves A to the top of displayed [C,B,A]. Check saved [B,C,A] and Undo to [A,B,C].
- `MovingNestedInputKeepsItsBindings` compares drag and keyboard results. Check all inner edges and the direct Balance connection.
- `AddingSkyPreservesTheDirectInput` checks the manual reconnection and the new third input from Balance.
- `MovingAMaskKeepsItsBranchAndNeighbors` checks owner identity, lock refusal and sibling order.
- `RejectedInputMoveKeepsOrderAndFocus` checks cancellation, stale ports, cross-group drops and a refused history write.

- [x] Each accepted move makes one history entry. No-op and refused moves make none.
- [x] Drag, keyboard, Undo and Redo agree in both views. Check pointer behavior in the running editor.

#### ME5b completion record (2026-12-26)

**Complete on `feature/mixer-editor` from `beaafb564`.** Each Layer input has one grip at its first
visible row. Drag to a sibling, press Up or Down, or use Move Up or Move Down. Parallel has no grips.
The presentation resolves neighbors in displayed order. The controller resolves both port IDs in the
current saved order and rotates the range once. The direct input, nested connections and selection stay intact.
A Grade move changes three bindings within one exclusive serial run. Add uses the actual DRT input.
Deletion checks protection and the unique successor. A mask stays on its Grade.

```text
Grip or menu -> moveLayerInput -> ReorderMixerInputs -> EditorSessionService::EditMixer
  -> MakeMixerChange -> CommitNodeGraph -> EditorSessionHistoryPort::EditNodeGraph
  -> publish Nodes and Layers -> focus the same input by occurrence key after move, Undo or Redo
Escape or unchanged target -> clear the indicator -> no submission
Draft, missing port or different Mixer -> controller refusal -> show the reason, keep focus
Rejected journal write -> session result -> keep the published graph, selection and history
```

**Windows Debug, Vulkan and Brush.** The ME5b group and the catalog check discovered 429 cases.
CTest passed 325/326 in 75.10 s (exit 8). The panel executable passed 102/102 in 330.14 s (exit 0).
One existing Delete key case stayed disabled. No skips. Both new panel cases also passed with
`-platform windows`. The additional native RAW case passed in 28.51 s (exit 0).
The only failure was `CheckoutAndPasteHashesAreUnchanged`. Both Paste values match the
[earlier results](https://github.com/zidage/AltRaw/blob/8e2594a7d74d2f21f449becb5c5853dbc1552813/docs/roadmap/altraw/edit/scene_graph_compilation_plan.md#L1037-L1040)
for [#555](https://github.com/zidage/AltRaw/issues/555). The expected values did not change.

- `ForegroundMoveReversesExactlyOnce` and `OneLayerMoveReplaysEveryNestedBinding` check the complete
  permutation, original head and exact document after reversal and replay.
- `MovingNestedInputKeepsItsBindings` compares drag, keyboard and menu results at 260 px.
  `RejectedInputMoveKeepsOrderAndFocus` checks Escape, a same-input drop, stale ports, branch boundaries and refusal.
- `AddingSkyPreservesTheDirectInput` checks manual reconnection, Add Input and Add before DRT.
  `SerialMovesAndBridgeDeletionStopAtTheBranchSplit` checks both directions and the named destination.
- `MovingAMaskKeepsItsBranchAndNeighbors` checks locked deletion, a wrong owner, operand order and Undo/Redo.
  `OnlyAnAcceptedPermutationPublishesAndRendersOnce` checks revision and render counts.
- `LayerInputDragRetainsFocusAcrossUndoAndRedo` uses Qt pointer events in the visible Windows editor
  with real RAW files, Vulkan, a temporary project and the production session.

Used the [verification](#verification) configure command, linker limit and PATH. The following
runs use the `Test-MixerEditor 5b` targets with the panel in one process as in ME5a. Configure,
builds, discovery and both Windows window checks returned 0.

```powershell
$targets = 'EditorNodeGraphProjectionTest EditorNodeSelectionLayoutTest EditorNodesPanelQmlTest EditorMasksPanelQmlTest MaskThumbnailCoordinatorTest EditorSessionNodeCommandTest EditorSessionHistoryPortTest SimplifiedChineseCatalogTest'.Split(' ')
foreach ($target in ($targets + @('EditorRealRawGpuE2eTest','alcedo_main'))) {
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
}
$pattern = '^(' + ($targets -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
$pattern = $pattern.Replace('EditorNodesPanelQmlTest|','')
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
Push-Location build/debug/altraw/tests/ui/EditorNodesPanelQmlTest_runtime
.\EditorNodesPanelQmlTest.exe -platform offscreen '--gtest_filter=*'
.\EditorNodesPanelQmlTest.exe -platform windows '--gtest_filter=*MovingNestedInputKeepsItsBindings:*RejectedInputMoveKeepsOrderAndFocus'
Pop-Location
Push-Location build/debug/altraw/tests/ui/EditorRealRawGpuE2eTest_runtime
$env:ALCEDO_RUN_LAYER_DRAG='1'
$env:QT_QPA_PLATFORM='windows'
$env:QT_FORCE_STDERR_LOGGING='1'
.\EditorRealRawGpuE2eTest.exe '--gtest_filter=*LayerInputDragRetainsFocusAcrossUndoAndRedo'
Pop-Location
```

**Corrections.** The page-open reveal took focus from a pressed grip before Escape. It now respects
the active grip. The controller fixture assumed one chain. The history fixture needed project storage
for the Mixer write. Both now use the applicable graph and project APIs. The native test now registers
the application types and keeps the warning list alive until the engine destroys its window.

**Size and limits.** The 18 files add 826 lines and remove 120. The PR adds 7,167 lines over `ffa345add`.
The existing controller, design, plan, catalogs, UI build list and three test files exceed 1,000 lines. Keep input layout and focus in the row and list, graph checks in the
controller and history in the session. The native run reported existing Library and maintenance warnings
([#1133](https://github.com/zidage/AltRaw/issues/1133), [#1673](https://github.com/zidage/AltRaw/issues/1673)).
Older panel waits retain the limitation in #526. No manual pointer, scaling, Release, macOS, Linux or full-suite run.

### ME6 — Show the Mixer card only for its owner

**Input and output.** Use ME5a and ME5b in `app/editor_adjustment_context.cpp`, Backend `editor_session_controller.cpp`,
`editor_node_controller.cpp`, `EditorAdjustmentStack.qml` and proposed `EditorMixerPanel.qml`.

1. Declare the Mixer panel in `SupportedAdjustmentPanels` and `DefaultAdjustmentPanel` for both kinds.
   Extend `NormalizeAdjustmentPanel` and the stack together. Keep field lookup unavailable.
   Exclude the transient page from persisted ordinary panel preferences.
2. Resolve the selection through `ApplySelectedAdjustmentNode`. Preserve the last applicable regular page.
   Suppress all mask creation paths for a Mixer, including keyboard and viewport actions.
3. Bind the controls directly to declared inputs and optional mode. Keep type changes explicit.
   Use `ConvertMixer`, `SetLayerMode` and the shared port operations. Reject duplicate or unchanged submissions.
4. Show the consequence of removing an input or group before submission. Resolve surviving producers by ID.
   Keep list and card priority edits on the same operation. Select a surviving owner on successful removal.
5. Update selected controls on Undo, Redo, checkout, session replacement and Loader recreation.
   Loading a value cannot trigger a write. Restore after Compare only if selection still qualifies.

**Success.** Select Mixer → capability → contextual card → one typed command → published input order and mode.
**Failure.** Rejected conversion or removal → retain prior kind, mode, bindings and focus → show the service reason.

Run `Test-MixerEditor 6`. Extend `EditorAdjustmentContextTest` and `EditorAdjustmentSnapshotQmlTest`.

- `OnlyMixerSelectionExposesMixerControls` checks both views, multi-selection, Mask exit, Compare, Grade and endpoints.
- `ConversionRestoresModeAndBindingsOnUndo` covers every mode and an intervening load without a write.
- `RemovalRequiresEveryOutputReplacement` checks a protected shared source and all affected consumers.

- [x] No Grade controls leak onto a Mixer. No Mixer page remains after its owner disappears.

#### ME6 completion record (2026-12-26)

**Status.** Complete on `feature/mixer-editor` after `f7e1e2359`. The ME6 links in #1737 and #1744 identify the tested commit.
The user approved the two-way selector, source navigation and separate menus for input and group actions.
The contextual page replaces the Grade header and regular navigation. It does not change the saved page.
The mode belongs to the whole Layer Mixer. A conversion to Layer starts at Normal.
The user must specify the replacement for each consumer. On removal, select the first replacement in edge order.

**Success.** Nodes or Layers selection → `SyncSessionAdjustmentNode` → `ApplySelectedAdjustmentNode`
→ `EditorAdjustmentStack` loads `EditorMixerPanel` → `PresentMixer` reads the declared inputs.
A type, mode or port choice → `MixerCardEdit` or the shared `moveLayerInput` → `SubmitConnected`
→ session `EditMixer` → graph history → published selection, inputs and mode.
The mask owner finishes the current edit first. Compare temporarily owns the page and checks the current selection on exit.

**Failure.** `EditorMixerChange` → `previewMixerChange` → `MakeMixerChange` lists the exclusive Grades
or reports a missing replacement, protected node or stranded Mixer. Cancel submits nothing.
A refused write → `FinishConnected` → the service error appears on the card. The bindings stay unchanged.
The ordinary mask tool used to select the first Grade when a Mixer had no Grade target.
It now stops before selecting a Grade. The QML test reads the current Loader item because an old child
can still await deletion after the user changes the selection.

**Windows Debug with Vulkan and Brush.** Configure, all builds, discovery and CTest returned 0. All 259 tests passed in 323.42 s.
No disabled or skipped case appeared in these nine suites.
Used the configure command, PATH and linker limit in [Verification](#verification).
The following commands ran from the repository root.

```powershell
$targets = 'EditorAdjustmentContextTest EditorPanelProjectionTest EditorAdjustmentSnapshotQmlTest EditorAdjustmentHeaderQmlTest EditorNodeSelectionLayoutTest EditorSessionNodeCommandTest EditorComparisonControllerTest SimplifiedChineseCatalogTest AnalyticMaskCreationTest'.Split(' ')
foreach ($target in ($targets + @('alcedo_main','EditorRealRawGpuE2eTest'))) {
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
}
$pattern = '^(' + ($targets -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
Push-Location build/debug/altraw/tests/ui/EditorRealRawGpuE2eTest_runtime
$env:ALCEDO_RUN_LAYER_DRAG='1'
$env:QT_QPA_PLATFORM='windows'
$env:QT_FORCE_STDERR_LOGGING='1'
.\EditorRealRawGpuE2eTest.exe '--gtest_filter=*LayerInputDragRetainsFocusAcrossUndoAndRedo'
Pop-Location
```

- `OnlyMixerSelectionExposesMixerControls` checks capabilities, Mask exit, Compare, multiple selection, endpoints and Loader replacement.
- `IdenticalGraphRebindsMixerToTheNewSessionWithoutAWrite` checks session ownership.
- `ConversionRestoresModeAndBindingsOnUndo` checks all eight modes and load without a write.
- `RemovalRequiresEveryOutputReplacement` checks two readers and the protected survivor.
- `PortPreviewNamesOnlyExclusiveGradesAndRejectsStrandedMixers` checks detachment, reconnect, removal, addition and a refused journal write.
- `LayerInputDragRetainsFocusAcrossUndoAndRedo` checks the two views in the native editor, conversion and Undo. The last run checked the replacement preview and Cancel on the RTX 3080 Laptop GPU. It passed in 22.41 s (exit 0).

**Size and limits.** The commit adds 1,126 lines and removes 27 across 20 files.
The PR adds 8,283 lines over `ffa345add`. The controllers, mask adapter, UI build list, catalog,
node tests and plan already exceed 1,000 lines. The new panel and confirmation have 284 and 145 lines.
The existing controllers own selection and submission. The presentation helper maps ports to rows.
The two new QML components own the controls and confirmation. The native test reported the existing
Library and maintenance warnings (#1133 and #1673). No manual input, scaling, Release, macOS, Linux or full-suite run.

### ME7 — Inspect memory and simplify Compare

**Input and output.** Use RM8 and ME6. Bind the existing scheduler in Backend `application_module_host.cpp`.
Add a proposed `EditorMemoryIndicator` QObject in Backend and `EditorMemoryIndicator.qml` in UI.
Update `TopToolbar.qml`, `EditorWorkspace.qml`, AppTheme, DESIGN.md, resources and build registration.

1. Deliver the worker result under the lifetime rules above. Move the owned report once.
   Expose severity and a short accessible reason. Format detail rows only when inspected.
2. Implement the precedence table using typed placement results. Use the correct heap and actual trace event.
   Keep missing measurements independent of missing forecasts. Never parse exception strings to infer severity.
3. Place the indicator immediately to the right of the task control. Leave the shell drag strip functional.
   Use a focusable readout and a hover popup. Keep report content inside the available window.
4. Replace the Compare entry with the existing SVG. Call `openBeforeAfter()` once.
   Preserve disabled reasons, return selection and keyboard access.
5. Register proposed `EditorMemoryIndicatorTest` in `altraw/tests/ui/CMakeLists.txt` with its matching test prefix.
   Drive the receiver with controlled completions and the production scheduler service tests.

**Success.** Settled edit → scheduler worker → inspection under render lock → queued GUI presentation → hover reads details.
**Failure.** Refusal or missing data → release pending work → show only valid facts. Close cannot leave a callback touching a destroyed view.

Run `Test-MixerEditor 7`. Extend the new target and `EditorComparisonControllerTest`.

- `LimitOverridesSwapAndBusyDoesNotClaimFailure` checks every status, both swap sources, matching frames and optional values.
- `ReplacementBeforeGuiDeliveryDropsTheOldReport` covers photo, same-image edit, Version, close and shutdown with a queued callback.
- `TaskExpansionKeepsTheIndicatorFixed` checks position, reading order and no persistent figures.
- `CompareIconPreservesBeforeAfterAndRefusal` checks enabled, disabled, open and return states.

- [x] The indicator causes no render, reservation or export decision. Hover reads current facts without triggering work per move.

#### ME7 completion record (2026-12-26)

**Status.** Complete on `feature/mixer-editor` after `2a1438804`. The ME7 links in #1737 and #1744 identify the tested commit.
The user approved two bars on one scale and short values below each bar. The toolbar shows only the GPU icon and any limit mark.
The report is advisory. This step changes no export decision, image quality or RAM preference.

**Success.** `ApplicationModuleHost` binds `EditorMemoryIndicator` to the editor scheduler.
A presented frame, settled edit or task completion starts a 160 ms timer. Inspection also refreshes on open.
`ScheduleMemoryInspection` → worker under the render lock → `InspectEditorMemory` → queued GUI delivery → hover or focus.
The GUI formats details only while the report is open. A pointer move submits no work.
During a render the GUI samples two counters every 80 ms. `PipelineTask` passes them to the Vulkan backend
and swap ranges. Allocation, release and the last reference to a swap buffer determine the readings.
Replay records the simultaneous device and swap amounts at the largest combined use for inspection only.
The largest individual allocations and their stage refer to the device peak.
`EditorCompareAction` calls `openBeforeAfter()` once and leaves panel restoration to the comparison controller.

**Failure.** The GUI withdraws the pending result on photo, preview or Version replacement, exit and shutdown.
A refused request or empty completion frees the slot. A late callback checks the receiver on the GUI thread.
A busy holder, a missing estimate and an earlier frame keep distinct labels. A known limit takes priority over swap.
A failed placement has no planned bar. The report preserves the reason and any known shortfall.

**Windows Debug.** Configure, builds, discovery and tests returned 0. CTest found 176 tests. All 173 enabled tests passed in 121.51 s. None failed or skipped.
The three disabled export tests were `ExportHdrJpeg_WritesUltraHdrFile`,
`BatchExport_LimitedCount_WritesReadableFiles` and `Manual_KeepExportFiles`.

```powershell
$env:_LINK_='/CGTHREADS:2'
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_VULKAN=ON -DALCEDO_ENABLE_BRUSH_MASK=ON
$targets = 'EditorMemoryIndicatorTest EditorComparisonControllerTest EditorSessionRenderSchedulerPortTest EditorComparisonViewQmlTest EditorWorkspaceNavigationQmlTest ExportServiceTest ApplicationModuleHostLifecycleTest ApplicationModuleHostShutdownTest ApplicationModuleHostIdleTest PipelineSchedulerRequestIdTest SimplifiedChineseCatalogTest RenderMemoryPlanTest RenderMemoryServiceTest'.Split(' ')
foreach ($target in ($targets + @('VulkanPrimaryGradeTest','EditorRealRawGpuE2eTest','alcedo_main'))) {
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
}
$pattern = '^(' + ($targets -join '|') + '|VulkanPrimaryGradeTest\.VulkanMoves)\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
Push-Location build/debug/altraw/tests/ui/EditorRealRawGpuE2eTest_runtime
$env:ALCEDO_RUN_MEMORY_REPORT='1'
$env:QT_QPA_PLATFORM='windows'
$env:QT_FORCE_STDERR_LOGGING='1'
.\EditorRealRawGpuE2eTest.exe '--gtest_filter=*InspectingMemoryLeavesThePresentedRawFrameUnchanged'
Pop-Location
```

- `LimitOverridesSwapAndBusyDoesNotClaimFailure` checks all seven placement states, the local heap and missing measurements.
- `ReplacementBeforeGuiDeliveryDropsTheOldReport` checks a worker completion before GUI delivery. Other cases cover refusal, retry and destruction.
- `TaskExpansionKeepsTheIndicatorFixed` checks the actual toolbar with controlled data. Both swap segments start at the same point. Their widths have the ratio 1.2 to 3.2.
- `CompareIconPreservesBeforeAfterAndRefusal` checks the icon, keyboard access, disabled reason, single open and return.
- `WholeBranchNeedsMoreSwapThanTheDeviceDeficit` measures 6,912 MiB together. The separate peaks are 5,888 and 1,088 MiB.
- `VulkanMoves` checks device and swap counters on real allocations, recovery and a refused transfer.
- `InspectingMemoryLeavesThePresentedRawFrameUnchanged` passed in 23.40 s on the RTX 3080 Laptop GPU (exit 0).
  In a native Windows window, hover showed both readings. Moving onto the bar kept them visible.
  The scheduled request count and presented ID stayed fixed. Escape closed the report.
  The window reported the existing warnings in #1133 and #1673.

**Corrections.** The first CTest run returned 8. The comparison panel test could not load `KeyCapCombo`.
Its test setup now registers the shortcut module used by the shared icon button, as the two new QML checks do.
The report connects to the exact photo signal and bounds the segments during data replacement.
The native test exposed a missed Escape. The shortcut now belongs to the popup content.

**Size and limits.** This commit adds 1,374 lines and removes 51 in 46 files.
The PR adds 9,649 lines over `ffa345add`. The extra lines above the ME7 estimate cover live allocation
counters, simultaneous peak accounting and the native check. The backend, host, scheduler port, workspace,
theme, UI build lists, catalog, design guide and plan already exceed 1,000 lines.
The new receiver has 257 implementation lines, the QML readout 318 and the dedicated test 256.
The native RAW check did not force swap. No manual input, scaling, Release, macOS, Linux or full-suite run.

### ME8 — Apply the shared RAM allowance

**Input and output.** Use ME7 and the existing RM7 shared host. Extend Backend `editor_behavior_preferences.cpp`,
`SettingDialog.qml`, `vulkan/render_memory_manager.cpp` and `vulkan/vulkan_context.cpp`.
Expose the policy through an app operation in `app/render_memory_service.cpp` and its public header.

1. Give the shared host an operation to change its optional cap under the existing accounting lock.
   Keep one host for all adapters. Preserve existing reservations. Reject new excess demand under the new limit.
   If holdings exceed the new cap, report zero additional allowance until enough memory returns.
2. Load the application preference before the first render reservation. Use an absent preference for Automatic.
   Retain the measured policy of the host. Do not reproduce the automatic formula in QML.
3. Validate a pending whole MiB value in C++. Reject negative, fractional and overflowing values.
   Save through the existing settings owner. Check storage errors before publishing a change.
   Update future requests and refresh inspection without restarting or changing the current photo.
4. Cover startup, cancellation and device sharing. Keep the user limit separate from available RAM and unified memory restrictions.

**Success.** Apply → validated preference → shared host → fresh report and subsequent placement.
**Failure.** Invalid value or storage failure → unchanged active limit → actionable settings error.

Run `Test-MixerEditor 8`. Extend `RenderMemoryPlanTest` and `EditorMemoryIndicatorTest`.

- `LowerCapKeepsOutstandingClaimsAndStopsNewGrowth` checks concurrent clients, release and the next reservation.
- `AutomaticZeroAndCustomLimitsSurviveRestart` verifies persistence, cancellation and failed writes.
- `UnifiedHeapReportsNoUsefulSwap` checks that the UI preserves the lower effective limit.

- [x] Settings and the report agree. A policy change never revokes live work or lowers render quality.

#### ME8 completion record (2026-12-26)

**Status.** Complete on `feature/mixer-editor` after `6a31295ad`. The links in #1737 and #1744 identify the tested revision.

**Design.** The maintainer selected Settings > Acceleration after reviewing the mock.
Keep the control below the device information. Use the existing Done and Escape actions.
Use the editor preferences owner for storage. A missing key selects Automatic. Store a custom
limit as decimal text in MiB, including zero. Check the conversion to unsigned bytes in C++.
The GUI loads it before the device probe. The headless host first selects its settings directory.
Both starts report an invalid stored value before they open a project.

**Success path**

```text
Done -> SettingDialog -> EditorBehaviorPreferences -> QSettings sync
  -> SetRenderSwapLimit -> SetSwapLimit under the shared host lock
  -> subsequent reservations on all adapters use the new limit
  -> swapLimitChanged -> EditorMemoryIndicator -> InspectEditorMemory -> updated advice
```

**Failure paths**

```text
Invalid input or failed settings write -> Acceleration shows the error -> keep the active limit
Demand above the new limit -> TryReserve refuses growth -> keep earlier claims
  -> release storage -> admit the next request that fits
```

A physical allocation can consume the outstanding part of its own reservation after a decrease.
Other requests cannot use that credit. The readout separates the configured limit, held bytes,
pending claims and available swap. Unified memory has no additional swap capacity.
If an old inspection is still in transit, discard its result and inspect the same preview again.
Keep the selected photo, render quality and export controls unchanged.

**Verification.** Windows Debug with Vulkan and Brush enabled. Use the existing build tree.
Set `_LINK_=/CGTHREADS:2` and put the vcpkg Debug DLL directory on PATH.
Build each additional target separately with
`cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target <target>`.

- `LowerCapKeepsOutstandingClaimsAndStopsNewGrowth` uses two simulated adapters. A second thread
  reduces the cap from 64 to 16 bytes with 32 held and 24 pending. The owner can draw 24, not 25.
  A new 16-byte request fits after release. Zero and Automatic take effect on the same host.
- `ProcessSwapLimitChangesInspectionWithoutAnotherFrame` checks a real Vulkan preview.
  The report has zero swap headroom and the original request ID after the policy change.
- `UnifiedHeapReportsNoUsefulSwap` checks a controlled unified device with a 512 MiB preference.
  `ChangingLimitDuringInspectionDiscardsOldAdviceAndInspectsAgain` changes the limit twice
  before GUI delivery. One replacement report separates held and pending claims.
- `AutomaticZeroAndCustomLimitsSurviveRestart` reloads the settings after clearing the active policy.
  It covers zero, 2,048 MiB, the largest whole MiB value and the absent key.
  `InvalidOrUnwritableLimitKeepsTheSavedPolicy` checks invalid input, a blocked path and recovery.
- `AccelerationDiscardsDraftOnCloseAndAppliesOnlyValidSwapLimits` opens the production dialog.
  It checks the page, close without saving, inline error, zero after reopening and return to Automatic.
  The test invokes the controls directly. It does not simulate keyboard or pointer delivery.

`ctest --test-dir build/debug -j 1 -R '^(SettingsAboutQmlTest|EditorNodeSelectionLayoutTest|SimplifiedChineseCatalogTest)\.' --no-tests=error --output-on-failure`
discovered 126 tests. 125 passed and one failed in 49.27 s (exit 8). All 110 layout and preference
tests and all 12 catalog tests passed. Three of four dialog tests passed.
`SettingsPagesUseTheThemeTypeScale` reports the two existing check box marks at 11 px and weight 700
in [#1085](https://github.com/zidage/AltRaw/issues/1085). The log folder test passed.
Keep the check box and the type scale assertions unchanged.

`Test-MixerEditor 8` built the application and six targets (exit 0). CTest discovered 130 tests.
126 passed in 94.54 s across the six runs. One macOS test skipped and three export tests were disabled.

| Suite | Passed | Evidence |
| --- | ---: | --- |
| EditorMemoryIndicatorTest | 7 | Report refresh, unified memory, severity and toolbar layout |
| RenderMemoryPlanTest | 52 | Shared reservations, pressure, release and placement |
| RenderMemoryServiceTest | 10 | Active device, preview identity and forecast |
| VulkanContextTest | 11 | Device lifetime and memory accounting. The macOS display test skipped. |
| EditorSessionRenderSchedulerPortTest | 33 | Scheduling, delivery and editor lifetime |
| ExportServiceTest | 13 | Queue, failures and output. The three disabled cases cover HDR JPEG, batch files and manual output. |

`ctest --test-dir build/debug -j 1 -R '^HeadlessHostTest\.' --no-tests=error --output-on-failure`
passed all eight cases in 15.87 s (exit 0). `InvalidSwapLimitInSelectedSettingsStopsBeforeProjectLoad`
ran the application with an isolated settings directory. It returned the key and the expected error.

**Size and limits.** This commit adds 702 lines and removes 36 in 24 files.
The PR adds 10,342 lines over `ffa345add`. The large dialog owns the draft and the module host
connects the signal. Keep validation in editor preferences and reservation decisions in the
shared host. The Vulkan context, design guide, translation catalog and plan also exceed 1,000 lines.
No manual pointer, keyboard, scaling, physical unified device, Release, macOS, Linux or full-suite run.

### ME9 — Verify the complete editing session

**Input and output.** Use ME1–ME8 with the actual editor, test project and Vulkan renderer.
Extend the existing session, graph and UI tests in `altraw/tests/app` and `altraw/tests/ui`.
Record the evidence below. Keep the earlier phase results intact.

1. Run the acceptance matrix. Drive real owner commands and history in automated cases.
   Use the normal application for pointer, focus, menu positioning and visual checks.
2. Exercise both Mixer kinds on a real RAW with the default tone curve. Include masks and a nested group.
   Compare editable identities and properties before and after reopen. Measure the actual export through the existing render tests.
3. Inject a rejected topology change, failed history write and failed first project metadata write.
   Inspect the live edit, durable state, preview, menu, selection and recovery path separately.
   Preserve the previous durable state on persistence failure. Report unsaved work accurately.
4. Count submissions, preview requests, scene traversals, thumbnail requests and inspections for the workload below.
   Record the build, device, image extent, branch count, median and p95 time for each measured operation.
5. Check actual translated resources and keyboard navigation. Record results by platform and identify any unavailable check.

**Success.** Add from menu → edit branch → reorder → convert → Undo and Redo → save → reopen → export.
**Failure.** Rejected edit or failed write → specific error → original valid state or explicit unsaved state → corrected request succeeds once.

Run `Test-MixerEditor 9`. Add `BranchedSessionReopensWithItsOriginalPorts` to `EditorSessionHistoryPortTest`.
Add `SelectingAndMovingNodesDoesNotEditOrRender` to `EditorNodeSelectionLayoutTest`.
Check `ExecutorSnapshotRenderTest` and `ExportServiceTest` for real outputs and diagnostics.

- [x] Every matrix row has evidence or an explicit gap. Required missing evidence keeps the phase open.
- [x] All ten records agree with the shared issue and PR. No product implementation claim relies on the mock.

#### ME9 completion record (2026-12-26)

**Windows implementation complete.** On `feature/mixer-editor`, parent `45441a5f6`, base `ffa345add`.
This commit adds 559 lines and removes 17 in six files. The PR adds 10,887 lines under the approved exception.
The only product change is in `EditorNodePortDock.qml`. While QuickQanava attaches or removes a card,
a missing card could assign null to either boolean state condition. Both conditions now stay false.
The native test checks the warnings by source. It found 196 dock warnings before the change and zero after it.

**Save and recovery.** In `editor_node_topology_history_test.cpp`,
`BranchedSessionReopensWithItsOriginalPorts` opens a serial project without changing its metadata.
On Windows an open read handle prevents replacement of the metadata file on the first Layer edit.
The caller receives the metadata error. The document, history head, render reason and file stay
unchanged. No journal appears. Closing the handle and repeating the command creates exactly one
commit and sets project version 0.19.0. Insert Parallel on one port, mask its Grade, reverse the
outer inputs, select Difference, convert to Parallel, Undo and Redo. Materialize the checkpoint
and reopen. All six commits, the head, ordered port IDs and serialized document survive.
Undo restores the complete Layer document after reopening. Redo restores Parallel.

**Output.** In `mixer_clients_test.cpp`, `ReopenedRawKeepsMaskedParallelInputsAndExportsInLayerOrder`
imports `mfzoty.dng`. The committed snapshot after reopen has the same head and document, the
default `cl_digital` curve, a radial mask and Parallel inside Layer. `ExportService` writes 6000 × 4000
16-bit TIFFs. OpenImageIO reads the RGB samples as floats. All values are finite and in range.
Reversing the two named Layer inputs reduces all three means from (0.289, 0.324, 0.198) to
(0.157, 0.176, 0.105). The assertion checks the direction only. The isolated Debug run took
2.99 s and 2.91 s for the two exports, one observation per order.

**Acceptance evidence.** The earlier records supply the checks named by phase. The new tests
exercise the same production owners in separate fixtures. No single test drives every operation.

| Acceptance rows | Evidence |
| --- | --- |
| Serial projects and the three Add commands | `BranchedSessionReopensWithItsOriginalPorts` checks metadata before the first edit. ME3–ME4 cover detached Grades, shortcut conflicts and menu equivalence. |
| Two to eight inputs and nested groups | `EveryDeclaredInputHasOneVisibleBranchInPriorityOrder` checks both kinds. The native test follows eight siblings into the Mixer. ME3 checks the curve hit regions. |
| Hidden selection and ambiguous Layers | `CollapsedNestedSelectionRevealsOneOwner` and `OnlyACompleteNamedConnectionPublishesLayers` cover disclosure and recovery. |
| Reconnect, cancel and invalid topology | ME2 and ME4 cover other readers and cancellation. `ChangedConsumerRejectsTheCapturedEdgeBeforeHistory` and `OnlyAnAcceptedPermutationPublishesAndRendersOnce` check publication. |
| Layer order, conversion and owners | The reopened RAW test checks output priority. `ConversionAndUndoRetainConnectionsAndMode` checks mode. `RemovingAGroupKeepsTheDetachedGradeAndItsLockedMask` checks ownership. |
| Transient controls | ME6 checks Compare, Mask, multiple selection and photo replacement. The history tests check Version checkout. |
| Save, recovery and transfer | The Windows metadata test and `ConnectedInsertionSurvivesAppendFailureUndoAndReopen` exercise different failures. `MixerTransferFailsBeforeAssetWrites` and ME1 cover copy and presets. |
| Width, scale and language | See the native runs below. ME5b and ME6 cover the Layer grips and replacement controls. |
| Task activity and pressure | `TaskExpansionKeepsTheIndicatorFixed` and `LimitOverridesSwapAndBusyDoesNotClaimFailure` check animation and status. ME7–ME8 cover missing measurements, competing claims, failure and a successful retry. |

**Windows desktop.** `EditorRealRawGpuE2eTest.EightBranchesKeepTheirLayoutAndOneCommitPerDrag`
uses the application host, QuickQanava, production Main.qml and Vulkan in a visible window.
Run the executable in its runtime directory with `QT_QPA_PLATFORM=windows`,
`ALCEDO_RUN_BRANCH_EDIT=1` and `--gtest_filter=*EightBranches*`. On the 200% display use
`QT_SCALE_FACTOR=0.5` and `0.75`. For Chinese set `ALCEDO_TEST_TRANSLATION` to the built
`alcedo_main_zh_CN.qm`. Set `ALTRAW_MENU_CAPTURE` to a path prefix to save each menu.
Debug passed at 100% in English. All four Release runs passed (exit 0). The window reported
scales 1 and 1.5. Each language and scale covered 260, 320 and 460 px. The twelve captures
include the key caps. Inspection of representative captures showed readable labels and icons.
The test checks all three labels, row widths, window bounds and key caps. Escape closes the
first two popups. Enter starts Parallel. Six Alt+P commands extend it to eight Grades in seven
commits. A right click near the lower visible corner opens the canvas menu. Escape returns
focus. Right visits all eight siblings and Down opens the Mixer controls. The test uses the
intersection of the clipping ancestors because the full graph can extend below the window.

**Work per input.** Windows Release, RTX 3080 Laptop GPU (8 GiB), Vulkan 1.4.341.
The English 100% run used the Sony DSC00830 ARW, eight unmasked Parallel inputs and a
420 × 460 viewport. Interactive frames were 2048 × 1364 and the settled frame was 4096 × 2728.
Each row measures 100 synchronous calls with 12 ms of event processing between calls.
Times exclude the event wait and GPU completion. Each slider run commits on its last call.
Frame counts include settlement and exclude startup and opening the popup.

| Operation | Median / p95 (µs) | Scheduler requests / submitted frames | Commits | Scene walks for edit / forecast |
| --- | ---: | ---: | ---: | ---: |
| Move a node | 300.95 / 383.5 | 0 / 0 | 0 | 0 / 0 |
| Select with the curve histogram visible | 466.6 / 623.2 | 24 / 24 | 0 | 0 / 0 |
| Select with the histogram hidden | 506 / 692.3 | 0 / 0 | 0 | 0 / 1 |
| Exposure, pointer outside | 38.65 / 82.6 | 77 / 77 | 1 | 1 / 1 |
| Exposure, pointer over indicator | 30.5 / 54.9 | 79 / 79 | 1 | 1 / 1 |

All 24 visible requests had reason `CurveInputHistogramRequested`. The preceding preview's
settle timer ran once during quiet selection. `SelectingAndMovingNodesDoesNotEditOrRender`
also checks 100 moves and 100 selection signals on an eight-input Layer with a direct Develop
input. No history, render, boundary or projection change occurred there.

Temporary counters at `TraverseScene`, `EditorNodeGraphProjection::Build`, `PipelineDocument::ToJson`,
thumbnail submission and scheduler inspection entry, execution and completion separated this work.
No mask thumbnail or document serialization occurred in these five intervals. The first 99
exposure writes caused no scene walk. Each final history change built one projection for
`PublishDocument`. `SameProjectionContent` stopped publication. Topology revision and completed
canvas applications stayed fixed. Both drags had zero inspections during input and one completed
forecast after release, with at most one pending. Opening the popup separately requested one
report. The final reading included full resolution. Request totals vary with scheduling.
The counters were removed after measurement.

**Windows checks.** MSVC, Vulkan and Brush enabled. Use the two presets with the commands below,
`--parallel 4` and `/CGTHREADS:2`. The existing Debug configuration already had all three flags.
Release configure and both application builds returned 0. The Release commands were
`cmd /c scripts\msvc_env.cmd --preset win_release -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_VULKAN=ON -DALCEDO_ENABLE_BRUSH_MASK=ON`
and `cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target <target>`
for `alcedo_main` and `EditorRealRawGpuE2eTest` separately.
The targeted Debug run of the three new history, controller and output cases passed 3/3 (exit 0).

- `Test-MixerEditor 9` built all ten targets and the application. History passed 155/156
  (CTest 8, PowerShell stopped). `CheckoutAndPasteHashesAreUnchanged` reports the same
  head and chain hashes as [#555](https://github.com/zidage/AltRaw/issues/555).
- Ran the other nine targets and `ProductionBinaryLoadsQuickQanavaModule` together with
  `ctest --test-dir build/debug -j 1 -R`, the same target prefixes and `--no-tests=error --output-on-failure`.
  Discovery found 236. 224 passed, nine failed and three exports were disabled (exit 8).
  The production module loaded. Four renders refused the retained download bands at the host
  memory limit during Release linking. The same four passed in 67.47 s without the linker
  (exit 0, unchanged settings). They cover executor reuse, the reopened RAW, ICC and batch start.
- Five workspace tests failed. Four report QML warnings (#1133, #1673). The editor sidebar
  also counts two size changes (#1402). `ReturnToEditorDoesNotWaitForDatabaseLock` reads 130
  rows instead of 120 before it tests the lock. The isolated repeat failed again (exit 8,
  [#1746](https://github.com/zidage/AltRaw/issues/1746)). Across both groups after the repeats,
  383 of 392 passed, six failed, three were disabled and none skipped.
- The extra Debug run used the same build loop and serial CTest options. 142/142 passed in
  110.21 s (exit 0, none disabled or skipped). This includes a repeat of the metadata test,
  38 AlcedoQanGraph, 26 node delegate, 29 graph draft, ten memory service and 12 translation
  cases. The filters also selected six curve histogram tests, seven SceneMixer checkpoint
  tests, the Mixer preset test and 12 Nodes panel tests. These cover menu equivalence,
  rebind, reconnect, cancellation, keyboard navigation, nested moves and removal failure.
- The final `alcedo_main` build excludes all probes. The Release check
  `ctest --test-dir build/release -j 1 -R '^ProductionBinaryLoadsQuickQanavaModule$'`
  passed 1/1 (exit 0).

**Limits.** Automated Windows input and inspection of captures. The desktop exercise loads
the real workspace in the test executable. There was no manual session in the standalone
application, no native macOS or Linux run and no full suite. The scale checks cover the Add
menu. They do not repeat every mask, port and group command at each scale. Offscreen results
only establish owner state and geometry. The native log still reports Library, maintenance,
photo strip width (#1747) and QuickQanava VisualConnector warnings. The latter reads width,
height and z after its source port goes away. Track this with the ME9 results in #1737.

**Workspace return under a database lock (2026-12-27, [#1746](https://github.com/zidage/AltRaw/issues/1746)).**
The grid reads one page beyond the last visible row (#1552). Its second page included all ten
remaining photos in the 130-photo project. The test now waits for that read and uses row 245
of 246. It checks that neither the grid nor the filmstrip has the photo before taking the lock.

With that setup alone, the UI took 30,074 ms to process the click and subsequent events.
The Windows debugger showed a failed thumbnail callback waiting in `ImagePoolService::Read`
on the UI thread. A pool miss can hold the pool lock during a database read. The thumbnail
manager now checks the source on a worker after a failure and when a missing photo returns
to view. Releasing the tile cancels its pending check.

The final Windows Debug run measured 263 ms for the click and 588 ms including 300 ms of event
processing. The editor opened while the lock was held. Only after release did the query
return the expected file at row 245. The window reported no application QML warnings.
The test uses the application type registrations. The grid reads the slider's drag state
and the maintenance dialog uses the progress ring's own dimensions.

The Debug application and four test targets built. Serial CTest passed 40 of 41 in 255.72 s.
All 13 thumbnail tests passed, including source restoration after a tile release and a new pin.
All four selected library query tests and 17 editor list sync tests passed. Six of seven
workspace tests passed. The manual sidebar test still counted two size changes per toggle
(#1402). The isolated repeat of `ReturnToEditorDoesNotWaitForDatabaseLock` passed (exit 0).
This test uses synthetic photo entries and checks routing and query delivery, not RAW display.

**Photo strip width (2026-12-27, [#1747](https://github.com/zidage/AltRaw/issues/1747)).**
The camera label took the space left by the file stem. The stem also read the implicit width
of that same label. The strip now measures the camera text with `TextMetrics` in the label font
before it allocates space to the stem. It keeps the existing 64 px limit on the reservation.

Windows Debug built the application and both test targets. Serial CTest passed all nine
`EditorHistoryVersionsRailLifecycleQmlTest` cases in 23.61 s. The new case changes the EXIF
reader between short and long names at 260, 320, 460 and 260 px. Only the long stem elides.
The extension follows the drawn stem. The camera stays on the right with the same baseline.

The native `EightBranchesKeepTheirLayoutAndOneCommitPerDrag` test now fails on photo strip
warnings. It failed on the original QML with one camera width warning. After the change,
Windows Debug at 100% and Release at 150% each passed with no photo strip warnings at
260, 320 and 460 px. The Release application also built. Both builds still reported the
separate viewport placeholder warning ([#1748](https://github.com/zidage/AltRaw/issues/1748))
and the QuickQanava source port warnings. No manual, macOS, Linux or full-suite run.

**Panel and memory revision (2026-12-27, #1737 and #1744).**
The maintainer chose external names for all Grade and Mixer cards. This decision replaces
the inline name and the header controls in ME3 through ME5. Reserve one 20 px row above
the icon. Measure the full name at 11 px. Keep the row and hide the text when it does
not fit. Keep the full name in the tooltip and accessible name. This keeps the lock,
ports and adjacent nodes in place. A shared reference baseline aligns Chinese, Latin
and mixed rows in Nodes, Layers, Mixer controls and the two GPU readings.

The single icon shows the other view. A right click opens the commands for this view.
The Nodes menu expands or collapses all Mask drawers through the layout store.
The Layers menu adds a Grade before DRT/Post. Opening the menu leaves the graph intact.

The initial revision in `99b3f6555` put both bars in the toolbar. The correction below supersedes this placement. The first shows measured device use.
The second shows the full-resolution device peak. The tick marks the current budget
when the forecast uses the same heap. Stripes show the part above that budget.
Windows can change this budget before export. A device forecast keeps the estimate and
explains that export checks again. The pipeline still decides whether the real request
can proceed. The popup reports swap separately. Closing it removes the diagnostics
and keeps the two readings.

Windows Debug built `alcedo_main` and the affected tests with four build workers and
one link at a time. `EditorRealRawGpuE2eTest` ran on the RTX 3080 Laptop GPU with
`QT_QPA_PLATFORM=windows`. The branch test used `ALCEDO_RUN_BRANCH_EDIT=1`. It opened the
switch menu at 260, 320 and 460 px. A capture at 320 px showed the entire external
`Color Grade 1` and both readings. The first English capture cut the unit from
`≈ 984.2 MiB`. Increasing the value column to 80 px fixed it in both languages.
The toolbar kept its width. The regression test also checks a peak just below 1 GiB.

| EightBranchesKeepTheirLayoutAndOneCommitPerDrag | Time | 100 layout moves | Exposure input p95 outside / inside the report |
| --- | --- | --- | --- |
| English at 100% | 55.30 s | 0 renders and 0 edits | 322 / 302 µs |
| Simplified Chinese at 150% | 59.37 s | 0 renders and 0 edits | 335 / 382 µs |

Each 100-update exposure drag made one commit. With `ALCEDO_RUN_MEMORY_REPORT=1`,
`InspectingMemoryLeavesThePresentedRawFrameUnchanged` passed in 20.86 s. The report
showed both readings. Escape removed the details. QuickQanava still logged the missing
source port during teardown. The budget test changed the reported amount from 6000
to 8000 MiB. It did not force DWM to release memory or perform a full export.
Serial CTest (`ctest --test-dir build/debug -j 1 -R` with the seven target names)
ran 308 enabled cases in 478.19 s. The first run passed 307. The canvas test still
clicked the top left switch. Move its click to the empty top right corner and retain
the original graph coordinates and cancellation checks. After the test rebuild, all
six checks passed in 15.69 s. These covered that case, menu opening, drawer commands,
shortcut equivalence, tab order and `ProductionBinaryLoadsQuickQanavaModule`.

All enabled cases passed across these runs. The totals were 38 in `AlcedoQanGraphTest`,
111 in `EditorNodeSelectionLayoutTest`, 27 in `EditorNodeDelegateQmlTest`, 103 in
`EditorNodesPanelQmlTest`, nine in `EditorHistoryVersionsRailLifecycleQmlTest`,
eight in `EditorMemoryIndicatorTest` and 12 in `SimplifiedChineseCatalogTest`.
The Delete key case remains disabled. The old workspace shell test has no registered
target. No manual desktop, Release, macOS, Linux or full-suite run for this revision.

**GPU toolbar correction (2026-12-27, ME7 and ME9).** The maintainer requested a
single GPU icon in the navigation bar. This replaces the persistent rows in
`99b3f6555`. The 16 px icon uses the original 28 px area. Hover or keyboard focus
opens the report. Only the report shows both bars, device values and swap details.
The popup calls `inspect(true)` on open and `inspect(false)` on close.
`EditorMemoryIndicator::Reading` returns an empty map while closed. The icon keeps
its status color and the device budget remains advisory.

Windows Debug built `alcedo_main` and three test targets. Serial CTest passed 21/21
in 6.97 s. `EditorMemoryIndicatorTest` (8) checked icon geometry during task expansion,
hidden tracks, the common byte scale and budget changes. `SimplifiedChineseCatalogTest`
(12) checked translations. `ProductionBinaryLoadsQuickQanavaModule` passed.
`EditorRealRawGpuE2eTest.InspectingMemoryLeavesThePresentedRawFrameUnchanged` passed
in 20.68 s on the Windows desktop. Moving from the icon to the bars kept the report
open. Moving to the photo closed it. Hover opened it again and Escape closed it.
Inspection preserved the displayed frame and render count. No Release, macOS, Linux
or full-suite run for this correction.

## Acceptance matrix

| Exercise | Observable result |
| --- | --- |
| A serial project without Mixers | Existing edits, history, detached Grades and shortcuts work. Viewing creates no project upgrade. |
| Add Serial, Parallel and Layer by all three commands | Menu and key produce equivalent topology. Each action is one edit. Repeated Add extends the matching group. |
| Two, three, four and eight branches, including a nested group | Every named input is reachable. Follow a selected curve through its exact destination. No shared source disappears. |
| Switch views with a hidden selection, then supply an ambiguous projection | Reveal one owner. Only Layers shows the gray overlay. Restore the rows when the mapping is complete. |
| Reconnect one of several readers, then cancel a second reconnect | Only the specified port changes. Its ID survives. Cancel leaves no candidate. |
| Cycle, duplicate tip, stale port, one remaining input or partial overlap | Identify the failed edit. Publish no incomplete change. Keep history and the visible graph consistent. |
| Reorder Layer, move its card, switch to Parallel and Undo | Foreground follows the port order only. Parallel hides priority and mode. Undo restores the original mode. |
| Masked Grade, hidden Grade, direct reference, locked Grade and visible identity input | Correct owner and Mask operation. No implicit mask creation, unlock, hide or deletion. |
| Mask edit, Compare, multi-selection, photo switch and Version checkout | Only the appropriate transient page appears. No controls write during loading. |
| Failed save, recovery, reopen, copy and preset application | Preserve the project version rule, durable graph and explicit errors for unsupported transfers. |
| 260, 320 and 460 px, 100% and 150% scaling, both languages | Readable names, icons and key caps. Keyboard reaches all menu rows, ports and group controls. No clipped popup. |
| Task idle, running and failed with all GPU states | The single GPU icon stays in place. Both bars appear only in the report. Active inspection survives task animation. |
| Low memory, no source, changed preview and concurrent export | Distinguish observed swap, forecast and refusal. A later real render can succeed after a failed forecast. |

Run 100 layout moves, 100 selection changes and 100 slider updates separately on the same eight-branch scene.
Use an unmasked selection for the navigation count. Exclude the initial frame and explicit preview actions.
Expect zero history writes and image renders for layout alone. Do not rebuild the UI topology for slider changes.
Count the memory planner's forecast work separately from canvas layout.
Measure inspection frequency during the drag and after release. Require at most one outstanding request and an updated final report.
Compare against the same build with the pointer outside the popup. Investigate repeat work before closing the step.
Do not hash pixels, serialize a document or traverse all graph edges for each slider update.
For Vulkan results check extent, finite values, range and the operation's invariants. Use no stored pixel reference.

## Verification

Run from the repository root. Use [build and test rules](../../../dev/build_and_test.md).
Configure after build registration changes. Keep existing cache options for unrelated modules.
Use the following PowerShell commands on Windows. Build one target at a time. Limit linker threads.
Do not start a full suite. Check each required case in discovery before recording success.

```powershell
$env:_LINK_ = '/CGTHREADS:2'
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_VULKAN=ON -DALCEDO_ENABLE_BRUSH_MASK=ON
if ($LASTEXITCODE) { throw 'Configure failed' }
$env:PATH = "$PWD/build/debug/vcpkg_installed/x64-windows/debug/bin;$env:PATH"

function Test-MixerEditor([ValidateSet('1','2','3','4','5a','5b','6','7','8','9')][string]$Step) {
    $groups = @{
        '1' = 'PipelineGraphTopologyDeltaTest EditorSessionNodeCommandTest EditorSessionHistoryPortTest PipelineHistoryApplierTest PipelineEditBatchTest PipelineDocumentDefaultNameTest GpuDagModelGraphTest'
        '2' = 'EditorNodeGraphDraftTest EditorNodeGraphProjectionTest EditorNodeSelectionLayoutTest EditorSessionNodeCommandTest PipelineGraphTopologyDeltaTest AlcedoQanGraphTest'
        '3' = 'AlcedoQanGraphTest QanDelegateLibraryTest EditorNodeDelegateQmlTest EditorNodeSelectionLayoutTest EditorNodesPanelQmlTest MaskThumbnailCoordinatorTest MaskThumbnailServiceTest QuickQanavaProductionIntegrationTest'
        '4' = 'ShortcutRegistryTest RegisteredShortcutQmlTest ShortcutSettingsQmlTest EditorNodesPanelQmlTest EditorNodeSelectionLayoutTest EditorSessionNodeCommandTest AlcedoQanGraphTest'
        '5a' = 'EditorNodeGraphProjectionTest EditorNodeSelectionLayoutTest EditorHistoryVersionsRailLifecycleQmlTest EditorNodesPanelQmlTest EditorMasksPanelQmlTest MaskThumbnailCoordinatorTest'
        '5b' = 'EditorNodeGraphProjectionTest EditorNodeSelectionLayoutTest EditorNodesPanelQmlTest EditorMasksPanelQmlTest MaskThumbnailCoordinatorTest EditorSessionNodeCommandTest EditorSessionHistoryPortTest'
        '6' = 'EditorAdjustmentContextTest EditorPanelProjectionTest EditorAdjustmentSnapshotQmlTest EditorAdjustmentHeaderQmlTest EditorNodeSelectionLayoutTest EditorSessionNodeCommandTest EditorComparisonControllerTest'
        '7' = 'EditorMemoryIndicatorTest RenderMemoryServiceTest EditorSessionRenderSchedulerPortTest EditorComparisonControllerTest EditorComparisonViewQmlTest EditorWorkspaceNavigationQmlTest ExportServiceTest'
        '8' = 'EditorMemoryIndicatorTest RenderMemoryPlanTest RenderMemoryServiceTest VulkanContextTest EditorSessionRenderSchedulerPortTest ExportServiceTest'
        '9' = 'EditorSessionHistoryPortTest EditorSessionCheckpointStoreTest EditorSessionNodeCommandTest EditorNodeSelectionLayoutTest DocumentTransferTest AdjustmentTransferServiceTest ExecutorSnapshotRenderTest ExportServiceTest EditorMemoryIndicatorTest EditorWorkspaceSwitchQmlTest'
    }
    $targets = $groups[$Step].Split(' ')
    foreach ($target in ($targets + @('alcedo_main'))) {
        cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
        if ($LASTEXITCODE) { throw "Build failed for $target" }
    }
    foreach ($target in $targets) {
        $pattern = '^' + [regex]::Escape($target) + '\.'
        ctest --test-dir build/debug -N -R $pattern
        if ($LASTEXITCODE) { throw "Discovery failed for $target" }
        ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
        if ($LASTEXITCODE) { throw "Tests failed for $target" }
    }
}
```

Pass the step ID without the ME prefix. For ME5a use `Test-MixerEditor 5a`. For ME5b use `Test-MixerEditor 5b`.
`EditorMemoryIndicatorTest` is new in ME7. Use `ProductionBinaryLoadsQuickQanavaModule` after ME3 and ME9.
Run `ctest --test-dir build/debug -j 1 -R '^ProductionBinaryLoadsQuickQanavaModule$' --no-tests=error --output-on-failure`.
For timing, configure `win_release` with the same flags. Build the application with the same wrapper and four jobs.
Check native keys and display scaling on Windows, macOS and Linux. Use the existing platform presets and Vulkan.
Do not treat synthetic offscreen input as proof of pointer or focus behavior.
Run owner tests and record any skipped QML checks. Keep temporary evidence under `build/tmp/mixer_editor/`.
Record measurements before removing temporary files. If a dependency changes, revise its phase before implementation.

## Record format

Replace each planned record with the date, revision, branch, status, actual modules and measured diff size.
List the implemented behavior and any omissions. Trace success and failure through the real owners.
Record commands, exit codes, discovered, passed, failed, disabled and skipped counts.
Separate automated results, manual checks and unavailable platforms. Include resource measurements where applicable.
Link durable evidence. Record defects and corrections with the affected step in #1737.
Keep the issue open until all required results exist and its single PR merges.
