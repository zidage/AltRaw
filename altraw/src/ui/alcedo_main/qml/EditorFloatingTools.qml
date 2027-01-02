//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import "ExtensionText.js" as ExtensionText
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

import QtCore
import QtQuick.Controls.impl

Item {
    id: tools
    required property var session
    required property Item canvas
    readonly property bool painting: !!session?.maskCreation?.ownsLeftButton
    readonly property int photo: session?.imageId || 0
    readonly property var views: typeof appModules !== "undefined" ? appModules?.extensionViews : null
    readonly property var entries: views?.catalog["editor.floating.panels/"] || []
    property int topLevel: 0
    ListModel { id: windows }
    readonly property var openIds: {
        const result = []
        for (let i = 0; i < windows.count; ++i) result.push(windows.get(i).viewId)
        return result
    }
    readonly property bool editing: !!session?.hasImage
    onEditingChanged: if (!editing) windows.clear()
    onPhotoChanged: windows.clear()
    onVisibleChanged: if (!visible) windows.clear()
    onEntriesChanged: {
        for (let i = windows.count - 1; i >= 0; --i)
            if (!entries.some(e => e.id === windows.get(i).viewId)) windows.remove(i)
    }

    // Only the title and the verified form live here. Closing never cancels an action.
    function open(id) {
        if (!visible || !editing || !entries.some(e => e.id === id)) return
        let i = openIds.indexOf(id)
        if (i < 0) {
            i = openIds.length
            windows.append({viewId: id})
        }
        const panel = panels.itemAt(i)
        if (!panel.activeFocus) panel.invoker = tools.Window.activeFocusItem
        panel.raisePanel()
    }

    Connections {
        target: tools.views || null
        function onCompleted(command, result, code, message) {
            if (tools.visible && !code && tools.painting) tools.canvas.forceActiveFocus()
        }
        function onOpenView(view) {
            if (view.point === "editor.floating.panels") tools.open(view.id)
        }
    }

    Repeater {
        id: panels
        model: windows
        delegate: FocusScope {
            id: panel
            required property int index
            required property string viewId
            readonly property var entry: tools.entries.find(e => e.id === viewId) || {}
            property Item invoker
            objectName: "editorFloating_" + viewId
            // Fit two native control columns, their gap and the two content margins.
            width: Math.min(tools.width, 2 * 168 + 3 * appTheme.spaceSm)
            height: Math.min(tools.height, header.height + form.implicitHeight + 2 * appTheme.spaceSm)
            function raisePanel() {
                z = ++tools.topLevel
                forceActiveFocus(Qt.OtherFocusReason)
            }
            function closePanel() {
                const back = invoker
                windows.remove(index)
                const target = !tools.painting && back?.visible && back.enabled ? back : tools.canvas
                target.forceActiveFocus(Qt.OtherFocusReason)
            }
            Keys.onShortcutOverride: event => {
                if (event.key === Qt.Key_Escape) event.accepted = true
            }
            Keys.onEscapePressed: closePanel()
            TapHandler {
                onPressedChanged: if (pressed) {
                    panel.z = ++tools.topLevel
                    if (!panel.activeFocus) panel.forceActiveFocus(Qt.MouseFocusReason)
                }
            }
            Settings {
                id: placement
                category: "editor/floating/" + panel.viewId
                property real left: -1
                property real top: -1
            }
            x: Math.max(0, Math.min(tools.width - width, placement.left >= 0
                    ? placement.left : (tools.width - width) / 2 + index * appTheme.spaceLg))
            y: Math.max(0, Math.min(tools.height - height, placement.top >= 0
                    ? placement.top : (index + 1) * appTheme.spaceLg))
            Rectangle {
                anchors.fill: parent
                color: appTheme.cardSurfaceColor
                radius: appTheme.panelRadius
                border.color: appTheme.cardBorderColor
                MouseArea {
                    anchors.fill: parent
                    onWheel: wheel => wheel.accepted = true
                }
            }
            RowLayout {
                id: header
                width: parent.width
                height: appTheme.iconButtonHitSizeCompact
                spacing: appTheme.spaceXs
                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    ColorImage {
                        id: grip
                        anchors.left: parent.left
                        anchors.leftMargin: appTheme.spaceSm
                        anchors.verticalCenter: parent.verticalCenter
                        source: "qrc:/panel_icons/grip-vertical.svg"
                        sourceSize: Qt.size(appTheme.layerIconGlyphSize, appTheme.layerIconGlyphSize)
                        color: appTheme.textMutedColor
                    }
                    Label {
                        anchors.left: grip.right
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: ExtensionText.text(panel.entry, panel.entry.label || "")
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        color: appTheme.textColor
                        font.family: appTheme.uiFontFamily
                        font.pixelSize: appTheme.fontSizeBody
                        font.weight: appTheme.fontWeightHeading
                    }
                    MouseArea {
                        objectName: "drag_" + panel.viewId
                        anchors.fill: parent
                        cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                        property point start
                        onPressed: mouse => start = Qt.point(mouse.x, mouse.y)
                        onPositionChanged: mouse => {
                            if (!pressed) return
                            placement.left = Math.max(0, Math.min(tools.width - panel.width,
                                panel.x + mouse.x - start.x))
                            placement.top = Math.max(0, Math.min(tools.height - panel.height,
                                panel.y + mouse.y - start.y))
                        }
                    }
                }
                IconActionButton {
                    objectName: "close_" + panel.viewId
                    iconSrc: "qrc:/panel_icons/close.svg"
                    compact: true
                    actionName: qsTr("Close")
                    onClicked: panel.closePanel()
                }
            }
            Flickable {
                anchors.top: header.bottom
                anchors.bottom: parent.bottom
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.margins: appTheme.spaceSm
                clip: true
                contentHeight: form.implicitHeight
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: AlcedoScrollBar {}
                ExtensionView {
                    id: form
                    width: parent.width
                    entry: panel.entry
                }
            }
        }
    }
}
