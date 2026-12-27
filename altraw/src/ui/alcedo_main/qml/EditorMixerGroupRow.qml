//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

// Each enclosing input contributes one guide. Only an owner creates a Grade card.
Item {
    id: root
    required property var entry
    required property var preceding
    required property Component gradeComponent
    required property bool selected
    required property bool folded
    readonly property var path: entry.path || []
    readonly property bool mixer: entry.kind === "layer" || entry.kind === "parallel"
    readonly property bool reference: entry.kind === "reference"
    readonly property string nodeId: entry.nodeId
    readonly property string title: entry.kind === "layer" ? qsTr("Layer Mixer")
            : entry.kind === "parallel" ? qsTr("Parallel Mixer") : entry.displayName
    required property real indent
    objectName: "editorLayerOccurrence"
    required property bool editable
    signal moveInput(var input, string target)
    signal dragInput(var input, int depth, point position, bool drop)
    signal cancelInput()
    signal selectOwner()
    signal toggle()
    signal navigate(int step)
    implicitHeight: content.item ? content.item.implicitHeight : 0
    height: implicitHeight
    z: !entry.kind && content.item && content.item.dragging ? 2 : 0

    ListView.onReused: if (!entry.kind) content.item?.resetForReuse()
    function focusHeader() { content.item?.focusHeader() }
    function maskRowAt(i) { return content.item?.maskRowAt(i) || null }

    // The same port can move to a different row after publication or replay.
    function focusInput(depth) {
        const grip = guides.itemAt(depth)?.grip
        if (grip) grip.forceActiveFocus(Qt.TabFocusReason)
    }

    Repeater {
        id: guides
        model: root.path
        Item {
            id: guide
            required property int index
            required property var modelData
            readonly property bool first: root.preceding[index]?.key !== modelData.key
            readonly property var grip: handle.item
            x: index * root.indent
            width: root.indent
            y: -appTheme.spaceXs
            height: root.height - y
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 1
                height: parent.height
                color: appTheme.collectionsTreeGuideActiveColor
            }
            Rectangle {
                visible: guide.first && !handle.active
                anchors.right: parent.right
                y: appTheme.spaceXs + appTheme.graphNameRowHeight / 2
                width: parent.width / 2
                height: 1
                color: appTheme.collectionsTreeGuideActiveColor
            }
            Loader {
                id: handle
                active: guide.first && !!(guide.modelData.up || guide.modelData.down)
                width: parent.width
                height: Math.min(root.height, appTheme.graphNameRowHeight)
                y: appTheme.spaceXs
                sourceComponent: Rectangle {
                    id: grip
                    objectName: "editorLayerInputGrip"
                    readonly property var input: guide.modelData
                    readonly property string inputKey: input.key
                    readonly property string port: input.port
                    activeFocusOnTab: true
                    color: pointer.containsMouse || activeFocus ? appTheme.hoverColor : appTheme.bgBaseColor
                    radius: appTheme.controlRadiusSmall
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Move input %1").arg(root.title)
                    Accessible.onPressAction: openMenu()
                    Accessible.onIncreaseAction: step(input.up)
                    Accessible.onDecreaseAction: step(input.down)
                    function openMenu() {
                        if (root.editable) menu.popup(grip, 0, height)
                    }
                    function step(target) {
                        if (!root.editable || !target) return
                        forceActiveFocus(Qt.TabFocusReason)
                        root.moveInput(input, target)
                    }
                    Keys.onReturnPressed: openMenu()
                    Keys.onSpacePressed: openMenu()
                    Keys.onUpPressed: step(input.up)
                    Keys.onDownPressed: step(input.down)
                    Keys.onEscapePressed: pointer.cancel()
                    ColorImage {
                        anchors.centerIn: parent
                        width: Math.min(parent.width, appTheme.layerIconGlyphSize)
                        height: width
                        color: grip.activeFocus ? appTheme.accentColor : appTheme.textMutedColor
                        source: "qrc:/panel_icons/grip-vertical.svg"
                    }
                    MouseArea {
                        id: pointer
                        anchors.fill: parent
                        enabled: root.editable
                        hoverEnabled: true
                        preventStealing: true
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        cursorShape: moving ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                        property real startY: 0
                        property bool moving: false
                        property bool canceled: false
                        function cancel() {
                            canceled = true
                            moving = false
                            root.cancelInput()
                        }
                        onPressed: mouse => {
                            grip.forceActiveFocus(Qt.MouseFocusReason)
                            startY = mouse.y
                            canceled = moving = false
                        }
                        onPositionChanged: mouse => {
                            if (canceled || !(mouse.buttons & Qt.LeftButton)) return
                            if (!moving && Math.abs(mouse.y - startY) < Qt.styleHints.startDragDistance) return
                            moving = true
                            root.dragInput(grip.input, guide.index, mapToItem(root, mouse.x, mouse.y), false)
                        }
                        onCanceled: cancel()
                        onReleased: mouse => {
                            if (canceled) return
                            if (moving) {
                                moving = false
                                root.dragInput(grip.input, guide.index, mapToItem(root, mouse.x, mouse.y), true)
                            } else if (containsMouse) grip.openMenu()
                        }
                    }
                    AppContextMenu {
                        id: menu
                        AppMenuItem {
                            text: qsTr("Move Up")
                            enabled: root.editable && !!grip.input.up
                            onTriggered: grip.step(grip.input.up)
                        }
                        AppMenuItem {
                            text: qsTr("Move Down")
                            enabled: root.editable && !!grip.input.down
                            onTriggered: grip.step(grip.input.down)
                        }
                    }
                }
            }
        }
    }
    Loader {
        id: content
        x: root.indent * root.path.length
        width: Math.max(0, parent.width - 2 * x)
        sourceComponent: root.entry.kind ? structural : root.gradeComponent
    }
    Component {
        id: structural
        Rectangle {
            id: header
            objectName: "editorLayerStructuralRow"
            implicitHeight: root.mixer ? appTheme.graphNameRowHeight : appTheme.graphEndpointHeight
            color: hovered.hovered ? appTheme.hoverColor : "transparent"
            radius: appTheme.controlRadiusSmall
            border.color: appTheme.textColor
            border.width: (root.selected && !root.reference) || activeFocus ? 1 : 0
            activeFocusOnTab: true
            Accessible.role: Accessible.Button
            Accessible.selected: root.selected && !root.reference
            Accessible.name: root.reference ? qsTr("Go to %1").arg(root.title) : root.title
            Accessible.onPressAction: root.selectOwner()
            function focusHeader() { forceActiveFocus(Qt.TabFocusReason) }
            Keys.onReturnPressed: root.selectOwner()
            Keys.onSpacePressed: root.selectOwner()
            Keys.onUpPressed: root.navigate(-1)
            Keys.onDownPressed: root.navigate(1)
            Keys.onLeftPressed: if (root.mixer && !root.folded) root.toggle()
            Keys.onRightPressed: if (root.mixer && root.folded) root.toggle()
            HoverHandler { id: hovered }
            MouseArea {
                anchors.fill: parent
                onClicked: {
                    header.forceActiveFocus(Qt.MouseFocusReason)
                    root.selectOwner()
                }
            }
            RowLayout {
                anchors.fill: parent
                anchors.rightMargin: appTheme.spaceSm
                anchors.leftMargin: root.mixer ? 0 : appTheme.spaceSm
                spacing: appTheme.spaceXs
                AbstractButton {
                    id: fold
                    objectName: "editorMixerDisclosure"
                    Layout.preferredWidth: appTheme.layerIconHitSize
                    Layout.fillHeight: true
                    visible: root.mixer
                    enabled: root.mixer
                    Accessible.ignored: !enabled
                    Accessible.name: root.folded ? qsTr("Expand %1").arg(root.title)
                                                 : qsTr("Collapse %1").arg(root.title)
                    onClicked: root.toggle()
                    ColorImage {
                        anchors.centerIn: parent
                        visible: root.mixer
                        width: appTheme.layerIconGlyphSize
                        height: width
                        color: fold.visualFocus || fold.hovered ? appTheme.textColor : appTheme.textMutedColor
                        source: "qrc:/panel_icons/chevron-right.svg"
                        rotation: root.folded ? 0 : -90
                    }
                }
                ColorImage {
                    visible: root.reference || root.mixer
                    Layout.preferredWidth: appTheme.iconOpticalSizeCompact
                    Layout.preferredHeight: appTheme.iconOpticalSizeCompact
                    source: root.reference ? "qrc:/panel_icons/link.svg" : root.entry.kind === "layer"
                            ? "qrc:/panel_icons/nodes.svg" : "qrc:/panel_icons/columns-3.svg"
                    color: appTheme.textColor
                }
                Label {
                    Layout.fillWidth: true
                    text: root.title
                    font.family: appTheme.uiFontFamily
                    font.pixelSize: appTheme.fontSizeBody
                    font.weight: root.mixer ? appTheme.fontWeightStrong : appTheme.fontWeightRegular
                    color: appTheme.textColor
                    elide: Text.ElideRight
                    ToolTip.visible: hovered.hovered && (truncated || root.reference)
                    ToolTip.text: header.Accessible.name
                }
            }
        }
    }
}
