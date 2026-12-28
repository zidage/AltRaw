//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick

// Anchor to the same Latin metrics even when a row contains taller CJK glyphs.
Item {
    id: root
    property alias displayText: label.text
    property alias font: label.font
    property alias color: label.color
    property alias horizontalAlignment: label.horizontalAlignment
    property alias truncated: label.truncated
    property bool caption: false
    property bool selected: false
    property int inputs: 1
    implicitWidth: label.implicitWidth
    implicitHeight: appTheme.lineHeightSection
    baselineOffset: reference.y + reference.baselineOffset
    Accessible.ignored: true

    Text {
        id: reference
        visible: false
        anchors.verticalCenter: parent.verticalCenter
        text: "Ag"
        font.family: appTheme.uiFontFamily
        font.pixelSize: label.font.pixelSize
        font.weight: label.font.weight
    }
    Text {
        id: label
        objectName: root.caption ? "editorNodeName" : "editorRowText"
        anchors.baseline: reference.baseline
        width: parent.width
        font.family: appTheme.uiFontFamily
        font.pixelSize: root.caption ? appTheme.fontSizeCaption : appTheme.fontSizeBody
        font.weight: appTheme.fontWeightRegular
        textFormat: Text.PlainText
        horizontalAlignment: root.caption ? Text.AlignHCenter : Text.AlignLeft
        elide: root.caption ? Text.ElideNone : Text.ElideRight
        visible: !root.caption || (implicitWidth <= width && implicitHeight <= parent.height
                 && lineCount === 1)
        color: root.selected ? appTheme.iconColor : appTheme.textColor
        Accessible.ignored: true
    }
    Repeater {
        model: root.caption && !label.visible ? root.inputs : 0
        Rectangle {
            required property int index
            x: (root.width - width) / 2 + (index - (root.inputs - 1) / 2) * appTheme.graphPortHitSize
            width: appTheme.graphEdgeWidth
            height: root.height
            color: appTheme.graphEdgeColor
        }
    }
}
