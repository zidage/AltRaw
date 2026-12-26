//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QuickQanava 2.0 as Qan

Qan.NodeItem {
    id: root
    objectName: "editorMixerNode"
    property var graphAdapter: null
    property string nodeId: ""
    property string nodeKind: ""
    property var inputIds: []
    property real cardWidth: appTheme.graphNodeWidth
    readonly property bool parallel: nodeKind === "parallelMixer"
    readonly property string displayName: parallel ? qsTr("Parallel Mixer") : qsTr("Layer Mixer")
    resizable: false
    minimumSize: Qt.size(inputIds.length * appTheme.graphPortHitSize + appTheme.spaceSm,
                         appTheme.graphNameRowHeight)
    width: Math.max(cardWidth, minimumSize.width)
    height: Math.max(appTheme.graphNameRowHeight, title.implicitHeight + appTheme.spaceXs)
    Accessible.role: Accessible.Grouping
    Accessible.name: displayName
    Accessible.description: inputIds.join(", ")
    Rectangle {
        anchors.fill: parent
        z: 2
        color: appTheme.cardSurfaceColor
        border.width: appTheme.graphSelectionOutlineWidth
        border.color: root.selected ? appTheme.graphSelectionOutlineColor : appTheme.graphNodeBorderColor
        radius: appTheme.controlRadiusSmall
        Row {
            anchors.centerIn: parent
            width: Math.min(parent.width - appTheme.spaceSm, icon.width + spacing + title.implicitWidth)
            spacing: appTheme.spaceXs
            ColorImage {
                id: icon
                anchors.verticalCenter: parent.verticalCenter
                width: appTheme.iconOpticalSizeCompact
                height: width
                sourceSize: Qt.size(appTheme.iconSourceSizeCompact, appTheme.iconSourceSizeCompact)
                source: root.parallel ? "qrc:/panel_icons/columns-3.svg" : "qrc:/panel_icons/nodes.svg"
                color: appTheme.textColor
            }
            Label {
                id: title
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(0, parent.width - icon.width - parent.spacing)
                text: root.displayName
                font.pixelSize: appTheme.fontSizeTitle
                font.weight: appTheme.fontWeightStrong
                color: appTheme.textColor
                elide: Text.ElideRight
            }
        }
        HoverHandler { id: hover }
        ToolTip.visible: hover.hovered && title.truncated
        ToolTip.text: root.displayName
    }
}
