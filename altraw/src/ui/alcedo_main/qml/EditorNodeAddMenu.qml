//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls

// Keep only product IDs across a popup. All positions are in the graph until popup placement.
AppContextMenu {
    id: addMenu
    objectName: "editorNodesNodeMenu"
    required property bool editingTool
    required property var layoutStore
    required property var controller
    required property var adapter
    required property Item view
    required property string identity
    property string origin: ""
    property string anchorId: ""
    property var edge: ({})
    property var placement: null
    readonly property bool writable: !editingTool && controller?.canAddColorGrade === true
    readonly property bool editingGrade: origin === "node" && controller
        && (controller.selectedNodeKind === "colorGrade" || controller.selectedNodeCount > 1)
    readonly property bool mixer: origin === "node" && controller?.selectedNodeCount === 1
        && ["parallelMixer", "layerMixer"].includes(controller.selectedNodeKind)
    readonly property var actions: [
        {command: "nodes.addSerial", icon: "adjustments", label: qsTr("Add Color Grade")},
        {command: "nodes.addParallel", icon: "columns-3", label: qsTr("Add Parallel Mixer")},
        {command: "nodes.addLayer", icon: "nodes", label: qsTr("Add Layer Mixer")}
    ]
    readonly property var drawers: controller?.maskGroups.filter(group => group.masks.length) ?? []
    function canSetDrawers(open) {
        if (!layoutStore) return false
        const revision = layoutStore.drawerRevision
        return drawers.some(group => layoutStore.drawerOpen(group.nodeId) !== open)
    }
    function setDrawers(open) {
        for (const group of drawers) layoutStore.setDrawerOpen(group.nodeId, open)
    }

    signal renameRequested()
    signal deleteRequested()
    signal fitRequested()

    fitRowWidth: true
    margins: appTheme.spaceXs
    onIdentityChanged: if (visible) close()
    onClosed: if (view.visible) view.forceActiveFocus()

    function showAt(where, hit, point) {
        if (visible) return
        origin = where
        anchorId = hit.node || ""
        edge = hit.source ? hit : ({})
        placement = where === "canvas" ? view.containerItem.mapFromItem(null, point) : null
        popup(parent.mapFromItem(null, point))
    }
    function runKey(command) {
        if (writable && controller.addManualNode(command, null))
            Qt.callLater(view.revealNewNode)
    }

    Instantiator {
        model: addMenu.actions
        delegate: AppIconMenuItem {
            required property var modelData
            objectName: modelData.command
            text: modelData.label
            iconSrc: "qrc:/panel_icons/" + modelData.icon + ".svg"
            commandId: modelData.command
            enabled: addMenu.writable
            onTriggered: {
                if (addMenu.controller.addManualNode(commandId, addMenu.placement))
                    Qt.callLater(addMenu.view.revealNewNode)
            }
        }
        onObjectAdded: function(index, item) { addMenu.insertItem(index, item) }
        onObjectRemoved: function(index, item) { addMenu.removeItem(item) }
    }
    AppMenuItem {
        visible: !!addMenu.edge.source
        height: visible ? implicitHeight : 0
        text: qsTr("Disconnect")
        enabled: addMenu.writable
        onTriggered: addMenu.controller.editWire(addMenu.edge.source, "", "", addMenu.edge)
    }
    AppMenuSeparator {
        visible: addMenu.drawers.length > 0
        height: visible ? implicitHeight : 0
    }
    AppMenuItem {
        objectName: "expandAllMasks"
        visible: addMenu.drawers.length > 0
        height: visible ? implicitHeight : 0
        text: qsTr("Expand All Masks")
        enabled: addMenu.canSetDrawers(true)
        onTriggered: addMenu.setDrawers(true)
    }
    AppMenuItem {
        objectName: "collapseAllMasks"
        visible: addMenu.drawers.length > 0
        height: visible ? implicitHeight : 0
        text: qsTr("Collapse All Masks")
        enabled: addMenu.canSetDrawers(false)
        onTriggered: addMenu.setDrawers(false)
    }
    AppMenuItem {
        visible: addMenu.mixer
        height: visible ? implicitHeight : 0
        enabled: addMenu.writable
        text: addMenu.controller?.selectedNodeKind === "parallelMixer"
              ? qsTr("Convert to Layer Mixer") : qsTr("Convert to Parallel Mixer")
        onTriggered: addMenu.controller.setMixerKind(addMenu.controller.selectedNodeKind === "parallelMixer")
    }
    AppIconMenuItem {
        objectName: "editorNodesFitMenuItem"
        visible: addMenu.origin === "canvas"
        height: visible ? implicitHeight : 0
        text: qsTr("Fit")
        commandId: "nodes.fitGraph"
        onTriggered: addMenu.fitRequested()
    }
    AppIconMenuItem {
        objectName: "editorNodesDuplicateMenuItem"
        visible: addMenu.editingGrade && addMenu.controller.selectedNodeCount === 1
                 && addMenu.anchorId === addMenu.controller.selectedNodeId
        height: visible ? implicitHeight : 0
        text: qsTr("Duplicate Color Grade")
        toolTipText: qsTr("Create a detached copy with independent adjustments and masks.")
        enabled: !addMenu.editingTool && addMenu.controller?.canAddColorGrade === true
                 && !addMenu.controller.incompleteDraft
        onTriggered: addMenu.controller.duplicateColorGrade(addMenu.anchorId)
    }
    AppIconMenuItem {
        objectName: "editorNodesRenameMenuItem"
        visible: addMenu.editingGrade
        height: visible ? implicitHeight : 0
        text: qsTr("Rename Color Grade")
        commandId: "nodes.renameColorGrade"
        enabled: !addMenu.editingTool && addMenu.controller && addMenu.controller.canRenameSelectedColorGrade
        onTriggered: addMenu.renameRequested()
    }
    AppIconMenuItem {
        objectName: "editorNodesDeleteMenuItem"
        visible: addMenu.editingGrade || addMenu.mixer
        height: visible ? implicitHeight : 0
        text: addMenu.controller && addMenu.controller.selectedNodeCount > 1
              ? qsTr("Delete Selected Nodes") : addMenu.mixer ? qsTr("Delete Node") : qsTr("Delete Color Grade")
        commandId: "nodes.deleteSelection"
        enabled: !addMenu.editingTool && addMenu.controller && addMenu.controller.canDeleteSelectedNodes
        onTriggered: addMenu.deleteRequested()
    }
    AppIconMenuItem {
        visible: addMenu.controller?.incompleteDraft === true
        height: visible ? implicitHeight : 0
        text: qsTr("Connect")
        commandId: "nodes.beginConnect"
        onTriggered: addMenu.adapter.beginKeyboardConnect(addMenu.controller.selectedNodeId)
    }
    AppMenuItem {
        visible: addMenu.controller?.incompleteDraft === true
        height: visible ? implicitHeight : 0
        text: qsTr("Cancel Connections")
        onTriggered: addMenu.controller.cancelDraft()
    }
}
