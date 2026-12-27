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
    signal selectOwner()
    signal toggle()
    signal navigate(int step)
    implicitHeight: content.item ? content.item.implicitHeight : 0
    height: implicitHeight
    z: !entry.kind && content.item && content.item.dragging ? 2 : 0

    ListView.onReused: if (!entry.kind) content.item?.resetForReuse()
    function focusHeader() { content.item?.focusHeader() }
    function maskRowAt(i) { return content.item?.maskRowAt(i) || null }

    Repeater {
        model: root.path
        Item {
            required property int index
            required property var modelData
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
                visible: root.preceding[parent.index]?.key !== parent.modelData.key
                anchors.right: parent.right
                y: appTheme.spaceXs + appTheme.graphNameRowHeight / 2
                width: parent.width / 2
                height: 1
                color: appTheme.collectionsTreeGuideActiveColor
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
