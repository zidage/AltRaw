//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls

// Keep only product IDs across a popup. All positions are in the graph until popup placement.
AppContextMenu {
    id: menu
    objectName: "editorNodesNodeMenu"
    required property bool editingTool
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
        model: menu.actions
        delegate: AppIconMenuItem {
            required property var modelData
            objectName: modelData.command
            text: modelData.label
            iconSrc: "qrc:/panel_icons/" + modelData.icon + ".svg"
            commandId: modelData.command
            enabled: !menu.refusal.length
            toolTipText: menu.refusal || modelData.hint
            onTriggered: menu.activate(commandId)
        }
        onObjectAdded: function(index, item) { menu.insertItem(index, item) }
        onObjectRemoved: function(index, item) { menu.removeItem(item) }
    }
    AppMenuItem {
        visible: menu.mixer
        height: visible ? implicitHeight : 0
        enabled: !menu.refusal.length
        text: qsTr("Add Input")
        onTriggered: menu.activate("input")
    }
    AppMenuItem {
        visible: menu.refusal.length > 0
        height: visible ? implicitHeight : 0
        enabled: false
        text: menu.refusal
    }
    AppMenuSeparator {
        visible: menu.editingGrade || menu.origin === "canvas" || menu.controller?.incompleteDraft === true
        height: visible ? implicitHeight : 0
    }
    AppIconMenuItem {
        objectName: "editorNodesDetachedMenuItem"
        visible: menu.origin === "canvas"
        height: visible ? implicitHeight : 0
        text: qsTr("Add Detached Grade")
        commandId: "nodes.addColorGrade"
        enabled: !menu.editingTool && menu.controller && menu.controller.canAddColorGrade
        onTriggered: menu.detachedRequested()
    }
    AppIconMenuItem {
        objectName: "editorNodesFitMenuItem"
        visible: menu.origin === "canvas"
        height: visible ? implicitHeight : 0
        text: qsTr("Fit")
        commandId: "nodes.fitGraph"
        onTriggered: menu.fitRequested()
    }
    AppIconMenuItem {
        objectName: "editorNodesRenameMenuItem"
        visible: menu.editingGrade
        height: visible ? implicitHeight : 0
        text: qsTr("Rename Color Grade")
        commandId: "nodes.renameColorGrade"
        enabled: !menu.editingTool && menu.controller && menu.controller.canRenameSelectedColorGrade
        onTriggered: menu.renameRequested()
    }
    AppIconMenuItem {
        objectName: "editorNodesDeleteMenuItem"
        visible: menu.editingGrade
        height: visible ? implicitHeight : 0
        text: menu.controller && menu.controller.selectedNodeCount > 1
              ? qsTr("Delete Selected Nodes") : qsTr("Delete Color Grade")
        commandId: "nodes.deleteSelection"
        enabled: !menu.editingTool && menu.controller && menu.controller.canDeleteSelectedNodes
        onTriggered: menu.deleteRequested()
    }
    AppIconMenuItem {
        visible: menu.controller?.incompleteDraft === true
        height: visible ? implicitHeight : 0
        text: qsTr("Connect")
        commandId: "nodes.beginConnect"
        onTriggered: menu.adapter.beginKeyboardConnect(menu.controller.selectedNodeId)
    }
    AppMenuItem {
        visible: menu.controller?.incompleteDraft === true
        height: visible ? implicitHeight : 0
        text: qsTr("Cancel Connections")
        onTriggered: menu.controller.cancelDraft()
    }

    property AppContextMenu destinationsMenu: AppContextMenu {
        objectName: "editorNodesDestinations"
        parent: menu.parent
        fitRowWidth: true
        margins: appTheme.spaceXs
        onClosed: {
            menu.adapter.highlightEdge({})
            menu.view.forceActiveFocus()
        }
        Instantiator {
            model: menu.destinations
            delegate: AppMenuItem {
                required property var modelData
                text: qsTr("%1    Input %2").arg(modelData.name).arg(modelData.position)
                Accessible.description: modelData.destination + " " + modelData.input
                onHighlightedChanged: if (highlighted) menu.adapter.highlightEdge(modelData)
                onTriggered: if (menu.captured && menu.current === menu.captured)
                    menu.controller.insertConnected(menu.pendingAction, modelData, menu.placement)
            }
            onObjectAdded: function(index, item) { menu.destinationsMenu.insertItem(index, item) }
            onObjectRemoved: function(index, item) { menu.destinationsMenu.removeItem(item) }
        }
    }
}
