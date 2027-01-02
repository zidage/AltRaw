//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

Item {
    id: root
    required property var tool
    required property bool inputEnabled
    property point location
    property bool keyboardMenu: false
    readonly property bool selected: !!tool && tool.selected >= 0 && !tool.waiting
    readonly property string scope: visible && inputEnabled && !menu.visible ? "editor.maskEdit" : ""
    visible: !!tool && tool.active
    enabled: inputEnabled
    function openMenu(point, keyboard = false) {
        keyboardMenu = keyboard
        root.location = point
        menu.popup(point)
    }
    TapHandler {
        acceptedButtons: Qt.RightButton
        onTapped: point => {
            root.tool.selectAt(point.position)
            root.openMenu(point.position)
        }
    }
    Connections {
        target: root.tool
        function onMenuRequested(scenePoint) {
            root.openMenu(root.mapFromItem(null, scenePoint.x, scenePoint.y), true)
        }
    }
    AppContextMenu {
        id: menu
        AppMenuItem {
            text: root.keyboardMenu ? qsTr("Pick source") : qsTr("Set source here")
            enabled: root.selected || root.tool.failed
            onTriggered: root.keyboardMenu ? root.tool.pickSource() : root.tool.sourceAt(root.location)
        }
        AppMenuItem {
            text: qsTr("Find source")
            enabled: root.selected || root.tool.failed
            onTriggered: root.tool.findSource()
        }
        AppMenuSeparator {}
        AppMenuItem {
            text: qsTr("Heal")
            enabled: root.selected
            checked: enabled && !root.tool.clone
            onTriggered: root.tool.setClone(false)
        }
        AppMenuItem {
            text: qsTr("Clone")
            enabled: root.selected
            checked: enabled && root.tool.clone
            onTriggered: root.tool.setClone(true)
        }
        AppMenuSeparator {}
        AppMenuItem {
            text: qsTr("Enable")
            enabled: root.selected
            checked: enabled && root.tool.enabledRepair
            onTriggered: root.tool.toggle(root.tool.selected)
        }
        AppMenuItem {
            text: qsTr("Delete")
            enabled: root.selected
            onTriggered: root.tool.remove(root.tool.selected)
        }
        AppMenuSeparator {}
        AppMenuItem {
            text: qsTr("Previous repair")
            enabled: root.selected && root.tool.selected > 0
            onTriggered: root.tool.select(root.tool.selected - 1)
        }
        AppMenuItem {
            text: qsTr("Next repair")
            enabled: !root.tool.waiting && root.tool.selected + 1 < root.tool.count
            onTriggered: root.tool.select(root.tool.selected + 1)
        }
    }
    Rectangle {
        visible: root.tool.failed && !root.tool.picking
        x: Math.max(0, Math.min(root.width - width, root.tool.target.x - width / 2))
        y: Math.max(0, Math.min(root.height - height, root.tool.target.y + appTheme.iconButtonHitSize))
        width: Math.min(root.width, appTheme.editorSidePanelWidthMin)
        height: content.implicitHeight + appTheme.spaceSm * 2
        color: appTheme.bgBaseColor
        border.color: appTheme.dividerColor
        radius: appTheme.panelRadius
        ColumnLayout {
            id: content
            anchors.fill: parent
            anchors.margins: appTheme.spaceSm
            AlertBadge {
                text: qsTr("Could not find a source")
                detail: root.tool.error
            }
            RowLayout {
                DialogActionButton {
                    Layout.fillWidth: true
                    buttonWidth: 84
                    buttonHeight: appTheme.iconButtonHitSizeCompact
                    font.pixelSize: appTheme.fontSizeBody
                    text: qsTr("Pick source")
                    onClicked: root.tool.pickSource()
                }
                DialogActionButton {
                    Layout.fillWidth: true
                    buttonWidth: 64
                    buttonHeight: appTheme.iconButtonHitSizeCompact
                    font.pixelSize: appTheme.fontSizeBody
                    text: qsTr("Retry")
                    onClicked: root.tool.findSource()
                }
                DialogActionButton {
                    Layout.fillWidth: true
                    buttonWidth: 64
                    buttonHeight: appTheme.iconButtonHitSizeCompact
                    font.pixelSize: appTheme.fontSizeBody
                    text: qsTr("Discard")
                    onClicked: root.tool.discard()
                }
            }
        }
    }
    RegisteredShortcut {
        commandId: "mask.finishEdit"
        activeScope: root.scope
        onActivated: root.tool.escape()
    }
    RegisteredShortcut {
        id: confirm
        commandId: "mask.confirmEdit"
        activeScope: root.scope
        onActivated: root.tool.picking ? root.tool.confirmSource() : root.tool.finish()
    }
    RegisteredShortcut {
        commandId: "mask.deleteSelection"
        activeScope: root.scope
        commandEnabled: root.selected
        onActivated: root.tool.remove(root.tool.selected)
    }
    RegisteredShortcut {
        commandId: "brush.smaller"
        activeScope: root.scope
        onActivated: root.tool.radius--
    }
    RegisteredShortcut {
        commandId: "brush.larger"
        activeScope: root.scope
        onActivated: root.tool.radius++
    }
    Repeater {
        model: ["Left", "Right", "Up", "Down"]
        delegate: Item {
            id: arrow
            required property string modelData
            Shortcut {
                sequence: arrow.modelData
                enabled: root.scope.length > 0 && root.tool.picking && !confirm.editableFocusActive()
                onActivated: root.tool.nudgeSource(arrow.modelData)
            }
        }
    }
    Shortcut {
        sequences: ["Shift+F10", "Menu"]
        enabled: root.scope.length > 0 && (root.selected || root.tool.failed) && !confirm.editableFocusActive()
        onActivated: root.openMenu(root.tool.target, true)
    }
}
