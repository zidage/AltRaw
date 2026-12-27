import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Layers presents the committed graph in processing order. Folds are local to a layout.
// The same controller and Mask editor own edits and selection in both views.
Item {
    id: root
    objectName: "editorMaskGroupsPageBody"

    property var theme: null
    property var editorSession: null
    property var nodeController: null
    property var nodeLayoutStore: null

    readonly property var maskCreation: root.editorSession ? root.editorSession.maskCreation : null
    readonly property var aiMaskTool: typeof appModules !== "undefined" && appModules
                                      ? appModules.aiMaskTool : null
    readonly property var maskThumbnails: root.nodeController ? root.nodeController.maskThumbnails
                                                              : null

    property var groupsModel: []
    property var allRows: []
    property string problem: ""
    readonly property bool blocked: graphReady && problem.length > 0
    readonly property real indent: Math.min(hasPriority ? appTheme.layerIconHitSize : appTheme.collectionsTreeIndentStep,
        Math.max(0, (groupsList.width - 7 * appTheme.layerIconHitSize)
                 / (2 * Math.max(1, depth))))
    property bool branchRefused: false
    property bool hasPriority: false
    property int depth: 0
    property bool serial: false
    property bool ready: false

    function folded(key) { return !!nodeLayoutStore?.mixerFolded(key) }

    function filterRows() {
        groupsList.captureScrollBeforeReset()
        groupsList.cancelGroupDrag()
        groupsModel = allRows.filter(row => !row.path?.some(input => folded(input.mixerKey)))
        groupsList.restoreScrollAfterReset()
    }

    function toggleMixer(row) {
        nodeLayoutStore.setMixerFolded(row.key, !folded(row.key))
        filterRows()
        Qt.callLater(focusById, row.nodeId, "")
    }

    function focusById(id, mask) {
        const i = groupsModel.findIndex(r => r.kind !== "reference" && r.nodeId === id)
        if (!groupsList || i < 0 || blocked) return
        const m = mask ? (groupsModel[i].masks || []).findIndex(r => r.maskId === mask) : -1
        focusRow(i, m)
    }

    function revealOwner(id, focus) {
        if (!ready || !id) return
        const owner = allRows.find(r => r.nodeId === id && r.kind !== "reference")
        if (!owner) return
        let changed = false
        for (const input of (owner.path || [])) {
            if (folded(input.mixerKey)) {
                nodeLayoutStore.setMixerFolded(input.mixerKey, false)
                changed = true
            }
        }
        if (changed) filterRows()
        Qt.callLater(function() {
            // A grip can take focus before the queued page-open reveal runs.
            if (!groupsList || id !== root.selectedNodeId ||
                    root.Window.window?.activeFocusItem?.objectName === "editorLayerInputGrip") return
            if (focus) {
                const mask = root.selectedMaskNodeId === id ? root.selectedMaskId : ""
                if (mask) root.nodeLayoutStore?.setDrawerOpen(id, true)
                root.focusById(id, mask)
            }
            const i = root.groupsModel.findIndex(r => r.nodeId === id && r.kind !== "reference")
            if (i < 0) return
            const item = groupsList.itemAtIndex(i)
            if (!item) groupsList.positionViewAtIndex(i, ListView.Contain)
            else root.ensureItemVisible(item)
            root.revealSelectedMask()
        })
    }

    function canMove(a, b) {
        return !!a?.segment && a.segment === b?.segment
    }

    readonly property color colText: theme ? theme.colText : appTheme.textColor
    readonly property color colMuted: theme ? theme.colTextMuted : appTheme.textMutedColor
    readonly property color colCardSurface: theme ? theme.colCardSurface : appTheme.cardSurfaceColor
    readonly property color colCardBorder: theme ? theme.colCardBorder : appTheme.cardBorderColor

    readonly property string sessionStateName: root.editorSession
            ? String(root.editorSession.sessionState || "")
            : ""
    readonly property bool graphReady: root.nodeController && root.nodeController.hasSnapshot
    readonly property bool graphLoading: !root.graphReady
            && (root.sessionStateName === "Loading"
                || root.sessionStateName === "Acquiring"
                || root.sessionStateName === "Switching")
    readonly property bool noImage: !root.graphReady && !root.graphLoading
    readonly property bool incompleteDraft: root.nodeController
            && root.nodeController.incompleteDraft
    readonly property bool structureEditable: root.graphReady && !root.blocked
            && root.nodeController && root.nodeController.canEditMaskGroupStructure

    // One accurate reason per blocking state; surfaces on disabled tooltips
    // and the draft notice.
    readonly property string structureDisabledReason: {
        if (root.blocked) return unavailableText.text
        if (!root.nodeController || !root.graphReady) {
            return qsTr("Open an image to edit Layers")
        }
        if (root.nodeController.incompleteDraft) {
            return root.nodeController.incompleteDraftInstruction.length > 0
                   ? root.nodeController.incompleteDraftInstruction
                   : qsTr("Finish the node graph first")
        }
        if (root.nodeController.commandActive) {
            return qsTr("Updating node graph")
        }
        if (root.editorSession && !root.editorSession.canEdit) {
            return qsTr("The session is not editable")
        }
        return ""
    }

    readonly property string selectedNodeId: root.nodeController
            ? String(root.nodeController.selectedNodeId || "")
            : ""
    readonly property string selectedMaskId: root.maskCreation
            ? String(root.maskCreation.selectedMaskId || "")
            : ""
    // Mask ids are unique only within a group, so selection matches on the
    // (owner node, mask) pair.
    readonly property string selectedMaskNodeId: root.maskCreation
            ? String(root.maskCreation.selectedMaskNodeId || "")
            : ""

    // Rail rule: status text and scroll offset live outside the Loader so
    // page switches restore both.
    readonly property string statusMessage: root.nodeController
            ? String(root.nodeController.lastError || "")
            : ""
    readonly property real listContentY: groupsList ? groupsList.contentY : 0

    function restoreListContentY(y) {
        if (!groupsList) {
            return
        }
        groupsList.restoringContentY = true
        groupsList.preservedContentY = Math.max(0, Number(y || 0))
        Qt.callLater(function () {
            if (!groupsList) {
                return
            }
            var maxY = Math.max(0, groupsList.contentHeight - groupsList.height)
            groupsList.contentY = Math.max(0, Math.min(groupsList.preservedContentY, maxY))
            groupsList.restoringContentY = false
            root.revealOwner(root.selectedNodeId, true)
        })
    }

    function refreshGroupsModel() {
        // A row move replaces the delegates. Restore keyboard focus by identity.
        const focused = root.Window.window ? root.Window.window.activeFocusItem : null
        const focusedMask = focused && focused.objectName === "editorMaskGroupMaskRow"
                            ? focused.maskId : ""
        const focusedGrade = focusedMask || focused?.objectName === "editorMaskGroupHeader"
                           ? focused.nodeId : ""
        branchRefused = false
        const view = graphReady ? nodeController.layerPresentation() : {}
        problem = view.problem || ""
        serial = !!view.serial
        const inputKey = focused?.objectName === "editorLayerInputGrip" ? focused.inputKey : ""
        allRows = view.rows || []
        hasPriority = allRows.some(row => row.kind === "layer")
        depth = allRows.reduce((n, row) => Math.max(n, row.path?.length || 0), 0)
        filterRows()
        if (focusedGrade) Qt.callLater(focusById, focusedGrade, focusedMask)
        else if (inputKey) Qt.callLater(restoreInputFocus, inputKey)
        else if (ready) revealOwner(selectedNodeId, false)
    }

    function restoreInputFocus(key) {
        if (!groupsList || blocked) return
        const i = groupsModel.findIndex(row => row.path?.some(p => p.key === key))
        if (i < 0) return
        groupsList.forceLayout()
        if (!groupsList.itemAtIndex(i)) groupsList.positionViewAtIndex(i, ListView.Contain)
        const row = groupsList.itemAtIndex(i)
        if (!row) return
        ensureItemVisible(row)
        row.focusInput(row.path.findIndex(p => p.key === key))
    }

    function groupExpanded(nodeId) {
        return !root.nodeLayoutStore || root.nodeLayoutStore.drawerOpen(nodeId)
    }

    function hasBrushMask(masks) {
        for (let i = 0; i < masks.length; ++i) {
            if (masks[i].sourceKind === "brush")
                return true
        }
        return false
    }

    function groupOwnsMask(groupRow, maskId) {
        if (!groupRow || maskId.length === 0 || !groupRow.masks) {
            return false
        }
        if (root.selectedMaskNodeId.length > 0
                && String(groupRow.nodeId || "") !== root.selectedMaskNodeId) {
            return false
        }
        for (var i = 0; i < groupRow.masks.length; ++i) {
            const mask = groupRow.masks[i]
            if (mask && String(mask.maskId || "") === maskId) {
                return true
            }
        }
        return false
    }

    function ownerGroupIndexForMask(maskId) {
        for (var i = 0; i < root.groupsModel.length; ++i) {
            if (root.groupOwnsMask(root.groupsModel[i], maskId)) {
                return i
            }
        }
        return -1
    }

    function maskIdAt(groupIndex, maskIndex) {
        if (groupIndex < 0 || groupIndex >= root.groupsModel.length) {
            return ""
        }
        var masks = root.groupsModel[groupIndex].masks
        if (!masks || maskIndex < 0 || maskIndex >= masks.length) {
            return ""
        }
        return String(masks[maskIndex].maskId || "")
    }

    function focusRow(groupIndex, maskIndex) {
        if (blocked || !groupsList) {
            return false
        }
        var delegate = groupsList.itemAtIndex(groupIndex)
        if (!delegate) {
            // Keyboard navigation may target a row outside the cache window;
            // bring it into view first, then focus the fresh delegate.
            groupsList.positionViewAtIndex(groupIndex, ListView.Contain)
            delegate = groupsList.itemAtIndex(groupIndex)
        }
        if (!delegate) {
            return false
        }
        if (maskIndex < 0) {
            ensureItemVisible(delegate)
            delegate.focusHeader()
            return true
        }
        var row = delegate.maskRowAt(maskIndex)
        if (!row) {
            return false
        }
        row.forceActiveFocus(Qt.TabFocusReason)
        return true
    }

    // Logical row order: group header (-1) then its visible Mask rows, then the
    // next group header. Collapsed groups contribute only their header.
    function navigateRow(groupIndex, maskIndex, delta) {
        var count = root.groupsModel.length
        if (count === 0 || groupIndex < 0 || groupIndex >= count) {
            return
        }
        var g = groupIndex
        var m = maskIndex
        while (true) {
            if (delta > 0) {
                var group = root.groupsModel[g]
                var maskCount = group.masks ? group.masks.length : 0
                if (root.groupExpanded(String(group.nodeId || "")) && m + 1 < maskCount) {
                    m += 1
                } else {
                    g += 1
                    m = -1
                }
            } else {
                if (m > 0) {
                    m -= 1
                } else if (m === 0) {
                    m = -1
                } else {
                    g -= 1
                    if (g < 0) {
                        return
                    }
                    var prev = root.groupsModel[g]
                    var prevCount = prev.masks ? prev.masks.length : 0
                    m = root.groupExpanded(String(prev.nodeId || "")) && prevCount > 0
                        ? prevCount - 1
                        : -1
                }
            }
            if (g >= count) {
                return
            }
            if (root.focusRow(g, m)) {
                return
            }
        }
    }

    // Minimal positioning: only scroll when the target is outside the visible
    // window; a visible middle row must not jump on selection.
    function ensureItemVisible(item) {
        if (!item || !groupsList) {
            return
        }
        var top = item.mapToItem(groupsList.contentItem, 0, 0).y
        var bottom = top + item.height
        if (top < groupsList.contentY) {
            groupsList.contentY = Math.max(0, top - appTheme.spaceXs)
        } else if (bottom > groupsList.contentY + groupsList.height) {
            groupsList.contentY = Math.min(
                        Math.max(0, groupsList.contentHeight - groupsList.height),
                        bottom - groupsList.height + appTheme.spaceXs)
        }
    }

    function revealSelectedMask() {
        var maskId = root.selectedMaskId
        if (maskId.length === 0) {
            return
        }
        var ownerIndex = root.ownerGroupIndexForMask(maskId)
        if (ownerIndex < 0) {
            return
        }
        var owner = root.groupsModel[ownerIndex]
        var ownerId = String(owner.nodeId || "")
        if (root.nodeLayoutStore && !root.nodeLayoutStore.drawerOpen(ownerId)) {
            root.nodeLayoutStore.setDrawerOpen(ownerId, true)
        }
        var maskIndex = -1
        if (owner.masks) {
            for (var i = 0; i < owner.masks.length; ++i) {
                if (String(owner.masks[i].maskId || "") === maskId) {
                    maskIndex = i
                    break
                }
            }
        }
        Qt.callLater(function () {
            if (!groupsList) {
                return
            }
            var delegate = groupsList.itemAtIndex(ownerIndex)
            if (!delegate) {
                return
            }
            var row = maskIndex >= 0 ? delegate.maskRowAt(maskIndex) : null
            root.ensureItemVisible(row !== null ? row : delegate)
        })
    }

    function selectGroup(nodeId) {
        if (root.blocked || !root.nodeController || String(nodeId).length === 0) {
            return
        }
        root.nodeController.selectNode(nodeId)
    }

    function selectMaskFromGroup(nodeId, maskId) {
        if (!root.maskCreation || String(maskId).length === 0) {
            return
        }
        // Select the owning Grade first: it finishes any open Mask edit on
        // another group before the new selection lands on this Mask.
        root.selectGroup(nodeId)
        root.maskCreation.selectMask(nodeId, maskId)
        // An AI Mask row only selects the Mask; "Edit AI Mask" opens its edit (#564).
    }

    function removeMaskFromGroup(nodeId, maskId) {
        if (!root.maskCreation || String(maskId).length === 0) {
            return
        }
        root.selectGroup(nodeId)
        root.maskCreation.removeMask(nodeId, maskId)
    }

    function toggleGroupLock(nodeId, locked) {
        if (!root.nodeController) {
            return
        }
        root.nodeController.setColorGradeDeletionProtected(nodeId, locked)
    }

    // A hidden Color Grade keeps its parameters, Masks, and place on the
    // backbone; the next render leaves its effect out.
    function setGroupVisible(nodeId, visible) {
        if (!root.nodeController) {
            return
        }
        root.nodeController.setColorGradeEnabled(nodeId, visible)
    }

    function removeGroup(nodeId) {
        if (!root.nodeController) {
            return
        }
        root.nodeController.removeMaskGroup(nodeId)
    }

    function moveGrade(from, to) {
        branchRefused = false
        if (!structureEditable || from === to) return
        const a = groupsModel[from]
        const b = groupsModel[to]
        if (!canMove(a, b)) {
            branchRefused = !serial
            if (a) focusById(a.nodeId, "")
            return
        }
        focusById(a.nodeId, "")
        nodeController.moveMaskGroupToIndex(a.nodeId, b.gradeIndex)
    }

    function addMaskGroup() {
        if (!root.structureEditable) {
            return
        }
        root.nodeController.insertMaskGroupAtTop()
    }

    Connections {
        target: root.nodeController
        function onLastErrorChanged() { root.branchRefused = false }
        // Both signals can describe one publication. Read the committed pair once.
        function onMaskGroupsChanged() { Qt.callLater(root.refreshGroupsModel) }
        function onSnapshotChanged() { Qt.callLater(root.refreshGroupsModel) }
    }

    onSelectedNodeIdChanged: revealOwner(selectedNodeId, false)

    Connections {
        target: root.nodeLayoutStore
        function onLayerLayoutChanged() {
            root.restoreListContentY(root.nodeLayoutStore.layerScroll())
            root.filterRows()
        }
    }

    // Reveal runs once per newly selected Mask — not on every
    // maskCreationChanged (parameter drags must not pull the viewport back).
    property string _lastRevealedMaskId: ""

    Connections {
        target: root.maskCreation
        function onMaskCreationChanged() {
            const selectionKey = root.selectedMaskNodeId + "/" + root.selectedMaskId
            if (selectionKey === root._lastRevealedMaskId) {
                return
            }
            root._lastRevealedMaskId = selectionKey
            root.revealSelectedMask()
        }
    }

    Component.onCompleted: {
        refreshGroupsModel()
        ready = true
        revealOwner(selectedNodeId, false)
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: appTheme.spaceSm
        spacing: appTheme.spaceXs

        RowLayout {
            objectName: "editorMaskGroupsPanelHeader"
            Layout.fillWidth: true
            spacing: appTheme.spaceSm

            Label {
                objectName: "editorMaskGroupsPanelTitle"
                Layout.fillWidth: true
                text: qsTr("Layers")
                color: root.colText
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeSection
                font.weight: appTheme.fontWeightHeading
                wrapMode: Text.WordWrap
                Accessible.role: Accessible.StaticText
                Accessible.name: qsTr("Layers")
            }

            EditorGraphViewSwitch { session: root.editorSession }

            IconActionButton {
                id: addButton
                objectName: "editorMaskGroupsAddButton"
                compact: true
                enabled: root.structureEditable
                iconSrc: "qrc:/panel_icons/plus.svg"
                iconColorDefault: root.colMuted
                iconColorMuted: root.colMuted
                fillIdle: root.colCardSurface
                fillHover: appTheme.buttonHoveredFillColor
                fillPressed: appTheme.buttonPressedFillColor
                fillSelected: appTheme.buttonSelectedFillColor
                focusRingColor: root.colText
                actionName: qsTr("Add Grade before DRT/Post")
                toolTipText: enabled ? actionName : root.structureDisabledReason
                onClicked: root.addMaskGroup()
            }
        }

        ColumnLayout {
            objectName: "editorMaskGroupsDraftNotice"
            Layout.fillWidth: true
            spacing: appTheme.spaceXs
            visible: !root.blocked && root.incompleteDraft

            Label {
                objectName: "editorMaskGroupsDraftInstruction"
                Layout.fillWidth: true
                text: root.nodeController ? root.nodeController.incompleteDraftInstruction : ""
                color: root.colMuted
                wrapMode: Text.WordWrap
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeCaption
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }

            Repeater {
                objectName: "editorMaskGroupsDraftLocateRepeater"
                model: root.nodeController ? root.nodeController.unfinishedDraftNodeIds : []

                IconActionButton {
                    objectName: "editorMaskGroupsDraftLocateButton"
                    compact: true
                    iconSrc: "qrc:/panel_icons/nodes.svg"
                    iconColorDefault: root.colMuted
                    iconColorMuted: root.colMuted
                    fillIdle: root.colCardSurface
                    fillHover: appTheme.buttonHoveredFillColor
                    fillPressed: appTheme.buttonPressedFillColor
                    focusRingColor: root.colText
                    actionName: qsTr("Locate unfinished node %1 in Nodes")
                              .arg(index + 1)
                    onClicked: {
                        if (root.nodeController) {
                            root.nodeController.locateNodeInGraph(String(modelData))
                        }
                    }
                }
            }
        }

        AlertBadge {
            objectName: "editorMaskGroupsCommandError"
            text: root.blocked ? "" : root.branchRefused
                  ? qsTranslate("altraw::ui::EditorNodeController", "Choose a single branch in Layers")
                  : root.statusMessage
        }

        Item {
            objectName: "editorMaskGroupsListWell"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true

            Rectangle {
                anchors.fill: parent
                radius: appTheme.controlRadiusSmall
                color: appTheme.bgBaseColor
                border.width: 1
                border.color: root.colCardBorder
            }

            ListView {
                id: groupsList
                objectName: "editorMaskGroupsList"
                anchors.fill: parent
                anchors.margins: appTheme.spaceSm
                clip: true
                enabled: root.graphReady && !root.blocked
                model: root.groupsModel
                spacing: appTheme.spaceXs
                boundsBehavior: Flickable.StopAtBounds
                reuseItems: true

                // Same scroll-preservation rule as the history list: a
                // projection rebuild reassigns the model, which must not pin
                // the viewport back to the top while the selection is visible.
                property real preservedContentY: 0
                property bool restoringContentY: false

                // Drag reorder state. groupPointerIndex is the row currently
                // holding the pointer (disables flick immediately on press).
                // groupDragSourceIndex / groupDragSlot are only set once the
                // card actually moves; -1 means no drag is in progress.
                property int groupPointerIndex: -1
                property int groupDragSourceIndex: -1
                property int groupDragSlot: -1
                interactive: groupPointerIndex < 0

                // A target row represents the entire input at the depth of the pressed handle.
                function dragInput(row, input, depth, point, drop) {
                    const pos = row.mapToItem(contentItem, point.x, point.y)
                    const hit = pos.x >= 0 && pos.x < width && pos.y >= contentY && pos.y < contentY + height
                              ? indexAt(pos.x, pos.y) : -1
                    const target = root.groupsModel[hit]?.path?.[depth]
                    groupDragSlot = -1
                    if (drop) {
                        if (hit >= 0 && root.structureEditable)
                            root.nodeController.moveLayerInput(input.owner, input.port,
                                                               target?.owner || "", target?.port || "")
                        return
                    }
                    if (target?.owner !== input.owner || target.key === input.key) return
                    let slot = hit
                    if (hit < row.index) {
                        while (root.groupsModel[slot - 1]?.path?.[depth]?.key === target.key) --slot
                    } else {
                        while (root.groupsModel[slot]?.path?.[depth]?.key === target.key) ++slot
                    }
                    groupDragSlot = slot
                }

                function beginGroupDrag(index) {
                    groupDragSourceIndex = index
                    groupDragSlot = index
                }

                function updateGroupDrag(y) {
                    const rows = root.groupsModel
                    const from = groupDragSourceIndex
                    let first = from, last = from
                    while (root.canMove(rows[from], rows[first - 1])) --first
                    while (root.canMove(rows[from], rows[last + 1])) ++last
                    const start = itemAtIndex(first)
                    const end = itemAtIndex(last)
                    if (!root.serial && ((start && y < start.y - spacing / 2)
                            || (end && y > end.y + end.height + spacing / 2))) {
                        groupDragSlot = -1
                        return
                    }
                    let slot = first
                    for (let i = first; i <= last; ++i) {
                        const item = itemAtIndex(i)
                        if (!item) continue
                        if (y < item.y + item.height / 2) { slot = i; break }
                        slot = i + 1
                    }
                    groupDragSlot = slot
                }

                function noteGroupPointer(index, pressed) {
                    groupPointerIndex = pressed ? index : -1
                }

                function cancelGroupDrag() {
                    groupPointerIndex = -1
                    groupDragSourceIndex = -1
                    groupDragSlot = -1
                }

                function finishGroupDrag(index, y) {
                    if (index !== groupDragSourceIndex) return
                    updateGroupDrag(y)
                    const slot = groupDragSlot
                    cancelGroupDrag()
                    root.moveGrade(index, slot > index ? slot - 1 : slot)
                }

                // Hairline position for the current insertion boundary: the gap
                // between rows slot-1 and slot, centered on the list spacing.
                // Boundary slots clamp into the content rect — the ideal gap
                // position sits half a spacing outside the first/last card,
                // which the ListView clip would hide entirely.
                function groupDropIndicatorY() {
                    var maxY = Math.max(0, contentHeight - 2)
                    var slot = groupDragSlot
                    if (slot <= 0) {
                        var first = itemAtIndex(0)
                        return Math.max(0, Math.min(maxY,
                            first ? first.y - spacing / 2 - 1 : 0))
                    }
                    var previous = itemAtIndex(slot - 1)
                    if (previous) {
                        return Math.max(0, Math.min(maxY,
                            previous.y + previous.height + spacing / 2 - 1))
                    }
                    return maxY
                }

                onContentYChanged: {
                    if (!restoringContentY) {
                        preservedContentY = contentY
                        if (root.ready) root.nodeLayoutStore?.setLayerScroll(contentY)
                    }
                }

                function captureScrollBeforeReset() {
                    if (!restoringContentY) {
                        preservedContentY = contentY
                    }
                    restoringContentY = true
                }

                function restoreScrollAfterReset() {
                    restoringContentY = true
                    Qt.callLater(function () {
                        if (!groupsList) {
                            return
                        }
                        var maxY = Math.max(0, groupsList.contentHeight - groupsList.height)
                        groupsList.contentY = Math.max(
                                    0, Math.min(groupsList.preservedContentY, maxY))
                        groupsList.restoringContentY = false
                    })
                }

                delegate: EditorMixerGroupRow {
                    id: occurrence
                    required property var modelData
                    required property int index
                    width: groupsList.width
                    entry: modelData
                    preceding: root.groupsModel[index - 1]?.path || []
                    selected: nodeId === root.selectedNodeId
                    folded: mixer && root.folded(entry.key)
                    indent: root.indent
                    editable: root.structureEditable
                    onMoveInput: (input, target) => root.nodeController.moveLayerInput(
                                    input.owner, input.port, input.owner, target)
                    onDragInput: (input, depth, point, drop) =>
                        groupsList.dragInput(occurrence, input, depth, point, drop)
                    onCancelInput: groupsList.cancelGroupDrag()
                    onToggle: root.toggleMixer(entry)
                    onSelectOwner: {
                        root.selectGroup(nodeId)
                        if (reference) root.revealOwner(nodeId, true)
                    }
                    onNavigate: step => root.navigateRow(index, -1, step)
                    gradeComponent: EditorMaskGroupDelegate {
                        readonly property var gradeRow: occurrence.entry
                        readonly property int rowIndex: occurrence.index
                        listY: occurrence.y
                        nodeId: gradeRow.nodeId
                        displayName: gradeRow.displayName
                        groupEnabled: gradeRow.enabled
                        detached: gradeRow.detached === true
                        showDetachedCaption: detached
                                             && (rowIndex === 0
                                                 || !root.groupsModel[rowIndex - 1]?.detached)
                        deletionProtected: gradeRow.deletionProtected === true
                        masks: gradeRow.masks
                        selectedMaskId: ownerActive ? root.selectedMaskId : ""
                        ownerActive: root.groupOwnsMask(gradeRow, root.selectedMaskId)
                        selected: nodeId.length > 0 && nodeId === root.selectedNodeId
                                  && !ownerActive
                        // drawerRevision is the re-evaluation dependency for the
                        // drawerOpen() call; see EditorNodeLayoutStore.
                        expanded: root.nodeLayoutStore
                                  ? (root.nodeLayoutStore.drawerRevision >= 0
                                     && root.nodeLayoutStore.drawerOpen(nodeId))
                                  : true
                        actionsEnabled: root.structureEditable
                        actionsDisabledReason: root.structureDisabledReason
                        reorderEnabled: root.structureEditable && !detached
                                        && (root.canMove(gradeRow, root.groupsModel[rowIndex - 1])
                                            || root.canMove(gradeRow, root.groupsModel[rowIndex + 1]))
                        textColor: root.colText
                        mutedColor: root.colMuted
                        hoverColor: appTheme.hoverColor
                        cardSurfaceColor: root.colCardSurface
                        cardBorderColor: root.colCardBorder
                        selectionOutlineColor: appTheme.graphSelectionOutlineColor
                        selectionOutlineWidth: appTheme.graphSelectionOutlineWidth
                        maskThumbnails: root.maskThumbnails

                        onHeaderClicked: {
                            // Returning to a Brush grade selects the node. A second click on
                            // the active header explicitly requests the combined coverage.
                            const preview = !root.hasBrushMask(masks)
                                            || (selected && !root.maskCreation?.maskControlsActive)
                            root.selectGroup(nodeId)
                            if (preview)
                                root.nodeController.previewMaskGroup(nodeId)
                            else if (root.maskCreation?.maskControlsActive)
                                root.maskCreation.finishBody()
                        }
                        onMaskEditRequested: function (maskId, code, destination) {
                            root.nodeController.editMaskRow(nodeId, maskId, code, destination)
                        }
                        onExpansionToggled: function (nextExpanded) {
                            if (root.nodeLayoutStore) {
                                root.nodeLayoutStore.setDrawerOpen(nodeId, nextExpanded)
                            }
                        }
                        onVisibilityClicked: root.setGroupVisible(nodeId, !groupEnabled)
                        onLockClicked: root.toggleGroupLock(nodeId, !deletionProtected)
                        onDeleteClicked: root.removeGroup(nodeId)
                        onReorderDragStarted: groupsList.beginGroupDrag(rowIndex)
                        onReorderDragMoved: function (contentY) {
                            groupsList.updateGroupDrag(contentY)
                        }
                        onReorderDropped: function (contentY) {
                            groupsList.finishGroupDrag(rowIndex, contentY)
                        }
                        onReorderPressChanged: function (pressed) {
                            groupsList.noteGroupPointer(rowIndex, pressed)
                        }
                        onReorderCanceled: groupsList.cancelGroupDrag()
                        onReorderStepRequested: function (delta) {
                            root.moveGrade(rowIndex, rowIndex + delta)
                        }
                        onMaskClicked: function (maskIndex) {
                            root.selectMaskFromGroup(nodeId, root.maskIdAt(rowIndex, maskIndex))
                        }
                        onMaskDeleteClicked: function (maskIndex) {
                            root.removeMaskFromGroup(nodeId, root.maskIdAt(rowIndex, maskIndex))
                        }
                        onMaskNavigateUp: function (maskIndex) {
                            root.navigateRow(rowIndex, maskIndex, -1)
                        }
                        onMaskNavigateDown: function (maskIndex) {
                            root.navigateRow(rowIndex, maskIndex, 1)
                        }
                        onHeaderNavigate: delta => root.navigateRow(rowIndex, -1, delta)
                    }
                }

                // Drop-slot hairline: tracks groupDragSlot while a card is
                // dragged. Lives in the content item so it scrolls with rows.
                Rectangle {
                    id: dropIndicator
                    objectName: "editorMaskGroupDropIndicator"
                    z: 3
                    width: groupsList.width
                    height: 2
                    radius: 1
                    color: appTheme.accentColor
                    visible: groupsList.groupDragSlot >= 0
                    y: groupsList.groupDropIndicatorY()
                }
            }

            Rectangle {
                objectName: "editorLayersUnavailable"
                anchors.fill: parent
                visible: root.blocked
                color: appTheme.buttonIdleFillColor
                radius: appTheme.controlRadiusSmall
                Label {
                    id: unavailableText
                    anchors.fill: parent
                    anchors.margins: appTheme.spaceMd
                    text: qsTr("Layers cannot show all connections at %1 in order. Use Nodes to edit this graph.").arg(root.problem)
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    color: root.colText
                    font.family: appTheme.uiFontFamily
                    font.pixelSize: appTheme.fontSizeBody
                    Accessible.name: text
                }
            }

            Label {
                objectName: "editorMaskGroupsEmptyState"
                anchors.fill: parent
                anchors.margins: appTheme.spaceLg
                visible: root.noImage
                text: qsTr("Select an image to edit Layers")
                color: root.colMuted
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeBody
                Accessible.role: Accessible.StaticText
                Accessible.name: qsTr("Select an image to edit Layers")
            }

            Label {
                objectName: "editorMaskGroupsLoadingState"
                anchors.fill: parent
                anchors.margins: appTheme.spaceLg
                visible: root.graphLoading
                text: qsTr("Loading Layers")
                color: root.colMuted
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeBody
                Accessible.role: Accessible.StaticText
                Accessible.name: qsTr("Loading Layers")
            }

            Label {
                objectName: "editorMaskGroupsNoGroups"
                anchors.fill: parent
                anchors.margins: appTheme.spaceLg
                visible: root.graphReady && !root.blocked && root.groupsModel.length === 0 && !root.incompleteDraft
                text: qsTr("No Layers")
                color: root.colMuted
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeBody
                Accessible.role: Accessible.StaticText
                Accessible.name: qsTr("No Layers")
            }
        }
    }
}
