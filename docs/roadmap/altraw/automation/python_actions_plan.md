<!-- SPDX-License-Identifier: Apache-2.0 -->

# AltRaw 0.4.0 Python SDK, extension host and two official extensions

2027-01-02 | PA1 through PA5 complete, PA6 planned | [Feature #1781](https://github.com/zidage/AltRaw/issues/1781)
| [Roadmap](../../README.md)

Track all work in #1781. The maintainer requested the merge of #1783 after PA5.

| PR | Scope | Issue handling |
| --- | --- | --- |
| [#1782](https://github.com/zidage/AltRaw/pull/1782) on `feature/python-actions`, above [#1780](https://github.com/zidage/AltRaw/pull/1780) for #1779 | PA1 through PA4c. Deliver the SDK, extension host and extensible UI. | Reference #1781. Keep it open after merge. |
| [#1783](https://github.com/zidage/AltRaw/pull/1783) on `feature/portrait-actions`, above #1782 | PA5 Portrait Retouch | Keep #1781 open. |
| PA6 after #1783 | EdgePrint, packaging and release checks | Include `Closes #1781` when PA6 is complete. |

Start PA6 from main after #1783 merges.
Keep test packages out of the product. Add each real package to the build list with its implementation.
The original audit used `fd0c27067`. The PA4 revision uses `4f47421cf`.
Read AGENTS.md, the applicable skills and the current development guides again before implementation.

## Release decision

A photographer can start Dodge and Burn with one click, use a local smoothing brush, or apply five skin adjustments.
The normal export panel can add an EdgePrint border to the developed photo.
An external Python user can control the same application and obtain rendered pixels.
The host must also accept a new package that uses existing controls and commands without changes to the UI shell.
Prove this in PA4 with a test package. Use the same registration path for both official packages.

- Ship two trusted extensions with the application. Accept no user packages, scripts or project entry points.
  External Python clients use the public local API. They cannot install code in the host.
- Use only `read` and `write`. One writer controls each application instance, including headless instances.
  Export owns write access for the whole job. It releases editor GPU resources and restores them before handover.
- Keep the current history of each command. On failure stop at the first error and retain completed edits.
  Do not add transactions, rollback across commands, groups, an action recorder or a new project format.
- Leave third-party loading and its trust model to 0.4.1. Exclude external QML, JavaScript, HTML,
  arbitrary pip installs, new canvas input modes, live Python render operators and finer locks.
  Keep existing Inspect card docking. Do not add general window docking or a package store.

## Source and dependencies

Paths below `src/` and `tests/` are relative to `altraw/`. UI paths start at `src/ui/alcedo_main/`.
The following plans remain independent.

- [Automation](cli_mcp_automation_plan.md) supplies sessions and commands.
  `src/ui/alcedo_cli/cli_commands.cpp` sends ordered JSON lines over one connection in RunBatch.
  `automation/automation_command_registry.cpp` checks changes_state.
  `automation/commands/control_commands.cpp` checks held state and releases without caller identity.
  `album_backend/agent_control_owner.cpp` accepts the same display name twice. Headless skips the check.
- [Skin Retouch](../edit/skin_retouch_plan.md) supplies the native filter and skin selection.
  The node, mask and editor commands already insert grades, select AI skin and apply Soft.
  `automation/commands/mask_commands.cpp` requires at least one stroke for a new brush.
  A brush with zero coverage and a selected paint tool need explicit support.
- [Photoshop handoff](../ui/edit_in_photoshop_handoff_plan.md) shares export infrastructure.
  Keep its output separate. `qml/ExportInspectorPanel.qml` supplies recipe options.
  `album_backend/application_module_host.cpp` suspends the editor and reports restoration.
  `src/app/export_service.cpp` verifies and commits temporary files.
  `src/io/image/image_writer.cpp` resizes before encoding and writes the final dimensions.
- [EdgePrint a3bb009](https://github.com/zidage/altraw-edgeprint/tree/a3bb009102fdd8ba6822d454d8c23204f5aa5c1b)
  supplies swaths, frame, mark and printscan. Its standalone CLI also uses ExifTool.
  `automation/commands/library_commands.cpp` already supplies the needed shooting data through library.info.
  Use the owner's pinned modules and record redistribution terms before packaging. This revision has no license file.
- Root CMakeLists.txt installs the CLI and desktop binaries. Register focused tests in
  `tests/automation/CMakeLists.txt`, `tests/ui/CMakeLists.txt` and `tests/app/CMakeLists.txt`.
  Existing targets are listed in the phase checks. Names beginning with PythonActions below are proposed.

## Small, stable interfaces

### One writer

Extend AgentControlOwner and the registry. Keep all admission decisions on the session owner thread.
Use the same policy for user input, CLI, external SDK, official actions and export.
A pure query can read committed state. A read cannot change selection, start export or start another write.
Classify methods on the server. Keep Stop, status and task progress available.
An incoming writer waits for unfinished human input to end. A competing writer gets Busy immediately.

Reproduce the current race first. Client A acquires control. Client B sends editor.set or control.release.
Today held state alone admits B. A name is display text. Bind writes and release to the actual acquisition.
Use the live connection for SDK and host calls. For separate CLI invocations, return a private
control credential at acquire and accept it via the CLI environment on later calls.
Do not expose it through status, events, command arguments or logs. Document the CLI migration.
Keep a one-command headless write exclusive until its work ends. Support explicit acquisition for sequences.
Test two clients with the same name and separate CLI processes. Reject a prior holder after reacquisition.

An action owns control only during execution. A caller that already owns control can run a child action.
The host admits that child within the same call and suspends other writes from the parent.
Never acquire twice. Do not accept a plugin-supplied owner name as authority.
On stop, disconnect of a bound client, timeout or child exit, refuse further writes.
Finish or cancel admitted work before handing back control. A deliberate short CLI connection close
keeps an explicitly acquired cross-command session until release or user Stop.
Keep existing refusal codes and task UI. Do not automatically retry a stopped command.

Export is one write, including normal export without a border. Hold it across all photos, even
after export.run returns a task ID. Neither the caller nor a child can interleave another edit.
Reuse the editor release hooks. Wait for restoration when an editor was suspended.
On restore failure report the error and keep unavailable editor controls disabled.
A cancelled export must stop the child, discard unpublished output and restore the editor.
Preserve files already committed. Return control to the initiating owner if still active, otherwise the user.

### Package and views

Use a versioned JSON manifest as data. Separate the command, its view and the entry that opens the view.
See the [Portrait Retouch manifest](../../../../plugins/org.altraw.portrait/manifest.json)
and its [controls](../../../../plugins/org.altraw.portrait/tools.json). A package can declare
a `translations` file. Use the same message keys in `en` and `zh-CN`. The launcher gives the
action `ctx.language` and `ctx.tr(key)`. Display translated labels and send stable choice values.

Qualify local IDs with the package ID. Never use labels as keys. Keep format, package and SDK
versions independent. Reject unknown major versions, required features, duplicate IDs, unsafe paths
and unknown command references before launch. Allow additive optional metadata.
Resolve only packages on the build list and their verified resources under the installed root.
The release list contains only Portrait Retouch and EdgePrint. Tests supply a separate list.
Reject path escapes and changed executable content. Discovery reads data only.
The host starts a private Python child per action or export job. Use an absolute executable,
isolated imports and a private pipe. Keep diagnostics separate from JSON lines.
Limit message sizes and waits. Never evaluate a command string. Process isolation is not a sandbox.

Keep the following interfaces internal except for the SDK and public commands. Only those require
external compatibility in 0.4.0. Do not publish the internal manifest as a third-party API.

| Interface | Request and result | Owner and lifetime |
| --- | --- | --- |
| `contributes` | Extension point, local ID, target, order, condition and command or view reference | The registry validates all entries before it publishes a package. |
| `plugins.execute` | Qualified command ID and validated JSON arguments → result object or existing RPC error | Registry resolves an enabled handler for one call. No file paths or code in requests. |
| `run(ctx, command, params)` | Bound SDK client and validated arguments → grade and mask IDs | Python action runs once. The host closes the child channel on return. |
| `process(ctx, image, settings)` | Private input and output paths, dimensions and shooting data → output dimensions or error | Export owns both paths per photo. The child never chooses a final destination. |
| `view` | Ordered controls with stable IDs, types, labels and typed defaults → values keyed by ID | Native host validates choices and ranges on edit and submission. No Python objects in QML. |

An export manifest references `export.settings.sections` and one `export.image_processors` handler
by ID. It declares `write`. Pass the resolved parameters to that handler inside the export call.
Keep the active selection and edit graph in their existing owners. Persist only native edits in
the project. A saved recipe with a missing enabled processor must report its ID before export.

| Native location | Content and state owner | Trigger |
| --- | --- | --- |
| Editor rail entry, movable nonmodal panel | Portrait Retouch, two brush actions, a skin area and five skin actions. The shell owns focus and placement. | Run a command against the active editor. |
| Export after HDR, before Queue | EdgePrint, off by default. ExportRecipe owns the submitted options. | Apply the registered processor before final encoding. |
| Settings, Extensions | Installed shows four cards per page. Python contains the PA1 pip index controls. | Change availability, open declared preferences or check the saved mirror. |

Render only section, grid, button, switch, choice and slider from static data. Use AppTheme,
CollapsibleSection, ThemeSwitch, AdjustmentSlider and existing button controls.
Keep parameter changes local. Starting a process requires a command or a submitted job.
Use translated labels, keyboard focus, accessible names and visible errors.
Use an icon alone for a recognizable tool action. Reuse the existing panel icons.
Keep text on confirmation buttons, including Done in Settings and Confirm in an overlay.
Give each button a translated tooltip and accessible name. Keep the action reachable by keyboard.
Keep text for content, field names, navigation and errors. Use the same rule for package views.
Wrap to one column in narrow panels. Clamp the panel after resize. Escape closes the panel and returns focus.
Closing a panel does not cancel work. Disable conflicting actions while busy. Keep Stop available.
Show errors in the existing task or export row. Return focus to the canvas for painting.
Before product UI edits, show a mock of the affected surfaces for approval.
Include the rail, floating tools, Inspector tabs, export section and Settings. Follow DESIGN.md and docs/VI.

## Phase budget

Estimates include tests, integration, resources and documentation.
Keep each PR below 10,000 added lines. At `4f47421cf`, #1782 adds 3,808 lines against `fd0c27067`.
Recheck the actual totals after each phase. Count additions and deletions for the 2,000-line phase limit.

| Phase | Owner and split reason | Needs | Changed lines |
| --- | --- | --- | ---: |
| PA1 | Packaging and settings isolate runtime dependencies | Base | 650–950 |
| PA2 | Session control isolates concurrent writes and GPU restoration | Base | 1,150–1,650 |
| PA3 | SDK separates external clients from the UI | PA1–2 | 750–1,100 |
| [PA4a](#pa4a) | Validate packages and execute commands independently of any UI | PA1–3 | 1,350–1,800 |
| [PA4b](#pa4b) | Share native views across Library, Inspector, export and Settings | PA4a | 1,500–1,900 |
| [PA4c](#pa4c) | Integrate editor navigation, tool state and floating panels. Verify the complete host. | PA4b | 1,500–1,900 |
| [PA5](#pa5) | Portrait Retouch exercises editor actions | PA4c | 1,450–1,950 |
| [PA6](#pa6) | EdgePrint exercises export and completes distribution | PA4c, PA5 | 1,250–1,800 |

Use the build recipe below with each phase's target list. A phase ends only after its named checks pass.
Record any change to the approach and its reason in the phase. Split work before it exceeds 2,000 lines.

## PA1

**Runtime and mirror.** Start from the existing installation rules. Add proposed
`scripts/python_actions/` locks, staging and package checks. Use the existing settings owner.

1. Pin standard CPython **3.13.18**, [standalone build 20261215](https://github.com/astral-sh/python-build-standalone/releases/tag/20261215),
   NumPy **2.6.0** and Pillow **13.0.0**. Pin archive and wheel hashes per shipping target.
   Include pip from the pinned archive. Stage native libraries and notices. PA3 adds the SDK wheel.
   Follow current platform signing rules. Never search PATH for Python or use a user environment.
2. Use packaged files offline. Add one pip mirror preference. Default to `https://pypi.org/simple`.
   Accept one absolute HTTPS index URL without credentials, query or fragment. Reset restores PyPI.
   Keep this separate from AI model sources and system pip settings.
3. The Check button downloads the locked dependencies to private temporary storage.
   Pass the saved URL as the sole `--index-url` for this and every AltRaw pip download.
   Do not modify pip settings for external SDK users.
   Use [pip hash checks](https://pip.pypa.io/en/stable/topics/secure-installs/), isolated configuration,
   one explicit index, no cache, no extra indexes, no source builds and no dependency resolution.
   Report the failed package and reason. Remove temporary files. Do not change installed libraries.
   Do not contact a mirror at startup or silently try a second index.

Success: settings → validated index → explicit check → verified wheels → cleanup.
Failure: invalid input keeps the prior setting. TLS, missing wheel or hash failure stops the check.

- [x] Run PythonActionsRuntimeTest and the installed interpreter with `-I -B`.
  Imports must use the packaged versions with no system Python. Test offline startup, reset,
  persistence, hostile environment variables, bad URLs and a wrong hash.
- [x] Record the package size change and paths on each shipping platform.

Planning evidence only. On Windows x64 the standalone archive SHA-256 was
`92289fa6f7d1a60d0f2d16518af4e18061a6a2f9408876ff8b74a7c7e87c212b`.
The isolated interpreter ran all 11 EdgeprintTest cases at a3bb009 with those wheels.
This checks algorithm compatibility only. The AltRaw package still needs verification.

##### PA1 completion record (2027-01-02)

**Complete on the PA1 changes above `854ad6546`.** The build checks the three pinned
downloads and unpacks the two wheels directly into private site-packages. Both have only
site-packages entries. This keeps native libraries and notices together without running pip
during installation. The interpreter supplies pip 26.3.1. The Windows build omits PDB files.
Linux uses the stripped archive of the same build. macOS uses the macOS 11 arm64 wheels
to support the 13.3 deployment target. The build signs native modules before the outer app.

```text
Settings > Python > Done → validate → QSettings python/pipIndex → no network
Check (Save and check after edits) → saved URL → private CPython -I -B → pip download
  → NumPy then Pillow → check file names and SHA-256 → remove temporary directory → verified
Invalid URL → retain prior setting and display error
TLS, missing wheel or wrong hash → stop at failed package → clean up → AlertBadge
```

The table measures new runtime files in bytes. It excludes directory entries, symlinks and
installer overhead. The input sizes sum the three compressed downloads. A final signed
installer can have a different compression ratio.

| Target | Interpreter relative to install root | Input bytes | Added file bytes | Evidence |
| --- | --- | ---: | ---: | --- |
| Windows x64 | `bin/python/python.exe` | 69,859,759 | 126,026,961 | Installed Debug tree, offline imports, pixel transfer and live PyPI |
| Linux x86-64 | `usr/bin/python/bin/python3.13` in AppDir | 55,183,589 | 170,143,467 | Staged and ran on Ubuntu 22.04 under WSL with an empty environment, checked live PyPI |
| macOS arm64 | `AltRaw.app/Contents/Resources/python/bin/python3.13` | 39,321,122 | 115,178,352 | Staged before signing, inspected Mach-O and licenses, downloaded both locked wheels with pip on Windows |

Windows commands from the repository root, with the test PATH from the build recipe below
and `LINK=/CGTHREADS:2`. Each build ran separately with `--parallel 4`.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_debug
foreach ($t in 'alcedo_main','alcedo_cli','alcedo_update_installer','PythonActionsRuntimeTest','ApplicationModuleHostLifecycleTest','SettingsAboutQmlTest') {
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --target $t --parallel 4
}
$pattern = '^(PythonActionsRuntimeTest|ApplicationModuleHostLifecycleTest|SettingsAboutQmlTest)\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --output-on-failure
& build/debug/altraw/tests/app/PythonActionsRuntimeTest_runtime/PythonActionsRuntimeTest.exe --gtest_also_run_disabled_tests --gtest_filter=MirrorCheck.DISABLED_PublicIndexDeliversThePinnedWheels
ctest --test-dir build/debug -R '^ProductionBinaryLoadsQuickQanavaModule$' -j 1 --output-on-failure
cmd /c scripts\msvc_env.cmd --install build/debug --component Unspecified --prefix D:/Projects/pu-erh_lab/build/tmp/python-actions/install
& build/tmp/python-actions/install/bin/python/python.exe -I -B scripts/python_actions/verify.py build/tmp/python-actions/install/bin/python
cpack --config build/debug/CPackConfig.cmake -G NSIS -B D:/Projects/pu-erh_lab/build/tmp/python-actions/package
7z x build/tmp/python-actions/package/AltRaw-0.3.9-Windows-AMD64.exe -obuild/tmp/python-actions/extracted 'bin\python\*'
& build/tmp/python-actions/extracted/bin/python/python.exe -I -B scripts/python_actions/verify.py build/tmp/python-actions/extracted/bin/python
```

Configure, build and discovery returned 0. CTest found 15 tests. It ran 14 and passed 13
(exit 8). The separate public download passed (exit 0). The offline mirror tests run the
packaged pip in a test-only copy with a local file adapter for `mirror.invalid`.

| Suite | Result and assertions |
| --- | --- |
| PythonActionsRuntimeTest | 7/7 offline and 1/1 explicit PyPI. Reopen, reset, invalid stored and typed URLs, hostile environment, isolated imports, both downloads, cleanup, bad Pillow hash, missing NumPy and TLS failure. |
| ApplicationModuleHostLifecycleTest | 2/2. The host exposes an idle runtime and destroys services in reverse order. |
| SettingsAboutQmlTest | 4/5. The Python page discarded a draft, rejected credentials, saved and reset. The existing type scale failure matches [#1085](https://github.com/zidage/AltRaw/issues/1085) exactly. The check and dash in ThemeCheckBox use weight 700. |

The production QML import test passed (1/1). The install uses the default application
component so CPack includes Python. The first relative-prefix check failed to start Python.
The install now resolves its absolute path. Qt deployment also needs an absolute prefix.
The absolute-prefix install and the installed interpreter check returned 0.
CPack, 7-Zip extraction and the isolated interpreter from the NSIS archive returned 0.
All 4,463 Python files matched the installed tree by SHA-256. Their packed sizes total
33,707,509 bytes in the 185,004,798-byte Debug installer. The console output, thread
and storage boundary checks passed.

**Size and ownership.** This phase adds 1,079 lines and removes 10 across 25 files.
The shared PR adds 1,461 lines against `fd0c27067`. The largest new file is the 195-line
runtime test. The existing large host, dialog, CMake files and catalogs only wire the new
service, panel, package scripts, tests and translations. The service owns the child and
temporary files. The panel owns unsaved text.

No full suite, physical desktop input, Linux AppImage, native macOS execution or signing
ran here. The macOS CI configuration includes the offline runtime tests.

## PA2

**Exclusive control.** Use the current automation server, CLI, AgentControlOwner,
command registry, ImportExportHandler and application module host. No SDK dependency.

1. Add the two-client failure test above. Pass caller identity to admission and release.
   Check writes from the GUI, including selection, project changes and shortcuts.
2. Apply the one-writer rules to GUI and headless calls. Keep control.get and task reads available.
   Route child calls through the host. Stop further writes when the user takes control.
3. Attach the busy period to export completion and restoration. Cover editor, library and RPC export.
   Wait asynchronously. Never hold a GUI mutex while waiting for a child or GPU release.

Success: acquire → validate caller → run owner operation → finish dependent work → release.
Failure: foreign caller → Busy or control refusal → no change. Stop during an asynchronous edit →
finish or cancel it → reject late writes → hand back control.

- [x] Run AgentControlOwnerTest, AutomationCommandRegistryTest, AutomationGuiSessionTest,
  AutomationHeadlessSessionTest, ImportExportHandlerTest and AutomationExportE2ETest.
- [x] Prove that B cannot edit or release A. Cover open slider input, short CLI calls, disconnect,
  same-name clients and Stop during a write. Pause export after its task ID and before restoration.
  Assert that edits fail at both points. Inject cancellation, encode failure and restore failure.

**Completed 2027-01-02 on Windows Debug.** The first two-socket test ran on
`722ab9e9c` with only the regression test added. CTest
`-R 'AutomationGuiSessionTest.*SameNamePeer' -j 1 --output-on-failure` failed 0/1 (exit 8).
B reused A's display name, changed exposure (history grew from zero to one) and
released A. The same test now checks the refusal, unchanged history and handover
after disconnect.

**Ownership.** AutomationServer identifies each socket. The registry classifies the
method and checks the caller with AgentControlOwner on the session thread before
calling a writer. An open slider delays acquisition. A second caller gets Busy.
GUI selection (including delayed results), project actions, workspace shortcuts and
the existing editor and export adapters use the interaction policy. Headless hosts
admit one implicit write or an explicitly acquired sequence. Reads stay available.
Only a short-lived CLI acquisition issues a credential. The
[CLI migration guide](../../../dev/automation_control.md) covers the private environment
variable and a persistent batch connection for PA3.

Keep the parent reply alive during a nested action. The host calls
`StartChild(reply.Caller())`, passes its private result to `registry.Dispatch` and
calls `EndChild` on exit. Parent and peer writes fail until the child and parent
finish. The test registers a parent command and routes a real child edit through
the registry. PA4 supplies the child process. Stop, timeout or disconnect revokes
access before pending work finishes. A timeout answers once. The real completion
or destruction ends the write. A completed edit remains in history.

**Export.** ImportExportHandler keeps the run active across the whole queue.
ApplicationModuleHost requests a restored frame for a visible editor. A hidden
library editor resumes its GPU resources without waiting for presentation.
Only after both encoding and restoration finish does the handler publish the
terminal task. A restore error disables unavailable editor controls and reaches
the task message. Tests pause before rendering and before restore completion,
reject edits and release at both points, block an output directory with a file,
inject a restore error, cancel through tasks.cancel and Stop, and verify that
unpublished files disappear and committed output remains.

**Verification.** The machine used an NVIDIA GeForce RTX 3080 Laptop GPU with
Vulkan 1.4.341. The Windows wrapper ran one target at a time.

```powershell
$env:LINK = '/CGTHREADS:2'
cmd /c scripts\msvc_env.cmd --preset win_debug
$tests = @(
    'AutomationGuiSessionTest'
    'AgentControlOwnerTest'
    'AutomationCommandRegistryTest'
    'ImportExportHandlerTest'
    'AutomationHeadlessSessionTest'
    'AutomationExportE2ETest'
    'AutomationNodeCommandsTest'
    'AutomationProtocolTest'
    'AutomationServerTest'
    'AlcedoCliTest'
    'AlbumBackendInteractionPolicyTest'
    'LibrarySelectionTest'
    'ProjectLaunchCoordinatorTest'
    'ApplicationModuleHostLifecycleTest'
    'ExportRecipeBuilderTest'
    'ExportQueueTest'
    'EditorSliderToDisplayFixtureTest'
    'PhotoshopHandoffExportTest'
    'AutomationLibraryCommandsTest'
    'EditorSessionControllerPhase5ATest'
    'AutomationProjectCommandsTest'
)
foreach ($target in @('alcedo_main', 'alcedo_cli') + $tests) {
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --target $target --parallel 4
}
$pattern = '^(' + ($tests -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --output-on-failure
```

Configure, builds and discovery returned 0. All 52 required cases passed in the combined
run. AgentControlOwnerTest (10), AutomationCommandRegistryTest (15), AutomationGuiSessionTest
(15), AutomationHeadlessSessionTest (7), ImportExportHandlerTest (2) and AutomationExportE2ETest
(3) cover the paths above. Separate CLI processes tested missing, valid, released and
superseded credentials and checked status and logs. The node test now verifies Busy
before an edit replies and checkout after it replies. JPEG and 16-bit TIFF exports passed.

Across 21 suites, CTest discovered 251 cases (run exit 8). In 383.89 s, 248 passed, one failed,
one skipped and the installed Photoshop test was disabled. One of three TIFFs of the
handoff test hit Vulkan DeviceLimit at Export / Geometry (307,790,992 bytes short).
The denoise test needed the local model directory. Both passed in 19.64 s on the
same GPU and at the same quality with this separate run (exit 0).

```powershell
$env:ALCEDO_AI_DENOISE_TEST_ASSETS = "$PWD/build/tmp/dn6/assets"
ctest --test-dir build/debug -R 'EachTiffEmbedsItsOwnCommittedDrtPrimariesAndCurve|EditorExportReusesDenoisedInputOnTheFirstSliderMove' -j 1 --output-on-failure
```

The console output, thread and storage boundary checks returned 0.

The separate AutomationReferenceDocsTest build returned 0. Both comparisons failed (exit 8)
against the configured external alcedo-skills-1745 checkout. PA2 changes the acquire
result and the descriptions of control.acquire, control.release and tasks.cancel.
The checkout also lacks eight commands and differs on masks.list and editor fields.
The test wrote live files under build/debug/automation_reference. This change leaves
the other repository untouched.

**Size and ownership.** PA2 adds 947 lines and removes 193 across 39 files.
The shared PR adds 2,404 lines and removes 194 against `fd0c27067`.
The large existing host wires the owners. The handler owns export completion.
The library module checks selection and the delete handler completes late replies.
The existing QML workspaces use policy and restore state. The CLI owns credential transport. The GUI suite exercises each operation through
its existing fixture. No SDK dependency, full suite, desktop input automation or
non-Windows run was part of this phase.

##### PA2 independent checks (2027-01-02)

At `67bb1746a` a persistent headless client acquired control and sent `editor.open`
with `timeout_ms=1`. The reply was -32006. After the image reached Interactive,
the old connection changed exposure from 1.5 to 0.25 without a new acquisition.
The owner now remembers which live connections need explicit acquisition after
Stop or a timed-out write. Disconnect removes the entry. On the same project the
write now returns -32003 and leaves exposure at 1.5 with no history head.

Two SDK clients also reproduced cancellation of another connection's implicit
export. The owner now checks the initiating connection until the background work
ends. The peer received -32005. The initiator canceled, the task ended as
`canceled` and no output appeared. During an explicit export both connections
failed to edit or close the project. A task read still returned progress.
Stop returned -32004 on the next write. After a peer acquired and released,
the old writer got -32003 until it acquired explicitly. Twelve consecutive
disconnects handed control to the next client.

## PA3

**Public Python SDK.** Build the proposed `python/altraw/` distribution from PA1 and PA2.
Use one wheel for official scripts and external clients. Keep the transport private to the SDK.

1. Implement `connect(session)` and `launch(project)` context managers with the existing CLI batch
   transport and JSON-RPC registry. Connect to an explicit session. Close only processes the SDK owns.
   Never stop the user's GUI. Use a host pipe for the child of an official action.
2. Provide `call(method, **params)`, `control.acquire(name)`, task waits and typed errors.
   Preserve error code, reason, committed IDs and task state. Expose session.describe.
   Use the same field names and units as the CLI. Do not wrap every command twice.
3. Provide `photo.info()` and `photo.render()` for shooting data and full-size rendered pixels.
   Use the committed version and an explicit SDR sRGB RGB8 PNG export in a private directory.
   Wait for completion before opening the file. This operation takes write access because it exports.
   Expose its path for Pillow and NumPy until context exit. Reject incompatible output.
   Delete only SDK-owned files. Keep binary data out of JSON.
4. Build the `altraw` wheel with API major 1, a short guide and runnable examples.
   Check package ownership before release. Document the required AltRaw installation and supported versions.

Success: client → selected session → command → owner result or completed task → Python value.
Failure: unknown session, incompatible API, revoked control or failed task → exception → close owned
resources. Do not retry a write after a lost reply. Preserve the original error.

- [x] Run AutomationServerTest, AutomationGuiSessionTest and AutomationHeadlessSessionTest.
  Run `python -m unittest discover -s python/tests` in an isolated environment with the built wheel.
- [x] Read camera and ISO, change one grade, render full-size pixels and verify dimensions.
  Check that GUI exit leaves the GUI running and headless exit stops its own process.
  Test missing metadata, partial success, timeout and temporary file cleanup.

##### PA3 completion record (2027-01-02)

**Complete above `67bb1746a` on Windows Debug.** See the
[SDK guide and examples](../../../../python/README.md). API 1 ships in
`altraw-1.0.0-py3-none-any.whl` (12,779 bytes, SHA-256
`c0745cfb6d89fc1f593673bc0ce57783ddb752cde1b29ae60305d3abd21d05d5`).
The private interpreter builds the wheel offline and unpacks that exact file.
The distribution contains four named modules, metadata and the project license.
The installed runtime measured 126,057,522 bytes. The external environment uses
its own pip configuration. The PyPI [project JSON](https://pypi.org/pypi/altraw/json)
and [simple index](https://pypi.org/simple/altraw/) both returned HTTP 404.
This establishes no ownership or publishing permission. Verify the release account
before PA6. No project was registered and no package was uploaded.

```text
connect(name) → one batch process → session.describe → protocol and export capability
launch(project) → owned headless process → private record with matching PID and mode
  → connect → acquire on the socket → edit → release → persist and exit → reap
photo.info → library.info → supplied fields only
photo.render → export.run → committed document → original size SDR sRGB PNG
  → tasks.wait → counts → check PNG header, transparency, profile and integrity
  → temporary Path → caller closes image → remove private directory
Lost, late or mismatched reply → disconnect → no replay → preserve the original error
Failed command or task → retain code, data or terminal record → clean up owned resources
```

The SDK starts the executable directly because CLI session start detaches the host.
The process handle also covers startup failure and a lost shutdown reply. Public
calls refuse session.shutdown. An attached GUI remains available after disconnect.
The private action pipe uses the same ordered ID checks. PA4 supplies its process.
The optional `require_rgb8_png` request refuses HDR and incompatible format, depth
or output color. It sets the existing discard-alpha policy only for that run.
Ordinary PNG still produced RGBA. RAW capture dimensions do not determine the
developed image dimensions.

**Verification.** Use the Windows recipe below with the targets in this block.
Set `$env:LINK='/CGTHREADS:2'` before configure. Each build used four jobs.
The CTest pattern also included `PythonActionsSdkTest` (a test without a build target).

```powershell
$targets = @('AutomationServerTest','AutomationGuiSessionTest','AutomationHeadlessSessionTest',
    'AutomationExportE2ETest','ExportRecipeBuilderTest','ImportExportHandlerTest',
    'PythonActionsRuntimeTest','ExportQueueTest','AlcedoCliTest','AutomationReferenceDocsTest',
    'PhotoshopHandoffExportTest')
$d = "$PWD/build/tmp/python-actions/sdk-work"
cmd /c scripts\msvc_env.cmd --install build/debug --component Unspecified --prefix "$d/install"
python -m venv "$d/venv"
$py = "$d/venv/Scripts/python.exe"
& $py -I -B -m pip install --only-binary=:all: pillow numpy
& $py -I -B -m pip install --no-index --no-deps --force-reinstall build/debug/altraw-1.0.0-py3-none-any.whl
& $py -I -B -m pip check
$env:ALTRAW_TEST_HOST = "$d/install/bin/alcedo_main.exe"
$env:ALTRAW_TEST_CLI = "$d/install/bin/alcedo-cli.exe"
& $py -I -B -m unittest discover -s python/tests -v
& "$d/install/bin/python/python.exe" -I -B -m unittest discover -s python/tests -v
```

Configure, builds, install, isolated verification, pip checks and discovery returned 0.
Compared the wheel contents with both Python installations byte for byte except for
the installer-managed RECORD. With Pillow 13.0.0 and NumPy 2.6.0 both installations
ran all 16 tests against the installed host (63.291 s and 61.994 s, exit 0). The first development run
sent the deliberately invalid environment credential to the fixture's short CLI
stop and got -32003. The fixture now clears it only on its own stop. The SDK still
runs with the hostile variable set in the parent.

- CPython 3.14.2 in the external venv and private CPython 3.13.18 opened the test GUI
  by its actual PID and session name. A peer could not release the writer. After
  disconnect the same GUI answered and admitted another writer. Only the fixture
  stopped that GUI. The owned headless process exited with code 0 and its batch
  child ended. A second launch read the persisted +0.5 EV edit.
- On an NVIDIA GeForce RTX 3080 Laptop GPU, Vulkan 1.4.341, DSC00800.ARW reported
  ILCE-7M3 and ISO 400. A new history head followed editor.set. Pillow and NumPy read
  a nonconstant 5992 × 3992 RGB8 image. The temporary directory disappeared on exit.
- The other tests exercise unknown sessions, missing projects and metadata, wrong API,
  malformed IDs, lost replies, startup and command deadlines, shutdown refusal, Stop,
  retained IDs and partial task results, wrong depth, channels or profile, failed
  export and cleanup after consumer failure. The CTest entry runs the 13 offline
  cases and skips the three live cases unless both host paths are set.

CTest discovered 89 cases. The serial run took 214.50 s (exit 8). All 27 required
cases passed (server 5, GUI 15, headless 7). The 84 passes include CLI 14,
export automation 3, recipe builder 17, import/export 2, queue 9, runtime 7,
SDK 1 and Photoshop 4. The public mirror and installed Photoshop tests were disabled.
One Photoshop TIFF hit DeviceLimit at Export / Scene (172,086,288 bytes short).
`ctest --test-dir build/debug -R EachTiffEmbedsItsOwnCommittedDrtPrimariesAndCurve -j 1 --output-on-failure`
passed 1/1 at unchanged quality (exit 0). Both AutomationReferenceDocsTest cases
failed against the external alcedo-skills-1745 checkout. Compared with PA2,
export.run now also declares require_rgb8_png. Live schemas are under
`build/debug/automation_reference`. No external repository changes.
Console output, thread and storage checks passed. No full suite, desktop input,
Linux or macOS run in this phase.

**Size and ownership.** PA3 adds 1,034 lines and removes 15 across 20 files.
The shared PR adds 3,430 lines against `fd0c27067`. The session module owns process lifetimes and
API routing. The channel owns ordering and deadlines. Photo owns the temporary
directory. The existing 1,678-line ImportExportHandler maps two recipe policies
and reports HDR refusal in its queue builder. It has no Python dependency.

##### PA3 independent checks (2027-01-02)

At `f904ec591`, a timeout during a task wait closed the batch connection.
The SDK killed its headless host before persistence. Reopening the test project
lost the acknowledged history head and changed exposure from 2.5 back to 1.5.
The SDK now closes its owned host as follows.

```text
Lost channel → check live process, PID, mode, session name and socket again
  → private connection for cleanup only → state.get until admitted work finishes
  → one session.shutdown → persist → wait for process exit → report original error
```

The same 5 ms wait returned -32006. Reopening preserved 2.5 and the exact head
`c5b3fa53694654c3e415c3663909257d`. The SDK never repeats an edit or reconnects
to an attached GUI. Both interpreters rejected four mismatched private records.
If the host itself no longer responds or persistence fails, cleanup can still
fail. The SDK attaches that failure to the original exception.

- A second acquisition previously released the outer writer at inner exit.
  The SDK now refuses nesting before sending a command. A manual release and
  reacquisition cannot make an older context release a newer writer. Stop clears
  the local acquisition so a later explicit acquisition can succeed.
- A consumer's adjacent file was deleted at render exit. Cleanup now checks the
  directory and output file identities. A new sibling or replacement survives.
  Malformed descriptions, missing photo records and mismatched task IDs raise
  SDK errors. The command error preserves partial results if release also fails.
- The external SDK opened a separate project containing DSC00800.ARW. ExifTool
  and the SDK agreed on Sony ILCE-7M3 and ISO 400. The CLI original-size export
  and SDK render both measured 5992 × 3992. The library reported 6024 × 4024.
  At 2.25 EV, NumPy measured mean RGB 89.30 versus 64.92 at 1.5 EV. Pillow
  confirmed an sRGB profile, RGB8 and no GPS. Reopen kept the same history head.

**Final wheel and regression commands.** The rebuilt wheel supersedes the first
PA3 artifact above. It contains 14,016 bytes. SHA-256 is
`c14c0f18faf3c493f0b822e069b94cf042227e436d4c6d6d2362fb7850ce70bd`.
Both installations matched the wheel payload byte for byte except the installer
record. The installed private runtime measured 126,062,181 bytes.
Use the build recipe below with these targets. Run one GPU test at a time.

```powershell
$targets = @('AutomationGuiSessionTest','AutomationCommandRegistryTest','AgentControlOwnerTest',
    'AutomationServerTest','AutomationHeadlessSessionTest','AutomationExportE2ETest',
    'ImportExportHandlerTest','AutomationNodeCommandsTest','AlcedoCliTest',
    'ExportRecipeBuilderTest','PythonActionsRuntimeTest')
$d = "$PWD/build/tmp/python-actions/sdk-independent"
cmd /c scripts\msvc_env.cmd --install build/debug --component Unspecified --prefix "$d/install"
python -I -B -m venv "$d/clean"
$py = "$d/clean/Scripts/python.exe"
& $py -I -B -m pip install --only-binary=:all: pillow==13.0.0 numpy==2.6.0
& $py -I -B -m pip install --no-index --no-deps --force-reinstall build/debug/altraw-1.0.0-py3-none-any.whl
$env:ALTRAW_TEST_CLI = "$d/install/bin/alcedo-cli.exe"
$env:ALTRAW_TEST_HOST = "$d/install/bin/alcedo_main.exe"
& $py -I -B -m unittest discover -s python/tests -v
& "$d/install/bin/python/python.exe" -I -B -m unittest discover -s python/tests -v
Remove-Item Env:ALTRAW_TEST_HOST,Env:ALTRAW_TEST_CLI
$pattern = '^(' + (($targets + 'PythonActionsSdkTest') -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --output-on-failure
```

The builds and install returned 0. External Python 3.14.2 passed 21/21 in 87.322 s.
Private Python 3.13.18 passed 21/21 in 85.650 s. Each ran the three real host
tests, fifteen pipe and session tests and three render tests. The GUI answered
after disconnect. The fixture closed only its own GUI. The console output,
thread and storage checks passed. These checks used Windows and an RTX 3080
Laptop GPU. No physical input, full suite, Linux or macOS run was included.

CTest found 108 cases. All 107 enabled cases passed in 215.89 s (exit 0).
The public mirror check was disabled. PA2 now has 54 passing cases, including
two new owner tests for cancellation and Stop. The registry and GUI cases
cover late completion, a second writer and explicit reacquisition. All 27 PA3
server, GUI and headless cases passed. The counts overlap. The separate external
reference comparisons described above are outside this run and remain unresolved.
The independent corrections touch 18 files. Their code, tests and SDK guide
add 321 lines and remove 54. The session owner retains revocation state only
for live connections. The SDK owns process shutdown and render cleanup.

## PA4

**Extension host and extensible UI.** Complete exactly three phases in #1782.
An extension point is a named location or operation that AltRaw supplies.
A contribution is one entry that a built-in feature or a package registers there.
The host owns layout, focus and navigation. Feature owners keep their data and operations.
Built-in features can supply native QML components. Packages can only select host controls through data.
Keep package IDs out of the shell, controller branches and export writer.

### Current UI and required extension points

Paths below refer to `qml/` unless a different directory appears. Names in the last column are proposed.

| Surface | Current implementation at `4f47421cf` | Required extension points |
| --- | --- | --- |
| Library Inspector | `InspectorPanel.qml` uses numeric pages for Album, Image, Export and the temporary Photoshop tab. | `library.inspector.tabs` for permanent or temporary tabs. `library.inspector.sections` for a named page. |
| Library utilities | `CollectionsPanel.qml` dispatches fixed IDs below the logo. `CollectionsRail.qml` lists folded actions separately. | `library.utilities` for a command or a view in both layouts. |
| Export | `ExportInspectorPanel.qml` places Queue directly after HDR. | `export.settings.sections` for controls and `export.image_processors` for a handler inside export. |
| Preferences and menus | `SettingDialog.qml` uses numeric categories. `PythonSettingsPanel.qml` edits the PA1 index. | Prefer `settings.overlays`. Use `settings.pages`, `settings.sections` or `menus.items` only where a package requests them. |
| Editor adjustments | `EditorAdjustmentStack.qml` lists pages and tool entries. Each panel owns its sections. | `editor.adjustments.panels` with a navigation entry, `editor.adjustments.sections` with a panel ID and `editor.context.panels` for active tools. |
| Editor left rail | `EditorWorkspaceRail.qml` selects a page, toggles Inspect or opens Tasks. `EditorVersionsPanel.qml` contains presets. | `editor.rail.items`, `editor.rail.panels` and `editor.inspect.cards`. Keep commands, pages and independent cards distinct. |
| Editor overlay | `EditorWorkspace.qml` has no general host for floating tools. | `editor.floating.panels` for movable, nonmodal views. |

Use the [build and evidence commands](#build-and-evidence) with each target list below.
Register proposed PythonActions tests in the corresponding app, automation or UI test CMake file.
Keep existing C++ owner tests. Use a real desktop for pointer, focus and keyboard checks.

### PA4a

**Package registry and command execution.** Use PA1–3. Estimate 1,350–1,800 changed lines.
Add the proposed `ExtensionRegistry` and process runner in `src/app/`.
Connect them to `ApplicationModuleHost`, `AgentControlOwner` and `AutomationCommandRegistry` in the UI layer.
Use the same registry in GUI and headless sessions. A headless session creates no views.

1. Read the build list once at startup. Validate manifests, resources and typed controls as specified
   in [Package and views](#package-and-views). Reject an unknown point, target, condition or reference.
   Qualify local IDs before resolving references. Reserve built-in IDs.
   Validate each package icon against the build list. Use a relative path to a static PNG or SVG.
   Limit the file to 256 KiB and each dimension to 1–512 pixels before rasterization.
   Check the PNG dimensions or the SVG size and viewBox. Reject external resources and active content.
   Report the package ID and invalid field. Never read a replacement image from an unverified path.
2. Order contributions within a target by stable `before` and `after` IDs.
   Preserve the built-in order. Break ties by qualified ID. Reject missing anchors and cycles.
   Publish all entries of a valid package together. Retain a diagnostic for an invalid package.
3. Register commands separately from navigation entries. An entry invokes a command or opens a view.
   Resolve conditions through named host checks for the application, project, selection, editor or export.
   Never evaluate expressions. Check context, arguments, enabled state and access again at dispatch.
4. Bind `plugins.execute` to the qualified command. Use PA2 admission on the session thread.
   Use `StartChild(reply.Caller())` for an admitted parent. Route private SDK calls through `Dispatch`.
   Deny writes by read actions. Keep processors callable only by their export job.
5. Launch the PA1 interpreter asynchronously through the PA3 pipe. Forward diagnostics to the task.
   On Stop, timeout, disconnect or exit, refuse further calls. Reap the process on every exit.
   Finish or cancel admitted work before `EndChild` and handover. Preserve completed edits.

Success runs from RPC through the registry and bound child to the SDK, result and control release.
A bad package publishes no entries. A child failure names the failed step and retains the original error.

- [x] Run PythonActionsHostTest, AutomationCommandRegistryTest, AgentControlOwnerTest,
  AutomationGuiSessionTest and AutomationHeadlessSessionTest.
- [x] Verify deterministic order with reversed discovery. Reject duplicates, incompatible versions,
  unsafe paths, changed files, unlisted packages, missing references and cycles without partial registration.
- [x] Count zero children on discovery. Test read refusal, nested calls, a competing writer, crash,
  timeout, disconnect and Stop. Verify no orphan process or write after release.
- [x] Test both icon formats, exact limits, excess bytes or dimensions, corrupt data and external references.

##### PA4a completion record (2027-01-02)

**Complete on Windows Debug.** ApplicationModuleHost constructs one ExtensionRegistry.
InstalledExtensions is the compiled list of package IDs and relative file names with SHA-256
digests. It is empty until the official packages ship. Tests supply a separate list through
PackageServiceFactories. Discovery never scans user directories. An invalid package has an
ID and error in Packages and contributes no entries. An action runs from a private copy of
the verified entry bytes. The isolated interpreter uses the installed SDK and a fixed launcher.
The private pipe accepts one outstanding request and at most 16 MiB per line. The task receives
up to 64 KiB of diagnostics. A separate child process does not sandbox trusted Python.

```text
plugins.execute {command, params} → Dispatch → manifest access and writer admission
  → Prepare checks current context, typed values and resource digests
  → StartChild for a write → ExtensionProcess → _from_pipe → run(ctx, local ID, params)
  → Dispatch for SDK calls → reaped child and drained work → EndChild → result
First failed step → retain code and data, refuse further calls → task and RPC error
Stop, disconnect or timeout → revoke writes → kill and reap → wait for admitted work
  → end command → hand back control without reverting committed edits
```

PA4b reads `host.extensions().Packages()` for metadata, enabled state and diagnostics.
Use `icon_data` for the verified data URL. SVG accepts static geometry with direct
presentation attributes. Linked resources, stylesheets, animation and scripting are excluded.
Use `Entries(point, target, check)` with ExtensionCondition, then `Entry(id)` for a view
or a processor. The Extensions page has Installed then Python. Package cards can open
`settings.overlays`. Only explicit placements add pages or sections. `ValidateValues` checks
switches, choices and sliders and fills defaults. Command parameters use the same controls.
`SetEnabled` refuses disabling an active package and verifies resources on re-enable.
Processors cannot run through plugins.execute. PA6 owns execution inside export.

**Verification.** Use the [Windows recipe](#build-and-evidence) with
`$env:LINK='/CGTHREADS:2'` and the following targets. The build ran each target separately.

```powershell
$targets = @('PythonActionsHostTest','AutomationCommandRegistryTest','AgentControlOwnerTest',
             'AutomationGuiSessionTest','AutomationHeadlessSessionTest')
```

CTest discovered and passed 66/66 in 188.62 seconds, with no skips.

| Target | Passed | Evidence |
| --- | ---: | --- |
| PythonActionsHostTest | 17/17 | Six discovery and artwork cases, ten child and admission cases, one real editor failure |
| AutomationCommandRegistryTest | 15/15 | Schema, dispatch and reply lifetime |
| AgentControlOwnerTest | 12/12 | Ownership and task state |
| AutomationGuiSessionTest | 15/15 | GUI writes, notifications and history |
| AutomationHeadlessSessionTest | 7/7 | Headless process, control and Vulkan startup |

Reversed discovery preserved anchor order. Invalid versions, references, cycles, digests,
unlisted resources and changed code produced no runnable action. PNG at 512 by 1 and SVG
at 1 by 512 with exactly 256 KiB passed. Excess dimensions or bytes, damaged files, external
links, active content and unlisted paths failed. No replacement resource was loaded.

The test package exercised a real socket, the private interpreter and the SDK.
The GUI session used a CI RAW and the Vulkan headless presentation sink on an NVIDIA
GeForce RTX 3080 Laptop GPU. A successful exposure edit added one history commit before
an invalid field returned the original SDK code and data. Controlled test commands held
a write open across Stop and an inner timeout. Tests checked the child PID after exit,
refusal of the old identity and acquisition by the next writer. A discovery entry with
a file-writing top-level statement left no marker. No product QML, desktop input, release
install, external reference update, other platform or full-suite run was part of this check.

**Independent review.** Two added tests failed before the fixes. A valid static PNG with
`acTL` in its metadata was rejected. Read PNG chunk headers to identify animation and
keep rejecting real animation chunks. An available section could appear under an unavailable
parent or export processor. Check both dependencies against the current context at lookup.
The two regressions and the invalid artwork test passed after the changes.

Rebuilt the five targets above, `alcedo_main` and `alcedo_cli` on Windows Debug.
Ran the following command with 19 host tests and the same 49 other tests.
All 68 passed in 157.23 seconds with no skips.

```powershell
$pattern = '^(PythonActionsHostTest|AutomationCommandRegistryTest|AgentControlOwnerTest|AutomationGuiSessionTest|AutomationHeadlessSessionTest)\.'
ctest --test-dir build/debug -R $pattern -j 1 --output-on-failure
```

The registry, process, binding and host tests have 571, 141, 221 and 580 lines respectively.
The existing 1,422-line application host only constructs the registry. The 1,678-line UI
CMake file adds the binding source to AutomationHostLib. Neither owns package validation.

### PA4b

**Native views, Library and Settings.** Use PA4a. Estimate 1,500–1,900 changed lines.
Add a GUI adapter in `album_backend/`. Register shared QML types in `ALCEDO_MAIN_QML_FILES`.
Use the Library, export and Settings hosts in the table above. Obtain mock approval before UI edits.

1. Expose ordered entries by point and target ID on the GUI thread. Bind availability to owner signals.
   Read the active project and selection from their owners. Keep QML object names private.
   Create visible views on demand with the six native control types in [Package and views](#package-and-views).
   Keep input local until submission. Validate ranges and choices before any operation.
2. Select Inspector tabs by ID. Register Photoshop as a built-in temporary tab.
   Keep its target handling and project cleanup. Closing an active temporary tab restores the prior open tab.
   Closing an inactive tab keeps the selection. Keep all tabs reachable at minimum width.
3. Share utility entries between the expanded and folded Library. Register Search and Tasks through
   the same mechanism. Preserve project maintenance availability. Bind a Library menu item and a
   button to the same command. Keep keyboard access and disabled reasons consistent.
4. Insert sections into the named Inspector page. Exercise the export point after HDR and before Queue.
   Bind each export section to its processor ID. Pass typed values to the recipe builder on submission.
   Test resolution and rejection of missing processors with a test handler under export control.
   PA6 adds recipe persistence and invokes the real processor from the writer.
5. Give Extensions a plug SVG in the Settings sidebar. Use two sections in this order.
   - **Installed** uses the AI Models `PackageCard.qml` grid. Show four packages per page in two rows
     of two cards. Use the approved AI Models height rule, the larger of 72% of the width
     and the content height plus 44 px. Use one column at narrow widths. Keep four items per page.
     Put previous, page count and next beside the section title. Hide pagination for one page.
     Keep the last row aligned. Do not fill unused slots with placeholder packages.
     Show the verified manifest icon before the name. Include author, version, description and enable control.
     Show dependency and load errors on the affected card. Keep disabled packages visible.
     Do not add a separate expandable details area for Portrait Retouch or any other package.
   - **Python** embeds the PA1 index field directly below Installed. Put both actions together
     at the right of the address field in the same row. Use two compact `IconActionButton` controls
     with identical size, fill, padding, hover and focus behavior.
     Reset uses the existing `reset.svg`. Disable it at the default URL.
     Check connectivity uses the supplied Tabler `heart-check.svg`. Preserve its paths and stroke.
     Change its tooltip and accessible name to Save and check connectivity when the address changes.
     Show progress in place. Replace the glyph with a green check on success or a red cross
     on failure. Keep the same button available to check again. Show no success caption.
     Use the existing inline `AlertBadge` on failure and `ErrorDetails` for distinct diagnostics.
     Clear the result when the address is edited or reset. Keep validation and the existing owner.
     Remove the standalone Python category and the link to a separate runtime or mirror page.
   Let each package choose where to expose its preferences. Recommend a native overlay from the card.
   Show its settings action only when declared. Return focus to the card on close.
   Do not generate a Settings page for each package. Honor explicit page, section or menu placement.
6. Store enabled state and validated preferences by qualified ID in application settings.
   Keep the text buttons Done and Confirm. Confirm updates the draft. Done applies it.
   Discard drafts on close. Report a failed save and keep the previous values.
   Reject disabling a package in use with a visible reason. Otherwise remove its commands, views and
   processors together. Restore navigation and focus. Re-enable through validation without duplicate entries.
   Keep saved preferences. Never change submitted recipes when defaults change.

Success opens a registered entry, creates its native view and submits a command or saves a preference.
A failed validation keeps the draft visible and leaves the prior settings and active entries intact.

- [x] Run PythonActionsViewsTest, CollectionsPanelQmlTest, LibraryInspectorActionsQmlTest,
  PhotoshopHandoffExportTest, ExportRecipeBuilderTest, SettingsAboutQmlTest and PythonActionsRuntimeTest.
- [x] Cover tab return, project change, folded utilities, menu and button parity, section order,
  invalid input, rejected save, discard, reopen, disable while busy and disable after completion.
- [x] Test 0, 1, 4, 5 and 8 installed packages. Verify page bounds, icon identity and retained state
  across pages. Check the overlay, explicit placement and a package without preferences.
  Verify that the Python controls work inside Extensions without a separate sidebar entry.
  Check the reset and heart-check SVG sources, adjacent positions, matching geometry and style,
  translated tooltips, accessible names and keyboard operation at normal and minimum widths.
  Check both result glyphs, the inline error, clearing on edits and reset, and text confirmations.
- [x] Verify no child on view creation or parameter edits. Check the approved layouts at minimum width,
  translated labels, tab order, accessible names, empty lists and errors on a desktop.

##### PA4b completion record (2027-01-02)

Windows Debug from `d33cb2fdf`. The shared Library model and ID-based Inspector use
`ExtensionViews` for order and availability. A dialog draft holds settings until Done.
The owner checks values, resource digests and active use before it publishes the flags.
A failed index save restores the previous extension settings.

```text
Menu or button → local session → plugins.execute → PA2 writer for writes → PA4a child
Unavailable command or bad value → refusal before launch → visible error
Export → recipe builder validates typed options → export takes control → retain processor
  → test handler or explicit error → release on ExportFinished
```

StartLocal works without a listener. The optional server shares the registry. PA6 owns
recipe persistence and image processing. No production or user package was loaded.

**Independent review.** Added two checks that failed against the first implementation.
File actions appeared only in the photo menu. Register them with TopToolbar instead.
A temporary Inspector tab reopened after disable and re-enable. Drop removed IDs on save.
Both checks passed after the fixes. The PA4c editor mock was approved on 2027-01-02.

Built alcedo_main, alcedo_cli and the seven listed targets with the Windows recipe.
After review, reran the seven suites with anchored CTest and -j 1. Of 88 discovered,
85 passed, one failed and two were disabled in 200.22 s. The only failure (exit 8)
was SettingsPagesUseTheThemeTypeScale, the PA1 weight 700 check and dash [#1085](https://github.com/zidage/AltRaw/issues/1085).
ProductionBinaryLoadsQuickQanavaModule, EditorMemoryIndicatorTest, ApplicationModuleHostLifecycleTest
and SimplifiedChineseCatalogTest passed 23/23. PythonActionsViewsTest passed 10/10 again on desktop.

Desktop used ALTRAW_TEST_DESKTOP=1 and ALTRAW_TEST_TRANSLATION with the built Chinese qm.
It covered 0/1/4/5/8 packages, pointer activation of overlay preferences, focus return,
Space on both index actions at 680 and 320 px with simulated results, temporary tabs at
260 px, project changes, rejected saves, local Python writes and a CI RAW Vulkan export.
No full suite, other OS, live pip, external Photoshop or exhaustive theme and focus checks.

### PA4c

**Editor surfaces and complete host verification.** Use PA4b. Estimate 1,500–1,900 changed lines.
Extend `album_backend/editor_session_controller.cpp`, `EditorInspectCardsModel` and the editor hosts above.
Complete #1782 here. Leave the two production packages to the next PR.

1. Resolve registered page IDs in `NormalizeAdjustmentPanel` and `NormalizeToolPanelPage` before
   built-in alias handling. Today unknown IDs select Tone or clear the left page.
   Preserve built-in aliases. Keep qualified IDs intact on save and reopen.
   Reject unavailable selections explicitly. Opening a package view must not select a different edit node.
2. Add complete adjustment pages and named section positions in each adjustment panel.
   Use built-in Masks and Repairs to exercise conditional entries. Their controllers still start and finish tools.
   Show the registered settings panel only while its tool is active.
   Restore the prior page on exit. Preserve comparison, mixer, crop submission and mask editing rules.
3. Let left rail entries select a page, toggle a card area, open a floating view or run a command.
   Keep History, Versions with presets, Nodes, LUTs and Tasks reachable. Preserve scroll and fold state.
   Use the existing Inspect model for card placement, limits and visibility. Keep native scope computation
   with its current owner. A package card cannot request an arbitrary GPU computation.
4. Add a floating panel host inside the editor window. Support multiple panels with one instance per view.
   Raise the active panel. Drag by the title bar. Keep the close control visible after resize or reopen.
   Save position by ID. Close with Escape or the close button. Return focus to the invoking control
   or the canvas for painting. Recheck context on photo change. Release editor views on editor close.
5. Keep tasks independent of views. Disable conflicting commands while busy. Keep Stop available.
   Exercise a test package through the build list alone. Give it a rail entry, floating view, adjustment
   section, preferences overlay and a command shared by UI and RPC. Use separate fixtures for the other points.
   Do not add test IDs to production code or ship test packages.

Success opens a view by ID, executes its command once and restores the prior editor on close.
If context disappears, reject the action before launch. Remove unavailable views without changing history.
If a child fails after its view closes, show the error in the task and return control through PA4a.

- [x] Run PythonActionsEditorTest, PythonActionsHostTest, PythonActionsViewsTest, EditorInspectCardsModelTest,
  EditorAdjustmentSnapshotQmlTest, EditorComparisonControllerTest, EditorMasksPanelQmlTest and AutomationGuiSessionTest.
- [x] Check both rails, section order, card limits, tool exit, selection and scroll restoration, reopen,
  switching photos and removal of an active extension. Verify unchanged history on navigation.
- [x] On a desktop, check two floating panels, dragging, narrow layouts, focus, Escape and Stop after close.
  Compare the editor and export layouts with the approved mock. Record unavailable checks separately.
- [x] Demonstrate every point in the table. Add a new test package without changing shell QML or controllers.
  Verify the same command result and error through the UI and SDK. Inspect the product install for test files.
  Record evidence in #1782 and keep #1781 open.

##### PA4c completion record (2027-01-02)

**Status.** Complete on Windows Debug. The eight required suites passed 98/98.
Including workspace switching, module lifecycle, translations and the production QML
import, 120/120 distinct tests passed. Counts use the last result per test name across
the initial run and targeted reruns.

**Scope.** Windows Debug, based on `d73002311`. The approved 2027-01-02 mock keeps
the labeled rail and native Inspect headers. The package icon comes from the verified
bytes. Native pages keep their aliases and node projection rules. Only extension IDs
persist for the left page. Native pages still start folded. Card placement uses the
existing Inspect setting and limits. Package cards contribute no scope bits.

**Placement.** The registry orders sections within a target. Tone places them between
the tone sliders and the curve. Other scrollable pages put them after the native
controls. LUT, mixer, comparison and tools have a bounded scroll area
to keep confirmation reachable. An `editor.context.panels` entry specifies `tool` as
`masks` or `repairs`. The native tool owns entry and exit. No package starts a tool
by selecting a page. Floating tools use the editor surface, a grip and a close action.
They store coordinates by qualified ID and clamp the displayed position to the editor.

```text
Build list → ExtensionRegistry → ExtensionViews → ordered rail and adjustment entries
  → controller page selection, Inspect model, or editor floating host → ExtensionView
Button or rail command → local session → plugins.execute → child → task activity and reply
SDK → same registry and child → same result or error
Unavailable ID → refusal before launch → failed signal → application notice
Disable → refresh available pages and cards → release unavailable views
Close panel → task stays active → error in task activity or Stop → writer released
```

**Verification.** The eight listed suites initially reached 97/97 across the first run
and the focused rerun. Review added a case for export placement and removal.

| Test or suite | Observed result |
| --- | --- |
| RegisteredPagesAndDockingKeepSelectionAndHistory | Ordered rail and sections, scroll and fold, pointer drag to the right dock, limits 3 and 2, no added scope bits, restored IDs and dock after controller recreation, unchanged node and history, explicit rejection and disable |
| FloatingToolsRaiseDragClampReopenAndRestoreKeyboardFocus | Desktop click, two windows, raise and reuse, drag, Escape and focus, reopen at saved position, visible close and one column at 300 px |
| ButtonAndSdkReturnIdenticalResultsAndErrorsAndStopOutlivesView | Desktop click and installed SDK in the test runtime via CLI and GUI socket matched result, code and message. The task retained the failure. Busy blocked the direct command. Stop after closing released control. |
| ChangingPhotosClosesWindowsAndClosingEditorRefusesActions | Second CI RAW and editor close removed windows. Inactive command refused before execution. |
| ContextToolsReturnToRegisteredAdjustmentPage | Linear mask Confirm and Spot Healing Done removed tool sections and restored the registered page. |
| PythonActionsHostTest, PythonActionsViewsTest | 19/19 and 11/11. Includes the other manifest locations, preferences and export admission. |
| EditorInspectCardsModelTest, EditorAdjustmentSnapshotQmlTest | 19/19 and 17/17 |
| EditorComparisonControllerTest, EditorMasksPanelQmlTest, AutomationGuiSessionTest | 6/6, 6/6 and 15/15 |

Built alcedo_main, alcedo_cli, the eight targets above and the following three direct
checks with the [Windows commands](#build-and-evidence), LINK=/CGTHREADS:2.
With ALTRAW_TEST_DESKTOP=1, ran CTest -N and then -j 1 --output-on-failure using
`^(PythonActionsEditorTest|PythonActionsHostTest|PythonActionsViewsTest|EditorInspectCardsModelTest|EditorAdjustmentSnapshotQmlTest|EditorComparisonControllerTest|EditorMasksPanelQmlTest|AutomationGuiSessionTest|EditorWorkspaceSwitchQmlTest|ApplicationModuleHostLifecycleTest|SimplifiedChineseCatalogTest)\.`.
Initial 111/118 in 536.74 s. Fixed form destruction bindings, test QML type registration,
the translation count and clipped bottom padding observed in desktop captures.
Rebuilt and reran PythonActionsEditorTest, PythonActionsViewsTest, SimplifiedChineseCatalogTest
and the failing workspace case. 27/28 passed in 121.87 s. Before independent review,
117/118, including lifecycle 2/2, translations 12/12 and workspace switch 6/7.

**Independent review.** EditorFollowsManualSidebarToggleAndRendersOnce, line 810,
counted two size submissions per fold instead of one. The isolated run also failed
with the QML from `git archive d73002311 altraw/src/ui/alcedo_main/qml` and the
current C++ binaries. Restored the test path, rebuilt and reproduced with current QML.
The interaction extent can change after the stage size. Both notifications submitted
the same presentation size. Only a stage size or pixel ratio change now updates the
render target. Both notifications still synchronize interaction metrics. The original
test passed unchanged. All seven EditorWorkspaceSwitchQmlTest cases and the production
QML import passed in 204.34 s.

The first desktop check found both Tone extensions below the curve. Moved the insertion
point and checked the actual bounds of the native and registered controls. The desktop
test now drags the registered Inspect card by its grip to the adjustment dock. Two columns
in a floating panel use the native grid width and margins. Both layout tests passed
in 28.04 s. ExportSectionStaysBetweenHdrAndQueueAndLeavesTheRecipeWhenDisabled checked
the actual HDR, processor and Queue bounds at 320 px. The test enabled the processor,
disabled its package and verified its removal from the panel and the draft recipe.

After rebuilding the application, the final run passed 42/42 in 104.51 s with
`^(PythonActionsEditorTest|PythonActionsViewsTest|EditorComparisonControllerTest|EditorInspectCardsModelTest)\.|^ProductionBinaryLoadsQuickQanavaModule$`.

**Install.** Ran the Windows Debug install with --component Unspecified and an absolute
prefix under build/tmp/python-actions/pa4c, then the installed python.exe -I -B with
scripts/python_actions/verify.py. CPython 3.13.18 passed. The installed application
matched the built executable by SHA-256. Among 4,993 files the only manifest.json
was for film print. No fixture marker in installed EXE, Python or JSON files and no
test executable. Both editor packages exist only in the test fixture.

**Review limits.** Desktop tests use production panels in a test window with a Vulkan
session and headless frame sink. Checked wide and narrow captures and measured the
order of the controls against the approved layout. No whole-application visual pass
across themes, full suite, other operating systems, live PyPI or Photoshop run.

**Ownership.** Floating windows
and view scrolling have separate QML owners. EditorWorkspace and the display panel
only host controls. The existing session controller retains page normalization and
selection. The two CMake lists, translation catalog and plan remain shared files.

## PA5

**Portrait Retouch.** Build on PA4c in #1783. Use the approved basic panel
(2027-01-02). The seven actions edit the active version. Exclude observation modes,
automatic blemish detection, feature-specific brushes and combined routines. A combined
routine must first branch from the active commit and check out that new version.
Stop if this fails. A version from the image root would lose the current adjustments.

1. Add the verified package under `plugins/org.altraw.portrait/`. Use the existing rail and
   floating panel. Use two columns where they fit. Keep the existing close and focus behavior.
   Show Local Smooth and Dodge & Burn above Skin area. Default to All Skin. Offer Face Skin
   and Body Skin. Show Natural and Soft, then Brighten and Rosy. Give Even Skin Tone a full row.
   The area affects only these five actions. Keep the same parameters for GUI and SDK calls.
2. The registry checks both language catalogs before publication. Use the application language
   for panel text, choices and the Python action context. Keep identifiers and parameters stable.
   A language change updates the controls without submitting an edit or resetting the area.
   The launcher passes only the current package's messages to the child. Preserve native errors.
3. After acquisition, use nodes.graph to find the active image and one edge into the display
   transform. Reject an ambiguous edge before changing the graph. Check Brush support or the
   installed AI Mask version first. Reject missing or incompatible models before adding a Grade.
4. For Dodge & Burn, insert a serial Grade and a parallel sibling that share the original input.
   Commit both empty brush masks before setting +0.5 and −0.5 EV. Do not create a stroke.
   For Local Smooth apply Soft to one new Grade with an empty brush. In the GUI select Dodge
   or Local Smooth. Start a soft Paint brush at 5% flow for Dodge. Keep Burn selectable.
   Return Grade and mask IDs in both hosts. Do not change tools in headless mode.
   Use 20% flow for Local Smooth. Both brushes start at zero hardness for this session.
   Keep the user's saved brush defaults.

   The maintainer approved an empty row index in both key fields of the existing Brush state.
   Keep the byte layout. Decode that tip as absent only when the row index is empty.
   Reject nonempty coverage with an absent tip. Store no stroke until the first effective release.
   Erasing all coverage after painting keeps the real stroke history. Older builds can reject a
   project with an unpainted Brush.
5. For automatic actions, add one Grade. Wait for masks.add_ai with skin, face_skin or body_skin.
   Apply Natural, Soft or Even Skin Tone through editor.skin_retouch_preset. Brighten and Rosy
   change only their own field. Start Brightness at +15 and Rosiness at 12. Keep all existing Grades,
   masks and history.

Success: rail or SDK → plugins.execute → check resources → insert → mask → adjust → select
the GUI brush when needed → release. On failure report the failed step and stop.
Keep completed edits visible and undoable. Never smooth an unmasked image.

- [x] Use the commands in [Build and evidence](#build-and-evidence). Run PythonActionsHostTest,
  PythonActionsViewsTest, PythonActionsEditorTest and LanguageManagerTest. Check both languages,
  invalid catalogs, stable choices, action messages and unchanged history on language changes.
- [x] Run BrushStoreTest, AutomationNodeCommandsTest, AutomationMaskCommandsTest,
  AutomationGuiSessionTest and PythonActionsPortraitTest. Check zero coverage, no strokes and
  unchanged pixels before painting. Verify that the first stroke changes only its support.
  Check opposite exposure directions, shared inputs, model refusal and the selected GUI tool.
- [x] Use a real portrait to check the five automatic results, Undo and Redo, save, reopen,
  mask IDs and rendered output. Interrupt between Grades and invoke the same action as an Agent.

### PA5 completion record (2027-01-02)

**Delivered.** The verified Portrait Retouch package supplies the seven approved actions.
See [Portrait Retouch](../../../dev/portrait_actions.md) for parameters, translation keys
and the project compatibility limit. The GUI and the headless client use the same script.

**Success path.** Editor rail → floating tool → plugins.execute → Python action → nodes.graph
and masks.capabilities → insert and name Grades → commit the masks → adjust each Grade.
For a GUI brush, the action queues SelectMask through the editor session service. It waits
for the owner to select the requested mask before setting Paint, hardness and flow. The
action then returns the IDs and releases control. The saved brush preferences stay intact.

**Failure path.** A missing display input, ambiguous edge, unavailable brush or incompatible
model stops the action before insertion. A mask failure stops the script before any
adjustment. Stop after insertion leaves the neutral Grade undoable. The first GUI run
showed that the user adapter refused a selection while the action owned control. The
service now accepts the authorized command. User input keeps its existing checks.
A desktop test also exposed a selection reset when Qt replaced the translated choices.
The combo now restores the index from its model after replacing the entries.

**Real photo.** Used Windows Debug, an RTX 3080 Laptop GPU, Vulkan, a portrait CR3 and
the private Python SDK. The host reported AI Mask v2 with v1 and v2 installed together.
The local v2 r1 archive, inventory and all 13 payload files matched their SHA-256 values.
No model files are in the extension. Each row compares the new 900 px long-edge preview
with the previous one. Counts describe this photo only.

| Action | Area | Changed RGB pixels |
| --- | --- | ---: |
| Natural | Face Skin | 116,812 |
| Soft | All Skin | 287,245 |
| Even Skin Tone | Body Skin | 132,848 |
| Brighten | Face Skin | 162,647 |
| Rosy | All Skin | 244,000 |

A second project on the same photo had zero changed pixels after Dodge & Burn and after
Local Smooth. Both projects kept the active version. Undo moved the head and Redo restored
it. After shutdown and reopen, all five AI masks and three empty brushes kept their Grade
and mask IDs. Each reopened render matched the last preview pixel for pixel.

**Checks.** Used the commands below with `$env:LINK='/CGTHREADS:2'` and
`$env:ALTRAW_TEST_DESKTOP='1'`. Built the application, CLI, all test targets in the example,
and the following direct callers, one at a time. Used CTest -N to confirm discovery and
CTest -j 1 for execution.

```powershell
$targets += @('BrushCanonicalSamplerTest','AiModelPackageServiceTest','BrushSessionTest',
              'BrushHistoryTest','BrushTransferTest','BrushControlsTest','PythonActionsRuntimeTest')
$pattern = '^(' + (($targets + 'PythonActionsSdkTest') -join '|') +
           ')\.|^EditorAdjustmentControlQmlTest\..*AdjustmentCombo|^ProductionBinaryLoadsQuickQanavaModule$'
```

Also built EditorAdjustmentControlQmlTest for its combo activation test. The first run
passed 193 of 197 enabled tests in 606.96 s. Three desktop tests exposed a form lookup
during destruction. The translation binding now checks for a live form. The combo test
could not load the reset button because its test engine lacked ShortcutRegistry.
Registered the production type in that harness. Rebuilt both targets. Reran the affected
suites with `^(PythonActionsEditorTest|PythonActionsViewsTest|PythonActionsPortraitTest|LanguageManagerTest)\.|^EditorAdjustmentControlQmlTest\..*AdjustmentCombo|^ProductionBinaryLoadsQuickQanavaModule$`.
All 27 passed in 162.48 s. Across both runs, all 197 enabled checks passed. The public
index test was disabled.

| Check | Evidence |
| --- | --- |
| Desktop | Opened the real rail and panel, selected Face Skin and switched English to Chinese. Selection and history stayed unchanged. Clicked Local Smooth and checked control release and mask selection. |
| Python | Verified translated responses, rejected malformed catalogs and checked interruption, missing models, ambiguous input and absent skin. |
| Brush | Reopened a blank mask, verified no tip, rejected a missing tip with coverage and retained a real tip after erasure. Verified opposite exposure changes within the first stroke and zero pixel change outside it. |
| Installation | Ran `cmd /c scripts\msvc_env.cmd --install build/debug --component Unspecified --prefix "$stage"` under build/tmp/python-actions/portrait. The executable and all five plugin files matched by SHA-256. The installed interpreter passed scripts/python_actions/verify.py with CPython 3.13.18. |

**Review and limits.** The script owns the seven recipes. The shared host owns localization,
control and selection. Brush storage owns the empty representation. The existing settings
and export QML files above 1,000 lines only change label lookup. The other large files are
shared build lists and this plan. No full suite, other OS, release package, external Photoshop
session or live package index. Desktop tests used the production panels with a test window
and Vulkan session. The photo checks used rendered previews. PA6 remains open.

### CI after PA5

The macOS runs for [#1782](https://github.com/zidage/AltRaw/actions/runs/53268468952/job/164963427896)
and [#1783](https://github.com/zidage/AltRaw/actions/runs/53275668229/job/164986389739) reported
18 and 20 failures in PythonActionsHostTest. The temporary root used the macOS alias `/var`.
The registry requires a canonical path. The tests now supply that path and retain all package checks.

Both runs also reported `Busy` in `LostReplyIsReconciledBeforeTheNextWrite`. The history can show
the new mask before the frame completes. The test now waits for the commit and `state.get` to
report an idle session. It sends each edit once and checks the mask ID and history.

Windows Debug combined #1767 with the full stack through PA5. Serial CTest passed all 22 host
and lost-reply checks. The 21 host tests also passed with TEMP and TMP set to a directory
junction. All 285 selected integration checks passed, including the editor and Library views,
portrait actions, brush and repair operations, rendering, memory planning and automation.
These runs used the Windows desktop and Vulkan. They did not include the full suite.

## PA6

**EdgePrint and release.** Add the second production package under `plugins/`.
Register its export section and processor through the manifest. Use PA4c and the PA5 host checks.
Extend ExportRecipe, ExportRecipeBuilder,
ExportService and ImageWriter. Keep the Python implementation outside the writer.

1. Register an optional section with material (industrial, technical, metallic), scan (off,
   reflection, transmission), strength (0–2) and file number. Defaults are technical, reflection,
   1 and on. Show that printed camera data is visible even when EXIF output is off.
   Store the qualified processor ID, parameter format version and values in the recipe.
   Preserve them in presets and retries. Older recipes have the effect off.
2. Validate each enabled target before rendering. Support opaque 8-bit sRGB JPEG and PNG.
   Require at least 600 pixels of resized photo width, supported camera text and positive ISO.
   Reject incompatible HDR, profiles, depths and unavailable processors explicitly.
   The selected dimensions describe the photo inside the frame. The border expands the canvas.
3. Use the existing metadata owner behind library.info. Map camera, ISO and optional exposure fields
   and the source filename stem to EdgePrint. Pass no GPS, serial numbers or original RAW bytes.
   Call the pinned swaths and frame functions without ExifTool. Use the developed image.
4. Let the application supply a narrow image callback to the writer after resize and before
   final dimensions and encoding. Exchange lossless RGB8 files in a private job directory.
   Convert between the writer's float representation and RGB8 only at this boundary.
   Validate the returned file, format and dimensions. Compute side = round(width × 0.021)
   and band = round((width + 2 × side) × 0.058) with Python rounding.
   Pass the expanded image to the normal encoder once. Keep ICC, metadata, naming and collisions.
5. Verify both installed extensions without a network connection. Build the release wheel once.
   Check a clean install from that artifact before merge. Publish that wheel to PyPI with 0.4.0.
   Check the published version and record its URL and hash in the release evidence.
   Do not make PR verification depend on an already published release.

Success: submit recipe → exclusive export → suspend editor → render → resize → frame →
encode → verify → commit → restore editor → release. Disabled recipes skip the callback.
Failure: missing data, child failure, invalid dimensions, cancellation or write error →
discard temporary files → restore → report the failed stage in the existing queue row.
Never publish an unframed substitute. Retain successful outputs of other photos.

- [ ] Run ExportRecipeTest, ExportRecipeBuilderTest, ExportQueueTest, ExportServiceTest,
  AutomationExportE2ETest and PythonActionsEdgePrintTest. Run the 11 upstream tests.
- [ ] Inspect a real JPEG and PNG. Verify rounded corners, unchanged interior before encoding,
  camera text, histogram, dimensions and ICC. Check EXIF off and file number off.
  Test two photos, preset reload, old recipes, retry, wrong output size, missing camera data,
  Stop and the full export lock. Verify the release wheel against a packaged host.

Completion record: pending.

## Build and evidence

Use the Windows wrapper from the repository root. Set `$targets` to the test names in the
current phase. This example selects PA5. Build one target at a time and limit linker threads.
Use the matching platform preset on other release systems. Use [the build guide](../../../dev/build_and_test.md)
for install and package checks in PA1 and PA6. Do not start the full suite.

```powershell
$targets = @('PythonActionsHostTest','PythonActionsViewsTest','PythonActionsEditorTest',
             'LanguageManagerTest','BrushStoreTest','AutomationNodeCommandsTest','AutomationMaskCommandsTest',
             'AutomationGuiSessionTest','PythonActionsPortraitTest')
cmd /c scripts\msvc_env.cmd --preset win_debug
if ($LASTEXITCODE) { throw 'Configure failed' }
foreach ($target in (@('alcedo_main','alcedo_cli') + $targets)) {
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --target $target --parallel 4
    if ($LASTEXITCODE) { throw $target }
}
$env:PATH = "$PWD/build/debug/vcpkg_installed/x64-windows/debug/bin;$env:PATH"
$pattern = '^(' + ($targets -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --output-on-failure
```

Confirm discovery for each target. Use C++ owner tests for state changes and a real desktop
for input. Keep temporary work under `build/tmp/python-actions/`. Record evidence before cleanup.

| Release check | Required observation |
| --- | --- |
| PA1 + PA3 | Installed host runs offline. External wheel connects without changing system Python. |
| PA4a–PA4c | A new test package supplies views and commands without shell changes. Disabling it removes every entry. |
| PA2 + PA4c + PA5 | One action controls the photo. Other writers fail. Stop preserves completed edits. |
| PA2 + PA4c + PA6 | Export excludes all other writers until restore. No failed job publishes a substitute. |
| PA3 + PA5 + PA6 | GUI and SDK use the same commands, parameters, recipe and errors. |

Replace each pending record with date, revision, actual diff, behavior, success and failure paths,
commands, exit codes, discovered and passed counts, failures, skips, manual observations and evidence.
Record unavailable platforms and defects in #1781. Update #1781 and the assigned PR body after each phase.
