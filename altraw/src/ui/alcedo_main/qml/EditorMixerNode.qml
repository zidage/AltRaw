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
                         caption.height + appTheme.graphNameRowHeight)
    width: Math.max(cardWidth, minimumSize.width)
    height: caption.height + appTheme.graphNameRowHeight
    Accessible.role: Accessible.Grouping
    Accessible.name: displayName
    Accessible.description: inputIds.join(", ")
    EditorRowLabel {
        id: caption
        z: 2
        width: parent.width
        caption: true
        selected: root.selected
        displayText: root.displayName
        inputs: root.inputIds.length
    }
    HoverHandler { id: nameHover }
    ToolTip.visible: nameHover.hovered && nameHover.point.position.y < caption.height + appTheme.graphNameRowHeight
    ToolTip.delay: 400
    ToolTip.text: root.displayName

    Rectangle {
        anchors.fill: parent
        anchors.topMargin: caption.height
        z: 2
        color: appTheme.cardSurfaceColor
        border.width: appTheme.graphSelectionOutlineWidth
        border.color: root.selected ? appTheme.graphSelectionOutlineColor : appTheme.graphNodeBorderColor
        radius: appTheme.controlRadiusSmall
        ColorImage {
            anchors.centerIn: parent
            width: appTheme.iconOpticalSizeCompact
            height: width
            sourceSize: Qt.size(appTheme.iconSourceSizeCompact, appTheme.iconSourceSizeCompact)
            source: root.parallel ? "qrc:/panel_icons/columns-3.svg" : "qrc:/panel_icons/nodes.svg"
            color: appTheme.textColor
        }
    }
}
