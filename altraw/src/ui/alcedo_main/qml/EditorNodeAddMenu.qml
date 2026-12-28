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
    property string picking: ""
    property string captured: ""
    property string pendingAction: ""
    property var destinations: []
    readonly property string current: controller
        ? identity + ":" + controller.topologyRevision + ":" + controller.incompleteDraft : ""
    readonly property string refusal: {
        if (!controller) return ""
        if (editingTool) return qsTr("Finish the active tool before changing connections")
        const active = controller.commandActive
        const editable = controller.canAddColorGrade
        const draft = controller.incompleteDraft
        return controller.insertionRefusal(anchorId)
    }
    readonly property bool editingGrade: origin === "node" && controller
        && (controller.selectedNodeKind === "colorGrade" || controller.selectedNodeCount > 1)
    readonly property bool mixer: origin === "node" && anchorId.length > 0
        && adapter.inputIds(anchorId).length > 0
    readonly property var actions: [
        {command: "nodes.addSerial", icon: "adjustments", label: qsTr("Add Serial Node"),
         hint: qsTr("Insert a clean Grade on this connection.")},
        {command: "nodes.addParallel", icon: "columns-3", label: qsTr("Add Parallel Node"),
         hint: qsTr("Add an equal branch to a new or existing Parallel Mixer.")},
        {command: "nodes.addLayer", icon: "nodes", label: qsTr("Add Layer Node"),
         hint: qsTr("Add a foreground layer. It can cover earlier adjustments.")}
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
    signal detachedRequested()

    fitRowWidth: true
    margins: appTheme.spaceXs
    onCurrentChanged: if (captured && captured !== current) cancel()
    onClosed: if (!destinationsMenu.visible && view.visible) view.forceActiveFocus()

    function cancel() {
        captured = ""
        picking = ""
        pendingAction = ""
        close()
        destinationsMenu.close()
        adapter.highlightEdge({})
    }

    function capture(where, hit, point) {
        origin = where
        anchorId = hit.node || hit.source || (controller.selectedNodeCount === 1
                                              ? controller.selectedNodeId : "")
        edge = hit.source ? hit : ({})
        placement = where === "canvas" && point ? view.containerItem.mapFromItem(null, point) : null
        captured = current
    }

    function showAt(where, hit, point) {
        if (visible || destinationsMenu.visible) return
        picking = ""
        capture(where, hit, point)
        popup(parent.mapFromItem(null, point))
    }

    function activate(command) {
        if (!captured || captured !== current) return
        if (editingTool) return
        if (refusal.length || command === "input") {
            controller.insertConnected(command, {source: anchorId}, placement)
            return
        }
        if (edge.source) {
            controller.insertConnected(command, edge, placement)
            return
        }
        if (!anchorId) {
            picking = command
            view.forceActiveFocus()
            return
        }
        const targets = controller.insertionTargets(anchorId)
        if (targets.length === 1) {
            controller.insertConnected(command, targets[0], placement)
        } else if (targets.length > 1) {
            pendingAction = command
            destinations = targets
            destinationsMenu.popup()
        } else {
            controller.insertConnected(command, {source: anchorId}, placement)
        }
    }

    function pick(hit) {
        if (!picking || (!hit.node && !hit.source)) return
        const command = picking
        picking = ""
        anchorId = hit.node || hit.source
        edge = hit.source ? hit : ({})
        activate(command)
    }

    function runKey(command) {
        capture("keyboard", {}, null)
        picking = ""
        activate(command)
    }

    Instantiator {
        model: addMenu.actions
        delegate: AppIconMenuItem {
            required property var modelData
            objectName: modelData.command
            text: modelData.label
            iconSrc: "qrc:/panel_icons/" + modelData.icon + ".svg"
            commandId: modelData.command
            enabled: !addMenu.refusal.length
            toolTipText: addMenu.refusal || modelData.hint
            onTriggered: addMenu.activate(commandId)
        }
        onObjectAdded: function(index, item) { addMenu.insertItem(index, item) }
        onObjectRemoved: function(index, item) { addMenu.removeItem(item) }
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
        enabled: !addMenu.refusal.length
        text: qsTr("Add Input")
        onTriggered: addMenu.activate("input")
    }
    AppMenuItem {
        visible: addMenu.refusal.length > 0
        height: visible ? implicitHeight : 0
        enabled: false
        text: addMenu.refusal
    }
    AppMenuSeparator {
        visible: addMenu.editingGrade || addMenu.origin === "canvas" || addMenu.controller?.incompleteDraft === true
        height: visible ? implicitHeight : 0
    }
    AppIconMenuItem {
        objectName: "editorNodesDetachedMenuItem"
        visible: addMenu.origin === "canvas"
        height: visible ? implicitHeight : 0
        text: qsTr("Add Detached Grade")
        commandId: "nodes.addColorGrade"
        enabled: !addMenu.editingTool && addMenu.controller && addMenu.controller.canAddColorGrade
        onTriggered: addMenu.detachedRequested()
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
                 && !addMenu.controller.incompleteDraft && addMenu.captured === addMenu.current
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
        visible: addMenu.editingGrade
        height: visible ? implicitHeight : 0
        text: addMenu.controller && addMenu.controller.selectedNodeCount > 1
              ? qsTr("Delete Selected Nodes") : qsTr("Delete Color Grade")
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

    property AppContextMenu destinationsMenu: AppContextMenu {
        objectName: "editorNodesDestinations"
        parent: addMenu.parent
        fitRowWidth: true
        margins: appTheme.spaceXs
        onClosed: {
            addMenu.adapter.highlightEdge({})
            addMenu.view.forceActiveFocus()
        }
        Instantiator {
            model: addMenu.destinations
            delegate: AppMenuItem {
                required property var modelData
                text: qsTr("%1    Input %2").arg(modelData.name).arg(modelData.position)
                Accessible.description: modelData.destination + " " + modelData.input
                onHighlightedChanged: if (highlighted) addMenu.adapter.highlightEdge(modelData)
                onTriggered: if (addMenu.captured && addMenu.current === addMenu.captured)
                    addMenu.controller.insertConnected(addMenu.pendingAction, modelData, addMenu.placement)
            }
            onObjectAdded: function(index, item) { addMenu.destinationsMenu.insertItem(index, item) }
            onObjectRemoved: function(index, item) { addMenu.destinationsMenu.removeItem(item) }
        }
    }
}
