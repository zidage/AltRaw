# Brush masks, stroke history and incremental rendering

Updated 2026-12-24. [Tracking issue #1698](https://github.com/zidage/AltRaw/issues/1698).
Source audit at [1dcd00955](https://github.com/zidage/AltRaw/tree/1dcd00955f8b62666eb12075222e2ac91bd67225).
B1 through B3 are complete. B4 includes session history from [#1715](https://github.com/zidage/AltRaw/issues/1715).
B4 passed automated checks. B5 enables Brush by default and limits copied adjustments to the
open project. The maintainer deferred Linux GPU and physical input checks.

## Goal

Let a photographer paint a correction on a Color Grade and see the photo change during the stroke.
For example, start with an AI People mask. Paint missing hair on an Add row.
Paint unwanted background on a Subtract row. Erase part of that correction without changing the AI recipe.

Keep the tool ready for the next stroke while the previous one saves.
Each effective release adds one local step. Finish saves the entire correction as one photo edit.
Reopening the photo must not replay previous strokes.
After 1000 strokes, a small correction must still process only new dabs and affected source regions.

This plan continues the [Node Editor work](node_mask_editor_master_plan.md).
It keeps the [NM7 input rules](node_mask_editor/phase_nm7_viewer_mask_creation_plan.md),
the [SM8 display path](ai_segmentation_mask/phase_sm8_gpu_coverage_and_display_plan.md)
and the [mask operations](mask_algebra_and_range_exclusion_plan.md).
Use [Vulkan](vulkan_only_backend_plan.md) on every platform. Keep the existing decode and render quality.

## Decisions from the design discussion

**What belongs in history?** Saving only the path would make a cold render replay every dab.
Saving a complete image per stroke would repeatedly process unchanged pixels.
Keep each stroke once as binary data. Store its raw coverage in shared R8 tiles.
R8 stores one unsigned byte of coverage per pixel. A dab is one sample of the brush tip.
History selects the saved result by key. It never tries to reverse a paint operation by erasing it.

**Why share Feather?** The [September plan](https://github.com/zidage/AltRaw/blob/1dcd00955f8b62666eb12075222e2ac91bd67225/docs/roadmap/altraw/edit/brush_mask_architecture_master_plan.md)
required a separate signed-distance calculation. The current AI mask passes already filter R8 on Vulkan.
Use one Gaussian implementation for both sources. Its finite kernel gives each incremental update a known input region.
Zero Feather preserves weak strokes. A positive sigma can soften a narrow gap. Check that behavior on real photos.

**Why five steps?** The initial breakdown separated measurement, storage, Feather, display, input and history.
Measure the format while building storage. Test Feather together with rendering.
Test release order and Undo together. Keep a separate step for hands-on work with the controls.
Finish with copy and paste between photos of one project and release verification.

The five steps and shared Feather are design decisions. Tile size, binary encoding, shortcuts and tip defaults are proposals.
B1 records the measured format choice. B2 records the visual choice. B4 verifies the controls.
Do not change a released file format or enable a product preset as part of this document change.

## Source audit

Paths below start at `altraw/src/`. Resolve public headers under `include/` and QML under `ui/alcedo_main/qml/`.

| Area | Evidence | Consequence |
| --- | --- | --- |
| Build | All presets turn Brush off. `edit/CMakeLists.txt` builds six optional sources. `edit/runtime/graph_compiler.cpp` rejects Brush. | Keep the switch off during development. Add Vulkan support before removing the rejection. |
| Input | `edit/mask/brush_canonical_sampler.cpp` emits the press, carries unused distance and emits the final point once. `edit/mask/brush_spatial_index.cpp` rebuilds from all strokes. | Reuse sampling. Add an append operation for only the new samples. Keep 64-texel work bins independent of storage tiles. |
| Source | `edit/mask/mask_model.hpp` holds a vector of strokes. `edit/runtime/result_content_key.cpp` hashes every sample. | Replace the vector in the document with a compact reference. Keep sample bodies out of the render key. |
| History | `app/editor_session_service.cpp` stores the AI asset before `CommitAiMaskSource`. `app/editor_mask_creation_controller.cpp` publishes AddMask or ReplaceMaskSource. | Reuse these operation types and the failure path. Give each Brush session one photo edit. |
| Journal | `edit/history/mini_git_working_history.cpp` appends the journal before inserting a commit. The file writer calls stream flush. | DuckDB and the editor journal have separate writes. Test process interruption. A stream flush alone gives no power-loss guarantee. |
| Assets | `storage/store/mask_asset/mask_asset_store.cpp` checks keys and uses zlib per row. The key includes dimensions, bounds and pixels. | Store a tile as an asset with its own valid descriptor. Batch database work. Avoid a project session per tile. |
| Cleanup | `app/pipeline_service.cpp` prefilters on AI kind. `edit/mask/ai_mask_asset_references.cpp` collects AI keys only. `storage/store/sleeve/project_maintenance_store.cpp` also collects them. | Teach all three paths to follow Brush roots before any writer can publish them. |
| Rendering | `edit/runtime/mask_coverage_texture_cache.hpp` manages device reads and submissions. `edit/runtime/vulkan/vulkan_mask_pass.cpp` already samples R8 with range, invert and opacity. | Share texture lifetime, sampling and display. The AI candidate currently expects an AI allocation. Add a distinct Brush input. |
| Edges | The detached Brush helper uses signed distance. `edit/runtime/vulkan/shader/ai_mask_coverage.slang` uses Gaussian weights in two passes. | Reuse the Gaussian passes and edge planner for both sources. Apply shared mask fields once. |
| Controls | Historical revision `f0f3ecdd8^` had Paint, Erase, Move, diameter, strength and feather. The current `EditorMasksContextPanel.qml` keeps Range above a scrolling section. | Keep the current panel structure. Give the canvas direct controls. |
| Paste | `app/adjustment_transfer_package_builder.cpp` omits AI masks or rejects expressions that require them. `app/document_transfer_planner.cpp` remaps experimental stroke IDs. | Preserve AI restrictions. Share immutable Brush data within the open project. |

## Small storage experiment

Each run starts with an empty 4096 by 2731 R8 image. A full image contains 11,186,176 bytes.
Each set contains 60 straight strokes. Every fourth stroke erases the preceding path.
Skip identical results. Compress every changed nonempty tile separately with the default zlib level.
A zero tile needs only an empty slot. Count repeated nonempty tiles before deduplication.
The table gives cumulative compressed pixel bytes. The last column counts changed tile slots, including cleared slots.

| Tip | Path | Releases with changes | Whole image | 128 | 256 | 512 | Slots at 256 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Hard | Detail | 60 | 953014 | 28975 | 26621 | 38337 | 136 |
| Hard | Broad | 58 | 1145993 | 94336 | 91922 | 155925 | 696 |
| Hard | Diagonal | 60 | 1893302 | 884154 | 1098447 | 1515817 | 1544 |
| Half hardness | Detail | 60 | 1852449 | 114422 | 104209 | 143193 | 136 |
| Half hardness | Broad | 60 | 38767241 | 5167742 | 5656561 | 8062626 | 708 |
| Half hardness | Diagonal | 60 | 32260296 | 10026824 | 10260410 | 10137438 | 1557 |

Start with 256. On the broad soft path, 128 produces 1886 changed slots against 708 at 256.
It saves about 0.47 MiB of pixel data. Measure the cost of extra rows and reads before choosing the format.
For the hard detail path, a flat array of 176 binary keys costs 2816 bytes per release.
Over 60 releases, that array alone costs 168960 bytes. The pixels cost 26621 bytes.
Use shared rows and sparse entries. Include the actual index, stroke data, WAL and checkpoint in the next measurement.

This experiment measures compression only. It excludes DuckDB pages, transaction costs, Vulkan, edge processing, photo rendering and real hand movements.
See the reproduction procedure at the end.

## Design

### One local step per effective stroke and one photo edit per session

1. Map input through the displayed photograph into full reference pixels. Subtract placement. Preserve off-image motion without clamping it to the border.
2. The session owner calls `BrushCanonicalSampler`. Keep the press and the final point even within one display interval.
3. Send only new samples to the render worker in input order. Combine presentation requests when busy. Keep every input segment.
4. On release, finish the sampler. Seal the affected device tiles for that stroke. Allow the next input sequence immediately.
5. Read back only touched raw tiles after their submission completes. Compare final bytes with the preceding root. Omit unchanged tiles.
6. If all bytes match, discard the draft. Create no empty row, commit or redo branch. Cancel has the same publication rule.
7. Write new objects in one short storage transaction. Apply the verified key to the working photo and local history.
8. Use AddMask for the first effective stroke. Use ReplaceMaskSource with small before and after references for later strokes.
9. Preserve each release boundary when two releases arrive before the first write completes. A second stroke may draw against the sealed first result.
10. Apply releases in order. On failure, restore the last verified local root. Remove dependent drafts from the display. Report the failed stroke. Retain the input for explicit retry while the tool stays open.
11. Queue Undo, checkout, save, export and navigation behind released work. Cancel an unfinished stroke on mapping loss. Never retarget it to a new image.
12. Start local history on creation or selection. Keep the initial state as the Undo limit.
    Record completed moves and property changes locally. Keep Redo until an effective edit replaces it.
13. On Confirm or navigation, combine the applied steps into one reversible batch.
    Compare sparse row index keys to recognize equal coverage. Discard an empty new mask.
    Cancel restores the opening values. A failed journal write leaves the tool open for retry.

The UI can show a pending result. Confirm history only after journal success. Keep the previous photo visible until the matching replacement arrives.
A crash after the object transaction can leave unreferenced rows. A crash after journal append must find every referenced object.
Serialize cleanup with publication through the project owner. Test cleanup between object commit and journal append.
Check the journal owner again before B3. [Background save work](https://github.com/zidage/AltRaw/pull/1590) also changes recovery.
Use the journal in the target branch. Do not create a second journal for Brush.
Reject missing objects, corrupt bytes and unknown encodings. Abort deletion if any live reference cannot be resolved.

### Persistent data

Use the existing project database and `Storage::OpenSession`. Proposed records follow.

- A Brush source holds a state key, placement and source feather. The state identifies an ordered stroke tip and a raster root.
  Keep dimensions, basis and algorithm identity in the state. The complete document and edit JSON carry no sample lists or tile arrays.
- Store one immutable stroke body per effective release. Link it to the prior stroke tip. Record mode, local bounds and count.
  Start with little-endian binary32 x, y, radius, strength and hardness. This costs 20 bytes per dab before compression.
  Compare lossless delta encoding and parameter runs on recorded input. Use a bounded decoder. Reject invalid counts, nonfinite fields and truncated data before allocation.
- Use the current canonical long-edge limit of 4096 for the research build. Keep the full photo decode and export policy.
  Check fine lines on high-resolution RAW files at 100% and 200%. Resolve precision failures before format approval.
- Use sorted sparse tile columns per row and an ordered row index. A 4096-square frame spans 16 by 16 aligned tiles at 256.
  Reuse immutable rows. Clip the displayed region at the image edges. Reserve missing slots for zero only. A missing referenced asset is an error.
  Use signed local coordinates for added areas after movement. Keep off-frame content when the user moves the mask back.
- Use the existing asset key for tile bytes. Put local position in the index. Use tile-local unit bounds for identical equal-sized tiles.
  Distinguish row, root, stroke and state bytes by record type. Verify sizes, order, keys and references on read.
- Keep the journal commit identity out of the bytes that it hashes. Use the journal to relate the edit to its state.
  Key raw rendering by raster content and basis. Key final rendering by placement, feather, shared fields and the existing scene dependencies.
- A cold read walks the selected raster index. It never walks the stroke chain. Undo and Redo switch roots and compare row and tile keys.
  Version branches share unchanged objects. A new stroke after Undo starts at the selected tip.
  Retain stroke bodies for exact source editing, transfer and explicit repair. Ordinary rendering never repairs corrupt data.
- Copy adjustments between photos of the open project only. Clear the copied values and prepared
  selection when the project closes or changes. Keep them when the user changes photos.
  Preserve the source basis and normalized placement. Give pasted masks new IDs. Reuse the
  immutable state keys in this project. Reject missing data before publishing the edit.
  Keep the AI expression restriction. Save and reopen the same project to verify the result.
- The audited project metadata accepts 0.10.0 through 0.17.0. The document format is 7. The edit batch format is 4.
  Preserve supported Brush-free input. Reject abandoned experimental Brush encodings. Require a new project identity for Brush-bearing saves.
  Review old-reader rejection, migration, transfer schema and byte limits before the first format change. Do not reuse the old 0.7.0 cutoff.

### Ownership and publication

| Owner | Input and result | Lifetime and failure |
| --- | --- | --- |
| Editor adapter | Map the pointer with the displayed geometry. Read the active tool, scalar fields and bounds. | Keep no sample bodies in QML. Cancel unfinished input when the mapping changes. |
| Proposed `app/brush_edit_session.cpp` | Begin with the selected grade, optional mask and tip. Append ordered points. Finish or cancel the open stroke. | The editor owner holds the sampler and pending releases for one target. Reject overlapping moves and invalid points. |
| Render workspace | Take new sample spans and a scoped source read. Produce dirty raw tiles and filtered coverage. | Keep sealed tiles for each pending release until readback completes. Later strokes must not overwrite those bytes. |
| Proposed `storage/store/brush/brush_store.cpp` | Store verified objects through a short storage session. Return the state key. | A failed batch leaves the old root usable. Never wait for a GPU submission with the database lock held. |
| Editor history owner | Apply a verified source and publish the typed edit. Select the prior root for Undo. | Keep local changes and selection if the journal write fails. Leave unreachable objects for cleanup. |

For example, stroke B can touch the same tile while stroke A still awaits storage.
Keep A's sealed bytes available so the first Undo returns exactly to A. Test this sequence through the production queue.
Use the existing session, queue and GPU submission ownership. Avoid additional copies of the document or the full mask.

### GPU work

Use Vulkan and Slang only. Keep one writer per texel. Bin dabs by their actual support.
Run workgroups over dirty bins. Preserve dab order within each bin. Avoid a dispatch per dab or per storage tile.
Compute in float32 and quantize the dab once to R8. Paint uses `max(old, dab)`. Erase uses `min(old, 255 - dab)`.
Applying the opposite mode cannot undo a stroke. Painting 200 over 120 loses the prior 120.

Keep a committed texture and private modified regions for work in progress. Retain regions until all GPU readers and the release readback finish.
Use the workspace submission tracking. Never overwrite an image with an active reader. Bound outstanding allocations and queue input on pressure.
Release session textures on image exit. A warm edit must avoid a whole-texture copy, upload or CPU download.

Share the existing R8 edge planner, weight generation, Vulkan recording, work textures and Slang entry points.
Both sources supply raw R8 and a descriptor. The Brush supplies no AI recipe, analysis render or model session.
Use the Brush raster extent for the edge calculation. Set Expand to zero. Keep AI settings and output unchanged.
Use the existing Gaussian sigma range of 0 to 50 source texels. At zero, return the raw R8 read directly.
Keep raw tiles and source Feather separate. Changing Feather invalidates the filtered result without rewriting the tiles.

For a stroke, get the actual kernel radius R from the shared weight count minus one.
Expand each changed region by R on each side for the output. Merge overlaps. Clip to the real raster.
Read R more texels of context around each output region, including unchanged neighbors. Use the prior raw data outside the stroke.
The horizontal pass needs the rows above and below the output. The vertical pass writes only the requested output.
The current shader clamps to its work rectangle. Supply the full context before cropping or add shared region offsets.
Never clamp at tile boundaries. Preserve the AI border rule at the real image edge.
For a sigma change, invalidate the full affected mask, including the previous and new edge extents.
Verify regional and full-domain results with the same Vulkan operation. Check seams, narrow lines and weak strokes.
Gaussian Feather can lower the peak of a thin stroke or soften a narrow erased gap. Review these effects at real display scale.

Feed the resulting coverage into the shared raster pass, Range, invert, opacity, mask expression, grade and display.
Update the photo during input even with the tint hidden. Report the coverage and photo timings separately.
Respect all downstream dependencies. A small raw update does not prove that a grade, spatial filter or display can use the same rectangle.

## Interaction proposal

Use the existing Grade header, mask list and Range section. Follow `ui/alcedo_main/DESIGN.md`.
The header action starts a new Brush on the chosen grade. Use the existing locked-node prompt.
Let the user set the tip before the first press. Select an existing Brush row to resume editing.
The first effective stroke creates the row. Keep the chosen mode after each release.

```text
Range                                           >
Brush
[ Paint ]      [ Erase ]      [ Move ]
Diameter     -------------------      80 px
Hardness     -------------------     100 %
Strength     -------------------     100 %

Mask
Feather      -------------------       0 px
Opacity      -------------------     100 %
Invert                                  [ ]
```

- Use the existing mode selector, compact IconActionButton and EditorDragSlider. Use theme spacing, text and neutral selection.
  Keep the upper Range section fixed. Scroll the lower controls on narrow screens. Retain keyboard focus and translated accessible names.
- Diameter, Hardness and Strength affect future Paint and Erase dabs on new and saved masks.
  Start with a diameter of 2% of the short edge. Start with Hardness and Strength at 100%.
  Remember Diameter and Hardness across sessions. Strength limits coverage. Repeated dabs at the same point do not accumulate.
- [#1714](https://github.com/zidage/AltRaw/issues/1714) uses the linear edge in the existing Vulkan stamp.
  For diameter D in photo pixels and hardness h = Hardness / 100, the tip radius is R = D / 2.
  The core has radius hR. Coverage decreases linearly from Strength at hR to zero at R.
  At 100%, use the hard disk through R. At 0%, the transition spans the full radius.
  The effective soft edge has width R(1 − h) in photo pixels, independent of zoom and raster scale.
  A 1000 px tip gives 50 px at 90% and 300 px at 40%. A 1500 px tip gives 750 px at 0%.
  Each dab stores its own radius and hardness. Resizing leaves previous dabs and their tiles intact.
- Feather and Opacity apply to the whole mask. Feather keeps its Gaussian sigma of 0 to 50 source texels.
  A new mask starts at zero unless the user saved another setting. A saved mask retains its own sigma.
  Use one local step per completed field adjustment or move.
  Loading a selection writes nothing. Editing the tip alone writes nothing. Disable Erase and Move until a Brush exists.
- Draw the tip circle at R. Below 100% Hardness, draw the inner dashed circle at R(1 + h) / 2.
  This marks half strength before mask Feather, including at 0% Hardness. Alt-drag scales both circles around the press.
  For positive mask Feather, show the separate outer guide at two standard deviations beyond R.
  Distinguish Erase by dashes and a minus sign. Hide the tip in Move. Move changes placement only.
  Keep the cursor on the input path without waiting for photo rendering. Hide it on mapping loss.
- In the mask shortcut scope, use brackets for Diameter. Shift with brackets changes Hardness by five percentage points.
  Ignore text fields.
  Hold Alt or Option and drag horizontally to change Diameter. Hold Ctrl to erase temporarily.
  Keep the action of the press until release. Use the readout above the filmstrip for the common keys.
  The keyboard button in the Brush heading and Ctrl+/ open the full list.
  Keep wheel zoom. Use Space with drag to pan between strokes. Preserve current keys outside the tool.
  Escape cancels the open stroke. A second Escape exits. Enter exits after pending releases. The close icon cancels all local edits.
  The History buttons, Brush buttons and editor shortcuts use local Undo and Redo until exit.
- A Brush can subtract from an AI subject through the existing group operation. Paint the region to exclude on that row.
  Erase removes that correction. Never rewrite the AI recipe or its R8. Show the selected operand and the grade result through existing selection rules.
- Check the shortcut and dual-circle conventions in [Capture One](https://support.captureone.com/hc/en-us/articles/360002625858-Changing-Size-and-Hardness-parameters-of-the-brush).
  [Lightroom Classic](https://helpx.adobe.com/lightroom-classic/desktop/process-and-develop-photos/apply-local-adjustments.html) distinguishes flow from a maximum.
  Avoid a Flow label for max/min coverage.

## Implementation sequence

Use five steps. Verify the result of each step with the checks below.
Read the current AGENTS.md, area documents and applicable skills before implementation.
Recheck the branch and callers. All new APIs, files and tests below are proposals.

| Step | Result | Requires | Estimated lines per review | Status |
| --- | --- | --- | --- | --- |
| [B1](https://github.com/zidage/AltRaw/issues/1699) | Save changed tiles and reopen the selected result | Source audit | Encoding 1100–1650, storage 1100–1650 | Complete |
| [B2](https://github.com/zidage/AltRaw/issues/1700) | Paint on Vulkan and render with the shared Gaussian Feather | B1 | Stamps 1000–1600, shared coverage and display 1250–1750 | Complete |
| [B3](https://github.com/zidage/AltRaw/issues/1701) | Keep each effective release reversible within the session | B1, B2 | History 1000–1550, input 1100–1650 | Complete |
| [B4](https://github.com/zidage/AltRaw/issues/1702) | Draw, erase and move with the editor controls | B3 | Controls 1050–1650 | Implemented, desktop checks pending |
| [B4 session history](https://github.com/zidage/AltRaw/issues/1715) | Share local Undo with AI Mask and save one correction | B4 | 750–1200 | Implemented |
| [B5](https://github.com/zidage/AltRaw/issues/1703) | Transfer, verify and enable the complete tool | B4 including #1714 and #1715 | Project copy 300–500, tests and device checks 900–1300 | Enabled by default |

Each range covers one reviewable change, including tests, registration and documentation.
Keep separate reviews for the data format and database, GPU writes and reads, journal and input, transfer and packaging.
Split any change that risks exceeding 2000 lines. Keep one verification record per step.
The verification commands below name the targets for each step. Record each result after its checks pass.

### B1. Store only the changed tiles

#### Storage format and compatibility

Saves with Brush objects use project metadata 0.18.0. Brush-free saves keep 0.17.0. Readers through 0.17.0 reject it.
Keep 0.10.0–0.17.0 Brush-free projects readable and add the empty object table on open.
Product presets stay off and use 0.17.0. Keep document 7, batch 4 and WAL 7.
Brush source 2 has exactly kind, source_format_version, state_key, placement_translation
(two finite reference coordinates) and feather_radius (finite, nonnegative).
Reject earlier inline strokes, single assets and unknown fields. Reject project-local Brush keys in
portable v7 files. In-memory copy uses the open project. No existing root or commit needs rehashing.

Each BrushObject holds a lowercase 32-digit XXH3-128 key and its exact bytes.
All records start with a one-byte kind and version byte 1. Keys inside records use 16 bytes
in display order. Numbers use little-endian 32-bit integers or binary32. Reject trailing data.

- S stores mode (byte 0 or 1), previous-tip flag (byte 0 or 1), optional tip key, ID byte
  count and ID (1–255 bytes), dab count (1–1048576), then left, top, right and bottom in local
  reference pixels including radii. Each run stores count, radius, strength, hardness and
  count pairs of x and y. Compare parameter bits exactly. Validate the entire stream before
  allocating samples. Bound each object at 25 MiB.
- C stores a nonempty row of columns. R stores a raster index of rows, possibly empty.
  Each has a count up to 4096 and strictly increasing signed coordinates with one key each.
  Store full square R8 tiles with unit bounds. Absent slots are zero. Local coordinates can
  extend outside the initial raster. Only the display clips to the image.
- B stores reference width and height, canonical raster width and height, tile side (128,
  256 or 512), raster algorithm 1, stroke tip and raster index keys. Recompute the canonical
  extent with the 4096 limit. The renderer reads the index independently of stroke history.

#### Storage work

1. Capture clicks, winding paths and rapid strokes from a mouse and pen. Use the existing sampler tests to compare lossless encodings.
2. Measure 128, 256 and 512 tiles in a disposable project. Count pixel, index and stroke bytes. Record hash time and row counts.
3. Specify the byte layout, limits and compatibility rules before writing project data. Replace the experimental vector in `mask_model.hpp`.
4. Add proposed `edit/mask/brush_state.cpp`. Encode each body once. Link the previous tip. Reuse unchanged rows.
5. Round-trip the fixed source fields through `MaskSourceToJson` and its reader. Replace experimental serialization tests.
6. Add proposed `BrushStore::PutStroke` to the storage session. Accept the validated body, changed assets and parent state. Return a verified key.
7. Batch MaskAsset reads and writes. Validate existing rows on reuse. Check project upgrades and both cleanup paths.
   Trace checkpoints, retained commits, versions, redo, both change sides and journal-only references.

A short transaction stores immutable objects before it returns a root. Roll back failed writes. Abort cleanup on a bad live key.
- [x] `EventBatchesPreserveEndpoints` reproduces identical dabs. Record the format and actual input measurements.
- [x] `DocumentSizeIgnoresDabCount` checks 1 and 1000 strokes. `InvalidCountRejectsBeforeAllocation` checks oversized input.
- [x] `CleanupKeepsJournalOnlyBrushAndAiTiles` keeps shared data. `FailedLastTilePublishesNoRoot` leaves the parent readable.

#### B1 completion record (2026-12-24)

Implemented on the plan revision 151c146c1. The user confirmed that no projects need the
experimental Brush format. Removed its readers, writers, list commands and stroke-ID remapping.
No conversion runs. Transfer v7 rejects a project-local Brush. The product presets still disable it.

```text
Storage::OpenSession -> Brushes().PutStroke -> read selected parent and affected rows
  -> write changed rows, linked stroke, missing MaskAsset rows, raster index and state
  -> commit -> state key for AddMask or ReplaceMaskSource
ReadRaster -> verify state, raster index, rows and batched tiles -> selected coverage without replay
Failed write -> DuckORM transaction rollback -> exception, parent still readable
Clean close -> Version heads -> retained commits, root, checkpoint, PipelineParam and editor journals
  -> MaskReferences -> verify AI pixels and trace Brush objects -> delete unused rows atomically
Bad live key -> stop before deletion. Active editor -> retain redo and unpublished objects.
```

**Input.** Replayed the 65 press-to-release sequences (209 events, including clicks) in
[Balabit user12 session 0032069206](https://github.com/balabit/Mouse-Dynamics-Challenge/blob/master/test_files/user12/session_0032069206)
and 40 pen paths (3269 points) from the [Washington $1 XML logs](https://depts.washington.edu/acelab/proj/dollar/index.html)
([pen study](https://faculty.washington.edu/wobbrock/pubs/uist-07.01.pdf)).
Use Pressed, Drag and Released in file order, then s02 fast and medium pigtail and star XML in
lexical order. Preserve every point. Offset sequence i, starting at 0, by
`(300 + (317*i)%2200, 200 + (569*i)%1400)`. The test used recorded trajectories, without
a local pen, pressure, timing simulation or an interactive viewport.

| Source | Canonical dabs | Five floats | Parameter runs with float pairs | Runs with XOR deltas |
| --- | ---: | ---: | ---: | ---: |
| Mouse | 560 | 11200 | 5520 | 4407 |
| Pen | 4429 | 88580 | 36072 | 25812 |

Byte counts exclude common stroke headers. For the delta estimate, XOR each coordinate's
binary32 bits with its previous bits, initially zero per axis per stroke. Count unsigned
base-128 bytes. Keep the fixed float pairs in each run. The extra 11373 bytes over 105
releases allow direct indexing inside each run and exact length checks. The codec tests
round-trip changed parameters and signed zeros.

**Project cost.** Windows x64 MSVC Debug. Replay through BrushCanonicalSampler with radius 16,
strength 1 and hardness 0.5. For the measurement only, compute Paint on a 4096 by 2731
R8 array with BrushDabCoverage, round to R8 and keep the maximum. Pad edge tiles with zero.
Write changed slots through PutStroke to a fresh, checkpointed project for each side.
All 105 releases changed pixels. Each run stored 105 stroke records (46401 bytes),
105 raster indexes and 105 states (6090 bytes). The table counts stored BLOB bytes,
the WAL before CHECKPOINT and the database growth after CHECKPOINT.

| Side | Changed slots / new assets | Raw bytes | zlib bytes | Column rows / bytes | Raster index bytes | Tile hash ms | Write ms | WAL bytes | Growth bytes |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 128 | 272 | 4456448 | 326052 | 166 / 28016 | 31310 | 7.809 | 1406 | 510832 | 1835008 |
| 256 | 172 | 11272192 | 443738 | 131 / 19346 | 16410 | 12.705 | 1713 | 596143 | 1310720 |
| 512 | 138 | 36175872 | 924670 | 120 / 13160 | 10670 | 21.612 | 1728 | 1062064 | 2097152 |

Hash time covers initial tile key generation. Write time includes session setup and verification.
The timed build checked that the parent stroke existed. The final build also verifies its bytes
before linking a new stroke. This additional check is outside the reported times.
These single-run totals describe this workload. They exclude rendering and journal publication.
Use 256 by default. It had the smallest checkpoint growth and needed 100 fewer assets than 128.
128 minimized pixel bytes, WAL bytes and write time. DuckDB page allocation affects these short runs.


**Verification.** Changes are based on d133de0f3 (format) and df43d7e6a (document).
Run from the repository root with the Windows environment below. Configuration, build and
discovery returned 0. The combined CTest run returned 8.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_BRUSH_MASK=ON
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$names = @(
  'BrushStoreTest',
  'MaskAssetStoreTest',
  'ProjectMaintenanceStorageTest',
  'PipelineMapperTest',
  'ProjectServiceTest',
  'PipelineDocumentCheckpointTest',
  'CommitGraphTest',
  'PipelineEditBatchTest',
  'BrushSourceFormatBoundaryTest',
  'BrushParameterizedSourceTest',
  'BrushSpatialIndexTest',
  'BrushCanonicalSamplerTest',
  'GpuDagModelGraphTest',
  'DocumentTransferTest',
  'MaskOverlayControlTest',
  'PipelineDocumentCopyCostTest'
)
$filter = '^(' + ($names -join '|') + ')\.'
cmd /c scripts\msvc_env.cmd --build build\debug --parallel 4 --target $names
ctest --test-dir build/debug -N -R $filter
ctest --test-dir build/debug -j 1 -R $filter --no-tests=error --output-on-failure
cmd /c scripts\msvc_env.cmd --preset win_debug
```

| Required check | Target | Result |
| --- | --- | --- |
| EventBatchesPreserveEndpoints, InvalidCountRejectsBeforeAllocation | BrushCanonicalSamplerTest | Passed |
| DocumentSizeIgnoresDabCount, FailedLastTilePublishesNoRoot | BrushStoreTest | Passed |
| CleanupKeepsJournalOnlyBrushAndAiTiles, ActiveEditorKeepsRedoUntilTheLeaseEnds | PipelineMapperTest | Passed |
| BrushProjectReopensWithVersionAndRetainedBranch, MissingLiveBrushStatePreventsDeletion | PipelineMapperTest | Passed |

All 79 tests in the eight B1 targets passed. The combined run discovered 552 tests,
passed 547, failed 5 and skipped none. Four checkpoint comparisons match
[#553](https://github.com/zidage/AltRaw/issues/553) (saturation and film print defaults).
One transfer assertion rejects the color wheel version field as described in
[#554](https://github.com/zidage/AltRaw/issues/554). No expected bytes changed.
The storage boundary and thread checks passed. Temporary logs and replay inputs used
`build/tmp/brush_mask/`. The tables above retain the results.

All changed production C++ files stay below 1000 lines. The cleanup tests now have their
own file. Three existing test files still exceed 1000 lines. The pipeline service tests
have 1558 lines, the commit graph tests 1540 and the transfer tests 1212.
No full suite, physical pen, viewport, release timing or disabled-build test ran.
The product preset remains unchanged. This step verifies storage and project reopen.
The later steps own Vulkan painting, editor publication, controls and transfer.

### B2. Render incremental strokes with shared Feather

1. Append new spans to the spatial index. Register proposed `brush_stamp.slang`. Send ordered dab ranges and bin coordinates to Vulkan.
2. Retain each sealed output for readback. Count dispatches, touched bins and transferred bytes. Compare split and single input batches.
3. Add proposed `AcquireBrushCoverage` to the workspace. Accept a stored root or a scoped draft. Return a submission-safe R8 read.
4. Generalize the regional bounds in `ai_mask_coverage_work.cpp` and `vulkan_ai_mask_coverage.cpp`.
   Use the same `ai_mask_coverage.slang` passes, R32F work texture and zero-adjustment path for both sources.
5. Check fractional sigma, real image edges and unchanged neighbors. Compare regional and full-domain execution on the same device.
   Preserve AI Expand before Feather. Test weak lines, tiny tips and narrow erased gaps. Select the default sigma with real strokes.
6. Update the graph compiler and content key. Use the existing reader for cold loads and the shared raster pass for rendering.
7. Check selected masks, groups, thumbnails, Interactive, detail and export. Apply range and opacity once.

New dabs update raw R8. The shared passes feed the photo and overlay. Discard failed drafts. Keep prior readers valid.
Report a missing tile or GPU error before replacing the displayed result.
- [x] `SplitBatchesKeepPaintEraseOrder` checks overlap. `WindingPathSkipsInterior` checks untouched bins.
- [x] `FeatherCrossesFourTileCorners` detects seams. `ZeroFeatherPreservesPartialCoverage` retains weak dabs.
- [x] `BothSourcesShareGaussianFeather` checks equal input. `FeatherEditWritesNoRawTiles` checks storage counts.
- [x] `BrushMinusAiUsesSelectedOperand` checks selection and grade output. `UnrelatedGradeDoesNotRehashSamples` counts zero sample reads.
- [x] Verify that image exit releases all Brush resources after readers finish.

**Additional checks for #1714.** Use the original 64 by 64 bins. Compute falloff in the same stamp as Paint or Erase.
Changing Hardness must add no bins, Gaussian passes, upload bytes or readbacks at the same diameter.
The stamp reads each intersecting dab once per texel in its bin. A wider transition adds no radius-dependent loop.
A larger diameter can still cover more bins. Separate this cost from the optional Gaussian operation on the whole mask.

- Check the first press, hard disk, soft Paint and complementary Erase across bin and tile boundaries.
  At 40% Hardness the transition widths for diameters 100, 500, 1000 and 1500 are 30, 150, 300 and 450 photo pixels.
- Compare warm coverage times for 0% and 100% Hardness on large tips. Record work counts separately.
- Resize between releases. Verify the original edge, saved samples, reopened pixels and full-resolution export.
  Keep the shared Gaussian tests for existing masks and the AI range.

#### B2 completion record (2026-12-24)

**Complete.** Implemented [#1700](https://github.com/zidage/AltRaw/issues/1700) on the storage changes at
478f77c86. Brush stays off in product presets. The workspace owns the active draft for one
image. The caller supplies only new samples. A render-only source uses a key derived from the
previous key, mode and new samples. Only a verified storage key belongs in history.

```text
BeginBrushDraft -> empty grid or ProjectMaskAssetReader -> BrushStore::ReadRaster
Append -> BrushSpatialIndex::Append -> ordered 64 x 64 bins -> brush_stamp_r8
Seal -> queued R8 downloads of touched slots -> queue wait -> BrushRelease::Tiles -> PutStroke
AcquireBrushCoverage -> scoped draft or resident raster -> raw read at zero sigma
  -> otherwise RecordEdgeInto -> shared Gaussian rows and columns
MaskEvaluate -> range, invert and opacity -> selected output and expression -> grade
  -> photo, grade thumbnail and export
Missing tile -> acquisition throws before installation
Failed stamp -> CancelCoverageWork -> discard draft -> prior reads remain valid
```

**Rendering.** Two private raw grids let a new stroke proceed while a previous reader holds
one grid. Only the changed bins need synchronization. Two filtered grids are allocated on
first use of Feather. If both grids are busy, Append returns false before consuming input.
The render owner can resubmit that span after a read ends. The stored cache identifies the
raw texture by row root, tile size and reference basis. The filtered key adds sigma.
Movement changes the sampling transform. The existing grade probe shows the selected
operand or combined result. The photo path needs no probe.

The edge planner expands each dirty bin by the half-kernel length minus one and merges
overlaps in horizontal strips. The horizontal pass reads the full input at the requested x
coordinates and computes the extra rows for the vertical pass. Only the real image edge
clamps samples. AI keeps its Expand pass before Feather. A change to sigma uses the full grid.

**Default Feather.** Keep sigma 0 in source texels. Replay the first mouse drag from the B1
Balabit session, relative to (650, 130), with radius 1 and strength 0.125. The 783 dabs
gave a peak of 32/255 at zero and 13/255 at sigma 2. The latter also softens a narrow
erased gap. The DNG export check used a saved Brush at sigma 1.5 and the default import
look. The unpainted side matches zero grade mix because the mask applies to the entire
grade, including the import curve. The painted side matches the full grade.

**Verification.** Windows x64 MSVC Debug, NVIDIA GeForce RTX 3080 Laptop GPU,
driver 32.0.16.1062, Vulkan 1.4.341. The Brush Vulkan fixture enabled validation.

| Check | Result |
| --- | --- |
| SplitBatchesKeepPaintEraseOrder | Three overlapping releases retained distinct bytes and matched a split first stroke. |
| WindingPathSkipsInterior | One dispatch touched 22 bins, leaving the empty center unchanged. |
| FeatherCrossesFourTileCorners | Regional output matched a full GPU pass at sigma 2.25, including a real corner and unchanged neighbors. |
| ZeroFeatherPreservesPartialCoverage | The subpixel tip survived. The edge slot downloaded 867 bytes before padding. |
| BothSourcesShareGaussianFeather | Identical R8 input gave identical output. AI Expand filled the narrow gap. |
| FeatherEditWritesNoRawTiles | No new raw dispatch, tile or readback byte. |
| ColdLoadAndWarmFeatherKeepTheStoredPixelsOnFailure | A warm erase on a 1024 by 512 raster uploaded 40 bytes and downloaded one 128 by 128 tile (16384 bytes). |
| DefaultFeatherKeepsAWeakMouseStrokeVisible | A real drag retained both endpoints and the measured peak at zero sigma. |
| BrushMinusAiUsesSelectedOperand | The probe showed Brush while the grade and thumbnail used the subtraction. |
| NewDabsChangeThePhotoWithoutASelectionProbe | The second dab changed the photo with no display dispatch. |
| UnrelatedGradeDoesNotRehashSamples | Exposure, translation and detail view read no new samples. |
| ImageExitReleasesDraftAfterLastRead, ReaderPressureLeavesTheNextSpanUnconsumed, FailedStampDiscardsOnlyTheDraft | Prior readers survived replacement and failure. Both grids expired after image exit and the final release. |

These 14 checks run in `BrushVulkanTest`. The grouped subtraction also verified
inversion and luminance range. `LibraryHistoryAndExportTest.ExportReadsOnlyTheSavedBrushCoverageForTheGrade`
used mfzoty.dng. On inspection, the stripe followed the left side of the image.
One 128 by 128 second-dab run took 634 microseconds for the raw update and 1194
microseconds for photo execution. Both wall times include submission and the device
wait. Photo timing excludes download. These Debug observations do not measure viewport latency.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_BRUSH_MASK=ON
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$names = @(
  "BrushVulkanTest"
  "BrushSpatialIndexTest"
  "BrushCanonicalSamplerTest"
  "VulkanMaskTest"
  "AiMaskCoverageTextureTest"
  "MaskCoverageTextureCacheTest"
  "MaskCoveragePresentationTest"
  "MaskThumbnailServiceTest"
  "LibraryHistoryAndExportTest"
  "BrushParameterizedSourceTest"
  "BrushStoreTest"
  "VulkanComputePipelineCacheTest"
  "GpuDagRawInputTest"
)
$adapter = 'altraw/src/ui/alcedo_main/CMakeFiles/AlbumBackendLib.dir/album_backend/editor_session_mask_asset_port.cpp.obj'
cmd /c scripts\msvc_env.cmd --build build\debug --parallel 4 --target $names $adapter
cmd /c scripts\msvc_env.cmd --build build\debug --parallel 4 --target BrushVulkanTest
$filter = '^(' + (($names | Where-Object { $_ -ne 'GpuDagRawInputTest' }) -join '|') +
  '|GpuDagRawInputTest\.(GpuDagGraphCompiler|GpuDagResultContentKey))\.'
ctest --test-dir build/debug -N -R $filter
ctest --test-dir build/debug -j 1 -R $filter --no-tests=error --output-on-failure
python scripts/check_storage_boundary.py
python scripts/check_std_jthread.py
cmd /c scripts\msvc_env.cmd --preset win_debug
```

All final commands returned 0. CTest discovered 217 tests. All 122 in the nine B2 targets
and 95 additional checks passed in 92.21 seconds total. None failed or skipped.
The first range test used a width below the validated minimum after float rounding.
The first export check assumed an unmasked import was equivalent to zero grade mix.
The corrected checks use a valid interval and an explicit zero mix control.
Temporary evidence in `build/tmp/brush_vulkan/` included brush.xml and verified.log.
This record retains the observations after cleanup.

All B2 criteria passed. The new Vulkan draft and its tests have separate files.
Only the existing Vulkan backend exceeds 1000 lines (1480). It owns regional image
copies and queued transfers. B3 owns publication and undo. B4 owns pointer controls.
No full suite, live viewport, pen, Release timing, disabled build or other platform ran.
The final configuration restored the default Brush switch to OFF.

### B3. Commit and undo each stroke

1. Extend `EditorMaskCreationController` with proposed `CommitBrushSource` for a grade, optional mask ID and verified source.
2. Use the existing typed batch path in `editor_history_mutation.cpp`. Verify roots before a head move or recovery.
3. Add proposed `BrushEditSession` under `app/`. Send ordered reference points through Begin, Append, Finish and Cancel on the editor owner.
4. Queue new ranges to the render worker. Seal each release independently. Write changed tiles outside the GUI thread.
5. Return results to `EditorSessionService` in release order. Queue Undo during a pending write. Measure journal and checkpoint bytes.
6. Interrupt publication after object commit, during journal append, after append and during checkpoint replacement. Reopen each project.

[Issue #1715](https://github.com/zidage/AltRaw/issues/1715) supersedes the original publication rule.
Each effective release selects a verified local root. Only Finish publishes the photo edit.
The B3 completion record below describes the earlier implementation.
Report dependent strokes that could not commit.
- [x] `ClickCreatesExactlyOneDab` and `EmptyEraseCreatesNoHistory` check input boundaries.
- [x] `TwoReleasesBeforeFirstWriteKeepTwoUndos` preserves order. `FailedParentCannotPublishChild` keeps the last valid head.
- [x] `EraseUndoRestoresOverlappingPaint` restores the prior root. `BranchAfterUndoSharesUntouchedRows` preserves the other version.
- [x] `CheckoutReadsOnlyChangedTilesWhenWarm` counts reads. Draw three strokes, undo three times and redo three times.

#### B3 completion record (2026-12-24)

**Complete.** Implemented [#1701](https://github.com/zidage/AltRaw/issues/1701) in d903cf316 on 205eb7c08.
The editor accepts full reference positions through `IEditorSessionBackend::SubmitBrushInput`.
The tool binds one image, grade, optional mask and project. The sampler runs on the session owner.
The render worker takes only new dabs. It seals each release before it changes the same pixels again.
The storage worker waits for that release before it opens a storage session. Up to three releases
can hold downloads. Further input waits in the editor queue until the owner drains those releases.
This bounds the number of downloads while keeping the caller of the desktop queue free.

```text
Open -> Begin / Append / Finish -> BrushCanonicalSampler -> Vulkan BrushDraft::Append
  -> Seal -> wait for readback -> BrushStore::PutStroke -> commit objects -> return state key
  -> owner Poll -> CommitBrushSource -> AddMask or ReplaceMaskSource -> verify tip and raster
  -> PublishPreparedEdit -> journal append -> head and selection -> render -> next write
Undo during a write -> drain released strokes -> verify target -> move head -> restore source
Open image -> check stored document and journal objects -> replay complete records
  -> verify selected document -> persist checkpoint -> clear covered journal
Cancel -> discard unfinished draft after earlier readbacks -> no history change
Failed write or journal append -> restore prior source and selection -> discard draft
  -> report failed operation and dependent count -> explicit Retry or DiscardFailed
Missing object -> refuse the change before publication -> keep the prior head and journal
```

The project reader reuses verified assets by key when it exclusively holds the last raster.
Another reader can retain an immutable raster during a checkout. That case loads a separate
raster. The read counter measures database tile reads. It excludes index reads and GPU uploads.
A journal frame ends with a newline. Recovery removes an unfinished final frame. Complete frames
still require a valid checksum. A prefix rewrite replaces the file only after the new file closes.

| Check | Observed result |
| --- | --- |
| ClickCreatesExactlyOneDab, EmptyEraseCreatesNoHistory | A click stored one dab. An empty erase and repeated paint added no edit. |
| TwoReleasesBeforeFirstWriteKeepTwoUndos | Two more releases arrived while the first write waited. Undo requested before publication and two more Undos restored the original document. Three Redos restored the separate results. |
| FailedParentCannotPublishChild | One failed write left two dependent strokes unpublished. Explicit retry published all three in order. |
| EraseUndoRestoresOverlappingPaint | Undo restored the original key and all raw bytes. |
| BranchAfterUndoSharesUntouchedRows | Both Versions reopened with distinct changed rows, a shared untouched row and the correct prior tip. |
| CheckoutReadsOnlyChangedTilesWhenWarm | One of two tiles changed. The same root needed zero additional tile reads. Undo and Redo each needed one. |
| Recovery and failure tests | Reopened the database after objects alone, a partial append, a complete append and a checkpoint commit before log cleanup. A failed rewrite preserved both records. A missing state prevented recovery and Undo. |

**Verification.** Windows x64 MSVC Debug with Brush enabled. Vulkan validation ran on an
NVIDIA GeForce RTX 3080 Laptop GPU. For the two-release recovery test, the first journal
frame took 1140 bytes and the second took 1193 bytes. The serialized checkpoint took
5218 bytes of JSON. These counts exclude database pages and filesystem overhead.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_BRUSH_MASK=ON
$names = @(
  'BrushSessionTest'
  'BrushHistoryTest'
  'EditorSessionHistoryPortTest'
  'PipelineHistoryApplierTest'
  'EditorComparisonServiceTest'
  'EditorMaskCoveragePreviewTest'
  'EditorHistoryMoveDuringInputTest'
  'BrushStoreTest'
  'BrushVulkanTest'
  'BrushCanonicalSamplerTest'
  'EditorMiniGitJournalRecoveryTest'
  'EditorMiniGitMaterializerTest'
  'EditorMiniGitJournalFoldTest'
)
cmd /c scripts\msvc_env.cmd --build build\debug --parallel 4 --target $names
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$filter = '^(' + ($names -join '|') + ')\.'
ctest --test-dir build/debug -N -R $filter
ctest --test-dir build/debug -j 1 -R $filter --no-tests=error --output-on-failure
python scripts/check_storage_boundary.py
python scripts/check_std_jthread.py
cmd /c scripts\msvc_env.cmd --preset win_debug
```

Configuration, build, discovery, source checks and preset restoration returned 0.
CTest returned 8. Of 322 discovered tests, 321 passed and none skipped in 102.23 seconds.
All 19 new tests passed. The seven planned targets passed 253 of 254 tests.
All 68 additional checks passed. The Paste assertion in
[`CheckoutAndPasteHashesAreUnchanged`](https://github.com/zidage/AltRaw/issues/555)
expected a different commit and chain. The same test on the unmodified base 205eb7c08
produced the same Paste head `c609b37491b4f7a2af7d146f7d0694c7` and chain
`6066b2afb0170a803d22c19dca59cfa2` as this branch. No expected values changed.
For that comparison, build only `EditorSessionHistoryPortTest` with the same options and run
`ctest --test-dir build/debug -j 1 -R '^EditorSessionHistoryPortTest\.EditorSessionHistoryPortTest\.CheckoutAndPasteHashesAreUnchanged$' --no-tests=error --output-on-failure`.

Temporary evidence used
`build/tmp/brush_history/`. The new session owns the sampler, workers, release order and retry
state. The existing session facade (4443 lines and 1672 header lines) routes input and results.
The existing mask controller (1416) owns provisional changes and selection. The history mutation
module (1123) checks the direction of typed changes. The UI test registration file (3816) links
the two tests to the same production adapters. New files stay below 350 lines.

The tests used the C++ editor owner, real Vulkan submissions and DuckDB files. They reproduced
interruption by truncating a frame and stopping at persistence boundaries. They do not establish
power-loss durability. No full suite, QML input, pen, Release timing, other platform or disabled
build ran. The product presets remain unchanged. B4 owns the viewport and controls.

### B4. Use the Brush on a photograph

1. Extend `EditorAdjustmentHeader.qml`, `EditorMasksContextPanel.qml`, the mask adapter and `shortcut_registration.cpp`.
2. Register proposed `EditorBrushPanel.qml` and resources in the UI CMake list. Use the current overlay mapping and update DESIGN.md.
3. Exercise crop, rotation, zoom, DPR changes, off-image reentry, locked grades, selection, tab order and narrow windows.
4. Paint a correction on an AI subject. Erase part of that correction. Check the selected mask and the final grade separately.

Selection activates the tool and the mapped outline. On focus loss cancel only unfinished input. Keep completed local strokes.
- [x] `TipChangesDoNotEditHistory` and `TemporaryEraseRestoresPaint` pass through the control owner.
- [x] Verify that three quick releases create three local steps. Keep the AI recipe intact when erasing.
- [ ] Verify mouse and pen delivery, focus, keyboard traversal and narrow windows on a desktop.

**Implementation and evidence for [#1702](https://github.com/zidage/AltRaw/issues/1702).**
The mask header opens the Brush on the selected grade through the existing locked-grade choice.
The first effective release creates a row. Selecting that row resumes the tool. The upper Range
section stays in place. Move changes placement. Feather, Opacity and Invert affect the selected
operand. Diameter, Hardness and Strength only affect new dabs.

The approved interaction replaces the proposed Alt mode swap. Hold Alt and drag left or right to
resize around the press. A movement of 86 logical pixels to the right doubles the diameter.
Hold Ctrl for temporary Erase. The action stays fixed through release. The filmstrip readout
keeps pinned samples and shows the available keys. The keyboard button and Ctrl+/ show the list.

```text
Arm or select -> map press into full reference pixels -> BeginSelected -> sampler
  -> new spans -> display worker -> Vulkan draft -> photo and selected coverage
  -> release worker -> seal -> store -> local step -> selected row -> settled photo
Move or Feather -> BeginMove -> Append -> Finish -> one local step, same raster
Leave photo -> stop adding points -> reenter -> restart spacing within this stroke
Escape, focus loss or mapping change -> cancel unfinished input -> restore local photo
Write failure -> remove the draft -> retain released strokes for Retry or Discard
```

Both workers read the same immutable spans. A display request can replace an earlier request.
The display worker follows the spans back to its last draw and appends the missing ones in order.
The frame holds the document that existed at submission. This prevents a queued first stroke from
adding a second row if the owner inserts the new row before the display worker starts.
Only the display device can resolve its temporary key. No draft key enters project storage.

The first press requests coverage of the draft relation. Publication moves this request to the
saved row. Leaving the node clears the tint from queued frames and returning selects the group
without reopening coverage. The active header toggles combined coverage. New masks recall the last
diameter, hardness and mask Feather. Each saved mask keeps its own Feather. The cursor uses
antialiased curves and a dashed outer feather guide.

**Verification.** Windows Debug with Brush enabled, Vulkan on the NVIDIA GeForce RTX 3080 Laptop GPU.
The enabled build included the desktop application. The targeted tests ran serially.
Discovery found 210 tests. CTest passed all 210 in 98.92 seconds with no skips.
The four planned targets passed 85 tests. The sampler, session, history, geometry, shortcuts,
coverage and Vulkan checks passed the other 125. The storage boundary and thread checks passed.

- `TipChangesDoNotEditHistory` and `TemporaryEraseRestoresPaint` check press-time mode, sizing
  and the next tip. The cursor test covers a rotated crop and 1, 1.5 and 2 display scales.
  A QML component test loads the panel at width 260, the cursor, the readout and the bindings.
- Three releases through the selected tool produce three reversible writes. Move and Feather
  undo independently and leave the raster key unchanged. Cancel leaves no empty row.
- A stored AI subject fixture uses a known R8 ellipse. The session changes implicit Add to
  Subtract, erases part of the correction and verifies the original recipe, pixels and stroke
  link. A Vulkan test reads the selected operand and the grade separately. The grade regains
  the erased center and still excludes the painted rim.
- The Interactive executor decoded `raw/street/_DSC0155.NEF` at FULL with a 1024-pixel preview
  edge. With tint off, both painting and erasing changed the photo by more than 0.001.
  Repeating a frame and cancelling the draft each stayed within 0.00001 of the expected frame.

**Windows Release verification after desktop feedback.** All 143 targeted tests passed in
26.06 seconds with Brush enabled. The Vulkan test read back the first dab before release and
checked the center, feather transition and exterior. Session and UI tests covered publication,
cancel, queued photo frames, node changes and remembered settings. Qt rendered the Paint and
Erase cursors separately for visual inspection. This run did not drive physical pointer input.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_BRUSH_MASK=ON
$names = 'BrushControlsTest BrushSessionTest BrushHistoryTest MaskOverlayControlTest EditorMaskRangeAdapterTest AnalyticMaskCreationTest ShortcutRegistryTest EditorMaskCoveragePreviewTest MaskEditGeometryTest BrushVulkanTest BrushCanonicalSamplerTest'.Split(' ')
cmd /c scripts\msvc_env.cmd --build build\debug --parallel 4 --target $names VulkanExportTest alcedo_main
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$filter = '^(' + ($names -join '|') + ')\.|^VulkanExportTest\.VulkanExportTest\.UnreleasedBrush'
ctest --test-dir build/debug -N -R $filter
ctest --test-dir build/debug -j 1 -R $filter --no-tests=error --output-on-failure
python scripts/check_storage_boundary.py
python scripts/check_std_jthread.py
cmd /c scripts\msvc_env.cmd --preset win_debug
```

**Size and remaining checks.** The source and resources added 1519 lines and removed 47.
Tests added 543 lines and removed 7. Counts exclude translations and documentation.
The unchanged preset restores the switch to OFF. The tests exercised control events,
component loading, the session owner and a real Vulkan renderer. Physical mouse and pen use,
native focus and tab traversal, the locked-grade dialog and visual layout at narrow window
sizes still need a desktop check. No full suite, disabled build, Release timing or other
platform ran. B5 retains the transfer, performance and enablement work.

#### Tip Hardness verification for #1714 (2026-12-24)

The control owner sends Hardness to the sampler at press. The display and release workers use the same samples.
The existing stamp computes the linear edge. The project format, saved R8 tiles and AI Feather range stay unchanged.
The shortcut registry retains the two preference keys for custom bindings.

`SoftTipsKeepTheSameRadialProfileAcrossSizesAndTileBoundaries` checked all four diameters in B2.
The normalized radial error stayed within 0.002. Erase on a full disk gave the complement of Paint.
`ResizingPreservesTheFirstSoftEdgeThroughReopenAndFullExport` used `raw/street/_DSC0155.NEF`.
It painted a 1500 px tip at 20%, then a 100 px hard tip. The first half of the raster stayed identical.
Both releases retained their hardness. The reopened raster matched every byte.
The maximum absolute difference between the two full-resolution Batch exports stayed below 0.00001.

`LargeSoftTipsUseTheSameBinsAndUploadsAsHardTips` ran on Windows Release with Vulkan validation enabled.
The device was an NVIDIA GeForce RTX 3080 Laptop GPU with driver 610.62.
Each case alternated Paint and Erase on a warm 4096 by 2731 raster with mask Feather at zero.
The test discarded four warmup samples and timed 31 updates from submission setup through the GPU wait.
The times exclude photo rendering, presentation and release to storage.

| Diameter (photo px) | Hardness | Transition (photo px) | Median (µs) | p95 (µs) |
| ---: | ---: | ---: | ---: | ---: |
| 1000 | 100% | 0 | 193 | 271 |
| 1000 | 0% | 500 | 187 | 265 |
| 1500 | 100% | 0 | 366 | 563 |
| 1500 | 0% | 750 | 303 | 446 |

At each diameter both tips used the same bins and upload bytes. Each update used one stamp and no Gaussian pass or readback.
Timings vary with device load. Use the work counts to detect extra processing.

The Release application built with Brush enabled. CTest passed all 91 selected tests in 29.37 seconds.
The QML check resolved Shift with brackets through the registry and activated each command.
It checked the dashed circle during Alt sizing and after cancel. Physical input remains part of B4 desktop verification.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_release -DALCEDO_ENABLE_BRUSH_MASK=ON -DALCEDO_BUILD_TESTS=ON
$env:PATH = "$PWD\build\release\vcpkg_installed\x64-windows\bin;$env:PATH"
$names = 'BrushVulkanTest BrushControlsTest ShortcutRegistryTest BrushHistoryTest BrushCanonicalSamplerTest BrushParameterizedSourceTest BrushSessionTest'.Split(' ')
foreach ($target in ($names + 'VulkanExportTest' + 'alcedo_main')) {
  cmd /c scripts\msvc_env.cmd --build build\release --parallel 4 --target $target
  if ($LASTEXITCODE) { throw "Build failed for $target" }
}
$filter = '^(' + ($names -join '|') + ')\.|^VulkanExportTest\.VulkanExportTest\.UnreleasedBrush'
ctest --test-dir build/release -j 1 -R $filter --no-tests=error --output-on-failure
```

#### Session history for [#1715](https://github.com/zidage/AltRaw/issues/1715) (2026-12-24)

**Implemented.** Brush and AI Mask share `MaskEditHistory`. Each session starts at its undo limit.
The cursor moves only after the tool restores the target state. A successful new step removes the redo branch.
AI Mask keeps its recipes and reuses coverage for edge changes. Brush keeps reversible edits with immutable raster keys.
This preserves the B3 incremental writes and lets the reader reopen the final raster directly.

```text
Create or select -> open local history -> preview dabs -> store changed tiles -> record verified root
Move or change a field -> finish input -> record one local edit -> refresh row and coverage
Undo or Redo -> drain released strokes -> apply local edit -> select restored mask or arm Brush
Finish or change target -> compare coverage roots and fields -> publish one batch or restore starting state
Cancel -> stop the painter -> apply inverse edit -> clear local history and coverage
Stroke write fails -> retain releases for Retry or Discard
Journal append fails -> keep working mask and local steps -> retry Finish
```

- [x] `LocalStepsBranchAndFinishAsOneReversiblePhotoEdit` checks coverage, branching and one photo edit.
- [x] `SavedMaskProtectsEarlierHistoryAndCombinesFieldsWithStrokes` checks the undo limit on a saved mask.
- [x] `MoveAndFeatherKeepTheRasterAndUndoIndependently` checks cancelled input, local steps and global Redo.
- [x] `EqualCoverageAtFinishLeavesNoEmptyRowOrNewTip` compares coverage after painting and erasing.
- [x] `JournalFailureKeepsLocalUndoAndRetryCommitsOnlyOnce` checks recovery after a failed save.
- [x] `NodeChangeFinishesOnceAndAbandonsLocalRedo` checks the selected result at a node change.
- [x] `SwitchingPhotosFinishesPendingPaintAndLeavesTheNextPhotoClean` checks publication on the original photo.
- [x] `ErasingASubtractionKeepsTheSubjectItsRasterAndTheEarlierPaint` checks the AI subject and restored expression.
- [x] `ResizingPreservesTheFirstSoftEdgeThroughReopenAndFullExport` checks the saved raster and full RAW export.

Windows Release built the application and 11 test targets with Brush enabled.
CTest passed all 203 selected tests in 49.39 seconds. The QML tests checked panel state.
Physical mouse, pen and keyboard input, other platforms, the disabled build and the full suite were not run.
The change adds 612 lines to the application and its UI files and 312 lines to tests.
It removes 88 lines from the application and 20 lines from tests.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_release -DALCEDO_ENABLE_BRUSH_MASK=ON -DALCEDO_BUILD_TESTS=ON
$env:PATH = "$PWD\build\release\vcpkg_installed\x64-windows\bin;$env:PATH"
$names = 'BrushSessionTest BrushControlsTest EditorHistoryMoveDuringInputTest AnalyticMaskCreationTest AiMaskEditSessionTest PipelineEditBatchTest BrushHistoryTest BrushStoreTest PipelineHistoryApplierTest EditorMaskRangeAdapterTest ShortcutRegistryTest'.Split(' ')
cmd /c scripts\msvc_env.cmd --build build\release --parallel 4 --target $names alcedo_main
$filter = '^(' + ($names -join '|') + ')\.'
ctest --test-dir build/release -j 1 -R $filter --no-tests=error --output-on-failure
```

### B5. Transfer and qualify the complete tool

1. Keep copied parameters in the open project. Clear the dialog source, clipboard and automation
   package IDs when the project closes or changes. A failed switch keeps the current project.
2. For paste between photos, verify the stored references. Remap mask IDs and expression leaves.
   Share immutable Brush states. Check mixed AI expressions and different aspect ratios.
   Pack and reopen the same project. Keep Brush references out of portable preset files.
3. Run maintenance with shared versions and an unreachable branch. Verify disabled builds reject unsupported sources.
4. Inspect installation contents. Test one and five masks with 1, 100 and 1000 strokes on real RAW files. Run 1000 Undo and Redo transitions.
5. Record p50, p95 and maximum latency from input to cursor, coverage and photo. Measure release to journal and next input separately.
6. Report memory, changed bytes, cold load and warm checkout. Repeat on Windows and Linux Vulkan and macOS MoltenVK.
7. Compare the same small stroke on the same RAW, viewport and device at each history depth.
   Record dispatches, upload bytes, readback bytes, physical project growth, GPU memory and first frame after reopening.
   Check that zoom, selection and panel resize read no stroke bodies. Check resource release on image change.
8. Enable Brush in the CMake option and all presets. Keep an explicit OFF setting for compatibility tests.
   The maintainer approved enablement without waiting for Linux GPU or physical input checks.

The pasted photo renders and exports after reopening its project. The clipboard starts empty.
Reject missing references before changing the destination.
- [x] `PasteSharesCoverageAcrossPhotosAndSurvivesProjectReopen` renders after reopen. `MissingTileLeavesDestinationUnchanged` preserves the destination head.
- [x] `ReopenUsesNoStrokeReplay` checks cold input counts. Confirm that ordinary update work does not grow with previous dab count.

#### B5 verification record, 2026-12-24

**Status.** Enabled by default. Work on top of `7fc7c45bd` for [#1703](https://github.com/zidage/AltRaw/issues/1703).
All 12 configure presets enable the editor controls, shortcuts and Vulkan Brush kernel.
Saving a project with Brush objects writes project version 0.18.0. Other projects keep 0.17.0.

**Project lifetime.** Copied adjustment values belong to the open project. The controller listens
to `ProjectModule::ProjectChanged`. On close or successful replacement it drops the copied values,
summary, source title and version. It also clears the dialog's graph, root document, selection and
rows. This stops a later confirmation from restoring the old values. The editor receives the change
in Paste availability. The automation registry clears its package map on the same signal and keeps
the ID counter so old IDs stay invalid. Changing photos leaves the clipboard available.

**Paste.** The transfer builder copies the selected parameter values and immutable Brush state keys.
The live editor and background worker pass the current project to `DocumentTransferPlanner::Plan`.
The pipeline service asks the storage session to check references without cleanup. It verifies
stroke links, indexes and tiles before a version or journal write. The planner assigns new mask IDs
and updates the expression leaves. Both photos share the same immutable state until an edit creates
a new state. Copy writes no additional Brush objects. The database and file formats stay unchanged.

**Placement.** Store the source reference dimensions and translation unchanged. The renderer uses
normalized positions. Move and Paint convert the two destination axes back to the saved basis before
editing. A dab stores one radius. Multiplication by the geometric mean of the two scale factors preserves
area. A change of aspect ratio can stretch the displayed footprint.

**Failures.** Implicit Add omits AI masks. Explicit expressions that depend on them fail during
capture. A missing project, stroke, index or tile prevents paste. Portable import and export reject
project-local Brush sources. The preset reader keeps its existing size limits.

**Checks.** `PasteSharesCoverageAcrossPhotosAndSurvivesProjectReopen` paints a 1500 px diameter
stroke at 20% hardness and a smaller hard stroke. It pastes to another photo in the project, packs
the project, opens the extracted copy and exports at full size. It checks separate mask IDs, the
same state and tip, and the rendered result on the same device. `MissingTileLeavesDestinationUnchanged`
removes a stored tile after a renderer read. The destination head, version and commit count must stay
unchanged. `ReopenUsesNoStrokeReplay` removes a previous stroke body. A raster read still succeeds
and a full reference check fails. Maintenance must preserve shared tiles and remove abandoned data.
`ClosingProjectClearsCopyAndPreparedSourceBeforeReopen` checks the dialog and both Paste paths.
`CopyIdsExpireWhenTheProjectChanges` checks the automation ID after a second project makes a copy.

**Measurement method.** Each Release case uses `raw/street/_DSC0155.NEF`, a 640 × 480 editor
presentation and full resolution Batch export. The scheduler test port acknowledges frames.
Times are in microseconds as p50 / p95 / maximum. Storage figures are bytes. Begin measures submission.
Finish + flush waits for the stroke write. Close measures one completed edit per mask, including the
photo journal update. Local history traverses every stroke of the first mask in both directions.
At 1000 strokes per mask, photo history alternates 1000 undo and redo pairs over the last session
and checks the head each time. These are command timings. They do not measure physical input or
screen presentation.

Open growth sums project files relative to the saved empty project before the photo history loop.
Closed growth includes save, database close and any photo history transitions. Reopen ends at
materialization of the current document. Reopen through export also includes decoding the RAW and
returning full size pixels to the host. Each case warms a draft from the reopened state and alternates
31 single dabs at (144, 144) with radius 5. Stamp + wait includes the device wait. The test checks one
bin and one dispatch per dab and one 65536-byte readback at seal.

**Windows Release.** NVIDIA GeForce RTX 3080 Laptop GPU, driver 610.62, Vulkan. A Debug build
also ran on this machine. The measurements predate the change to clipboard lifetime. The cost probes are unchanged.
Each probe uploaded 40 bytes per dab. The device allocator reported 34603008 live bytes at the end
of every probe. These counters cover the workspace and exclude other processes and the display.

| Masks | Strokes each | Begin | Finish + flush | Close | Stamp + wait |
| --- | --- | --- | --- | --- | --- |
| 1 | 1 | 12/12/12 | 31954/31954/31954 | 6312/6312/6312 | 253/619/3020 |
| 1 | 100 | 16/27/41 | 17912/24668/42986 | 11285/11285/11285 | 271/439/1872 |
| 1 | 1000 | 17/30/266 | 19511/27069/42919 | 15066/15066/15066 | 224/546/1549 |
| 5 | 1 | 267/565/565 | 29415/42365/42365 | 9809/12784/12784 | 231/400/437 |
| 5 | 100 | 261/734/1371 | 18303/25832/38324 | 11581/14518/14518 | 497/746/1528 |
| 5 | 1000 | 272/737/1267 | 20494/29952/123907 | 17609/27531/27531 | 616/1049/1775 |

| Masks | Strokes each | Local undo | Local redo | Photo undo | Photo redo |
| --- | --- | --- | --- | --- | --- |
| 1 | 1 | 589/589/589 | 465/465/465 | — | — |
| 1 | 100 | 528/782/834 | 438/717/995 | — | — |
| 1 | 1000 | 629/890/1212 | 583/880/1320 | 2982/4808/6832 | 7734/11416/16172 |
| 5 | 1 | 658/658/658 | 490/490/490 | — | — |
| 5 | 100 | 484/841/1005 | 499/743/994 | — | — |
| 5 | 1000 | 434/735/988 | 410/653/1465 | 5391/7285/22537 | 15278/21609/28368 |

| Masks | Strokes each | Open growth | Journal | Closed growth | Reopen | Reopen through export |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 1 | 2060 | 1140 | 5730964 | 137041 | 1078324 |
| 1 | 100 | 190746 | 1140 | 5730966 | 121855 | 1202357 |
| 1 | 1000 | 5086262 | 1140 | 11604743 | 219118 | 1359946 |
| 5 | 1 | 10542 | 5956 | 5735781 | 166303 | 1208104 |
| 5 | 100 | 903701 | 5956 | 5997927 | 206010 | 1419737 |
| 5 | 1000 | 30892177 | 5956 | 49422308 | 318028 | 1752107 |

**macOS Release.** Apple M4, macOS 27.0.1, MoltenVK 1.4.2, Vulkan 1.4.357.
The original session target lacked the Vulkan allocator headers ([#1718](https://github.com/zidage/AltRaw/issues/1718)).
Linking it to `EditRuntimeVulkan` supplies the headers. Apple Clang also requires the test helper
definition before the first call that uses its deduced return type.

After the clipboard change, all 49 discovered checks passed in 57.63 s on the M4. These include
12 Brush transfer cases, 11 store cases, 21 dialog and controller cases, and 5 automation cases.
The build and CTest returned 0. Each probe uploaded 40 bytes per dab and used 34603008 live bytes.

In a separate 640 × 480 session test, each of 31 edits made two strokes without an intervening flush.
The first release through acceptance of the second press took 944/1751/1914 µs. The last release
through Close took 7044/11188/14614 µs. Each pair added two stored strokes, one photo commit and
one increase in journal length. These intervals exclude OS input and display latency.

| Masks | Strokes each | Begin | Finish + flush | Close | Stamp + wait |
| --- | --- | --- | --- | --- | --- |
| 1 | 1 | 9/9/9 | 14659/14659/14659 | 1303/1303/1303 | 266/585/762 |
| 1 | 100 | 2/3/8 | 2972/4658/13849 | 1627/1627/1627 | 294/1821/3730 |
| 1 | 1000 | 1/2/8 | 3145/4818/18630 | 2648/2648/2648 | 298/1928/3070 |
| 5 | 1 | 63/120/120 | 5482/11240/11240 | 1147/1239/1239 | 262/698/2481 |
| 5 | 100 | 63/122/153 | 3023/4780/12728 | 1527/1782/1782 | 276/1925/2271 |
| 5 | 1000 | 63/126/301 | 3365/5659/20968 | 2661/3979/3979 | 390/4668/5051 |

| Masks | Strokes each | Local undo | Local redo | Photo undo | Photo redo |
| --- | --- | --- | --- | --- | --- |
| 1 | 1 | 199/199/199 | 123/123/123 | — | — |
| 1 | 100 | 95/101/195 | 95/102/503 | — | — |
| 1 | 1000 | 94/100/198 | 92/99/124 | 360/377/542 | 871/903/1144 |
| 5 | 1 | 176/176/176 | 110/110/110 | — | — |
| 5 | 100 | 93/97/191 | 95/99/106 | — | — |
| 5 | 1000 | 95/100/196 | 93/99/122 | 606/627/1124 | 2175/2240/2645 |

| Masks | Strokes each | Open growth | Journal | Closed growth | Reopen | Reopen through export |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 1 | 2060 | 1140 | 5730961 | 26662 | 561128 |
| 1 | 100 | 190746 | 1140 | 5730963 | 27311 | 631898 |
| 1 | 1000 | 5086262 | 1140 | 11604740 | 35593 | 590596 |
| 5 | 1 | 10542 | 5956 | 5735778 | 30447 | 715038 |
| 5 | 100 | 903708 | 5956 | 6260068 | 35866 | 577254 |
| 5 | 1000 | 30892490 | 5956 | 48898017 | 69281 | 812430 |

**Earlier Windows verification commands.** Use the original five target groups plus
`AdjustmentTransferServiceMiniGitTest`, `AdjustmentTransferCatalogTest`, `PresetFileTest` and
`PresetPreviewImageTest` for the Windows Debug run. On Windows both builds also include
`alcedo_main`, `alcedo_cli`, `alcedo_gpu_check` and `alcedo_update_installer`. The Release
measurement used `win_release` with Brush enabled and
`ctest --test-dir build/release -j 1 -R '^BrushTransferTest\.' -V --no-tests=error`.
The earlier disabled runs used DocumentTransferTest, AdjustmentTransferServiceTest, ProjectMaintenanceApplyTest
and PresetFileTest.

On the Mac, configure the local DuckDB headers, library and extensions for 1.5.6. Set
`TEST_RES_DIR` to the directory containing the same RAW file and the CI RAW sample folder.

```sh
cmake --preset macos_release -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_BRUSH_MASK=ON
cmake --build --preset macos_release --parallel 4 --target BrushTransferTest BrushStoreTest \
  AdjustmentTransferControllerTest AdjustmentTransferDialogModelTest AutomationAdjustmentCommandsTest
filter='^(BrushTransferTest|BrushStoreTest|AdjustmentTransferControllerTest|AdjustmentTransferDialogModelTest|AutomationAdjustmentCommandsTest)\.'
ctest --test-dir build/macos-release -N -R "$filter"
ctest --test-dir build/macos-release -j 1 -V --no-tests=error -R "$filter"
```

**Earlier macOS checks at `d48c79a54`.** Of 128 enabled checks, 127 passed. Only the
version-field assertion in [#554](https://github.com/zidage/AltRaw/issues/554) failed.
The 16 maintenance tests passed with the matching DuckDB 1.5.6 extensions.

**Earlier macOS run with Brush disabled.** The application and four test targets built. 89 of 91 checks
passed, including `DisabledBuildRejectsBrushSourcesAndPackagedObjects`. Both failures reproduced
on the unmodified parent `7fc7c45bd`. In addition to #554, the preset reader rejects a Windows drive
path on macOS with the wrong error category ([#1719](https://github.com/zidage/AltRaw/issues/1719)).
The parent comparison selected the two failing tests by name and returned CTest exit code 8.

**Earlier Linux storage run.** On Ubuntu 22.04 in WSL, configure `linux_release` with tests and Brush enabled,
then run `cmake --build --preset linux_release --parallel 2 --target BrushStoreTest` and
`ctest --test-dir build/linux-release -j 1 -R '^BrushStoreTest\.' --no-tests=error --output-on-failure`.
All 11 discovered cases passed in 29.85 s. The build and CTest returned 0. No GPU timings are
attributed to this run.

**Earlier Windows verification (`d48c79a54`).** The Debug build with Brush enabled discovered 681 tests.
678 passed, including all 12 BrushTransferTest cases. Two failed and one skipped. The Release
build with Brush disabled discovered 93 tests. 91 passed, one failed and one skipped. Both runs
reproduced [#554](https://github.com/zidage/AltRaw/issues/554). The enabled history run also
reproduced the Paste head and chain of [#555](https://github.com/zidage/AltRaw/issues/555).
The account cannot create a symlink, so `SymbolicLinkPresetIsRefused` skipped on Windows.
The Mac ran that check. The Windows junction check passed. The earlier enabled Release run
passed all 10 then-registered transfer checks in 208.52 s.

Both Windows installs required the separate `gmock` and `gmock_main` targets. For each configuration
build them with the MSVC wrapper and `--parallel 4`, then run
`cmd /c scripts\msvc_env.cmd --install build\debug --prefix <enabled-directory>` or
`cmd /c scripts\msvc_env.cmd --install build\release --prefix <disabled-directory>`.
All 145 enabled and 143 disabled files in the installed Vulkan checksum lists matched their SHA-256
digests. Only the enabled directory and its list contained `brush_stamp_r8.spv` and
`brush_stamp.kernels`. Reconfiguration with `cmd /c scripts\msvc_env.cmd --preset win_debug`
restored the previous default. Both Windows caches had Brush off at that time.

**Earlier result codes and scope.** The earlier builds, discovery, Windows installs, the storage boundary check,
the thread check and preset restoration returned 0. Both combined CTest runs on each of Windows
and macOS returned 8 for the failures above. No other tests failed and no other checks skipped.
Temporary logs were in `build/tmp/brush_mask/transfer1703`. The tables here retain the measurements.
The earlier patch added 1346 and removed 324 lines across 44 files. The existing session
service (4759 lines) routes Move to the mask creation controller (1450 lines). The existing
document transfer tests (1227 lines) cover reader rejection with Brush disabled. The UI test
build definition (3840 lines) registers the new target. Shared session setup, transfer cases
and timing probes are separate from these existing owners.

**Windows after the clipboard change.** The enabled Debug and disabled Release applications built
and installed successfully. All 145 enabled and 143 disabled Vulkan checksums matched. Only the
enabled install contained the Brush module and inventory. The two new project-lifetime tests passed
in both configurations. On Debug, 314 of 317 selected cases passed. The same #554 and #555
assertions failed. One symlink check skipped because the account lacks permission. Discovery found
323 cases before excluding the six depth probes that ran on the M4. On Release, 59 of 60 selected
cases passed. Only #554 failed. Both CTest commands returned 8. The builds, installs, storage access,
thread and license header checks returned 0. No full suite or physical viewport check ran.

Use the MSVC commands below with these Debug and Release target groups. Build `alcedo_main` too.
Run the Debug filter with `-E 'BrushTransferTest\.History/'` to reproduce this selection.
The temporary logs were in `build/tmp/brush_mask/project_clipboard`. The project-local implementation and tests
add 966 lines and remove 275 in 31 files relative to `7fc7c45bd`.

```powershell
$targetsByPhase['DebugCopy'] = 'BrushTransferTest BrushSessionTest BrushStoreTest AdjustmentTransferControllerTest AdjustmentTransferDialogModelTest AutomationAdjustmentCommandsTest DocumentTransferTest AdjustmentTransferServiceTest AdjustmentTransferServiceMiniGitTest PresetFileTest PresetPreviewImageTest AdjustmentTransferCatalogTest EditorSessionHistoryPortTest'
$targetsByPhase['ReleaseCopy'] = 'AdjustmentTransferControllerTest AutomationAdjustmentCommandsTest DocumentTransferTest AdjustmentTransferServiceTest'
```

**Default builds after `eacc415c6`.** The Windows Debug and Release presets and the macOS
Release preset set `ALCEDO_ENABLE_BRUSH_MASK:BOOL=ON` without a command line override.
Windows Debug on the RTX 3080 Laptop discovered and passed all 139 selected tests in 503.46 s.
The run included the six history depths, the Vulkan renderer, controls, overlay, storage,
recovery, paste and project changes. No test failed or skipped. The full suite did not run.
Use the function below with this selection.

```powershell
$targetsByPhase['DefaultBrush'] = 'BrushControlsTest BrushStoreTest BrushVulkanTest BrushSessionTest BrushHistoryTest BrushTransferTest BrushSourceFormatBoundaryTest BrushParameterizedSourceTest BrushCanonicalSamplerTest BrushSpatialIndexTest MaskOverlayControlTest AdjustmentTransferControllerTest AutomationAdjustmentCommandsTest'
Test-BrushPhase DefaultBrush
```

Windows and macOS Release built the application, CLI, GPU check and update installer.
The first Windows install included development headers. The install check rejected that directory.
Installing the product component into a clean directory passed the check, including 55 film entries.
The macOS install verified bundle dependencies. On the RTX 3080 Laptop and Apple M4, the installed
GPU check used the packaged Vulkan directory, loaded 115 kernels and passed startup. All 145
SHA-256 entries matched on each platform, including `brush_stamp_r8.spv` and `brush_stamp.kernels`.
Both builds, the product checks and CTest returned 0. Temporary files were under
`build/tmp/brush_mask/enable_default`.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_release
cmd /c scripts\msvc_env.cmd --build build\release --parallel 4 --target alcedo_main alcedo_cli alcedo_gpu_check alcedo_update_installer
$prefix = "$PWD\build\tmp\brush_mask\enable_default\product"
cmd /c scripts\msvc_env.cmd --install build\release --component Unspecified --prefix "$prefix"
pwsh -NoProfile -File scripts/verify_windows_install_tree.ps1 -InstallDir "$prefix" -RequireFilmPrintResources
```

On the M4 use the local dependency paths from the macOS run above with the default Brush setting.

```sh
cmake --preset macos_release
cmake --build --preset macos_release --parallel 4 --target alcedo_main alcedo_cli alcedo_gpu_check alcedo_update_installer
prefix="$PWD/build/tmp/brush_mask/enable_default/install"
cmake --install build/macos-release --prefix "$prefix"
"$prefix/AlcedoStudio.app/Contents/MacOS/alcedo-gpu-check" --vulkan
```

**Coverage limits.** The maintainer deferred Linux GPU and physical input checks on 2026-12-24.
The two WSL hardware adapters expose Vulkan 1.2.354 through Dozen. The application requires Vulkan 1.3.
No physical mouse or pen run measured input to cursor, coverage or photo display, or release to
next input. The tests did not measure the first displayed frame after reopen, read counts during
zoom, selection and panel resize, or resource release on image change.

## Verification commands for implementation

Follow the current MSVC skill before building. Use the phase name as the argument to the function below.
Register proposed targets BrushStoreTest, BrushHistoryTest, BrushVulkanTest,
BrushSessionTest, BrushControlsTest and BrushTransferTest in the corresponding test CMake files.
Use the displayed test prefixes. Check discovery for every target before recording a result.

```powershell
Set-Location D:\Projects\pu-erh_lab
cmd /c scripts\msvc_env.cmd --preset win_debug
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$targetsByPhase = @{
  B1 = 'BrushCanonicalSamplerTest BrushSpatialIndexTest BrushSourceFormatBoundaryTest BrushParameterizedSourceTest PipelineEditBatchTest BrushStoreTest MaskAssetStoreTest ProjectMaintenanceStorageTest'
  B2 = 'BrushVulkanTest BrushSpatialIndexTest BrushCanonicalSamplerTest VulkanMaskTest AiMaskCoverageTextureTest MaskCoverageTextureCacheTest MaskCoveragePresentationTest MaskThumbnailServiceTest LibraryHistoryAndExportTest'
  B3 = 'BrushHistoryTest EditorSessionHistoryPortTest PipelineHistoryApplierTest EditorComparisonServiceTest BrushSessionTest EditorMaskCoveragePreviewTest EditorHistoryMoveDuringInputTest'
  B4 = 'BrushControlsTest MaskOverlayControlTest EditorMaskRangeAdapterTest AnalyticMaskCreationTest'
  B5 = 'BrushTransferTest DocumentTransferTest AdjustmentTransferServiceTest ProjectMaintenanceApplyTest AdjustmentTransferControllerTest AdjustmentTransferDialogModelTest AutomationAdjustmentCommandsTest'
}
function Test-BrushPhase([string]$Phase) {
  $names = $targetsByPhase[$Phase].Split(' ')
  $filter = '^(' + ($names -join '|') + ')\.'
  cmd /c scripts\msvc_env.cmd --build build\debug --parallel 4 --target $names
  if ($LASTEXITCODE) { throw "Build failed for $Phase" }
  ctest --test-dir build/debug -N -R $filter
  if ($LASTEXITCODE) { throw "Discovery failed for $Phase" }
  ctest --test-dir build/debug -j 1 -R $filter --no-tests=error --output-on-failure
  if ($LASTEXITCODE) { throw "Test failed for $Phase" }
}
# Example for B1
Test-BrushPhase B1
# Build the application at B4 and B5
cmd /c scripts\msvc_env.cmd --build build\debug --parallel 4 --target alcedo_main
```

For B5 run the five target groups in order with the function. For the disabled build, configure
with `-DALCEDO_ENABLE_BRUSH_MASK=OFF` and repeat the application build and applicable non-Brush tests.
Run the preset again without the override to restore Brush. Use win_release for latency. Record the actual device, driver and build.
Use the platform commands in [build and test](../../../dev/build_and_test.md) for the other systems.
Use targeted tests only. For Vulkan check sizes, finite values, range and invariants. Use no stored pixel fixtures or other backend.
Verify input on a real viewport. Keep evidence under `build/tmp/brush_mask/` during each run.

### Completion records

For each row record revision, date, changed owners, behavior, success and failure paths, commands and exit codes.
Record discovered, passed, failed, skipped and unavailable checks separately. Include manual observations, performance, evidence path and remaining issues.

| Phase | Implementation record | Verification record |
| --- | --- | --- |
| B1 | [Immutable strokes and shared tiles](#b1-completion-record-2026-12-24) | 79 of 79 planned tests passed. See the record for caller results. |
| B2 | [Vulkan painting and shared Feather](#b2-completion-record-2026-12-24) | All 122 planned tests and 95 related checks passed. |
| B3 | [Stroke history and recovery](#b3-completion-record-2026-12-24) | 19 new checks passed. 321 of 322 passed overall. See #555. |
| B4 | | |
| B5 | [Project clipboard and costs](#b5-verification-record-2026-12-24) | Enabled by default. See the device results and coverage limits. |

## Reproduce the storage experiment

Run the following with Python and NumPy. The research run used NumPy 2.4.4. Run this in memory from the repository root.
For each size the output gives changed slots, raw bytes in those slots and compressed nonempty bytes.
The 4096 entry covers the whole image. The array copy detects changes for this experiment only.

```python
import math
import zlib

import numpy as np


def measure(case, radius, length, hard):
    width, height = 4096, 2731
    image = np.zeros((height, width), np.uint8)
    totals = {side: [0, 0, 0] for side in (128, 256, 512, 4096)}
    saved = 0
    for index in range(60):
        erase = index % 4 == 3
        path = index - int(erase)
        if case == "diagonal":
            x0, y0, dx, dy = 200, 160 + path * 5, 3400, 2110
        else:
            x0 = 200 + (path * 317) % (width - 400 - length)
            y0 = 210 + (path * 569) % (height - 500)
            dx, dy = length, 60
        steps = math.ceil(math.hypot(dx, dy) * 4 / radius)
        before = image.copy()
        for fraction in np.linspace(0, 1, steps + 1):
            x = x0 + fraction * dx
            y = y0 + fraction * dy
            x1, x2 = int(x - radius), int(x + radius) + 1
            y1, y2 = int(y - radius), int(y + radius) + 1
            yy, xx = np.ogrid[y1:y2, x1:x2]
            distance = np.hypot(xx + 0.5 - x, yy + 0.5 - y)
            value = distance <= radius if hard else np.clip(2 - 2 * distance / radius, 0, 1)
            dab = (255 * value + 0.5).astype(np.uint8)
            area = image[y1:y2, x1:x2]
            if erase:
                np.minimum(area, 255 - dab, out=area)
            else:
                np.maximum(area, dab, out=area)
        if np.array_equal(before, image):
            continue
        saved += 1
        for side, counts in totals.items():
            left = (x0 - radius) // side * side
            top = (y0 - radius) // side * side
            for y in range(top, y0 + dy + radius + 1, side):
                for x in range(left, x0 + dx + radius + 1, side):
                    tile = image[y:y + side, x:x + side]
                    if np.array_equal(before[y:y + side, x:x + side], tile):
                        continue
                    counts[0] += 1
                    counts[1] += tile.size
                    if tile.any():
                        counts[2] += len(zlib.compress(tile.tobytes()))
    return saved, totals


for hard in (True, False):
    for case, radius, length in (("detail", 16, 180), ("broad", 120, 1400), ("diagonal", 32, 4060)):
        print(hard, case, measure(case, radius, length, hard))
```
