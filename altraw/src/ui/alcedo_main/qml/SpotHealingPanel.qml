//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ColumnLayout {
    id: root
    required property var tool
    spacing: appTheme.spaceMd

    Label {
        text: qsTr("Spot Healing")
        color: appTheme.textColor
        font.family: appTheme.uiFontFamily
        font.pixelSize: appTheme.fontSizeSection
        font.weight: appTheme.fontWeightHeading
    }
    EditorDragSlider {
        objectName: "repairRadiusControl"
        partName: "repairRadius"
        label: qsTr("Brush radius")
        from: 1
        to: 128
        defaultValue: 24
        suffix: " px"
        precision: 0
        stepSize: 1
        value: root.tool.radius
        updateEdit: function(v) { root.tool.radius = v }
    }
    RowLayout {
        Layout.fillWidth: true
        Label {
            Layout.fillWidth: true
            text: qsTr("Repairs")
            color: appTheme.textColor
            font.weight: appTheme.fontWeightStrong
        }
        Label {
            text: list.count
            color: appTheme.textMutedColor
            font.family: appTheme.headlineFontFamily
        }
    }
    Rectangle {
        Layout.fillHeight: true
        Layout.fillWidth: true
        color: appTheme.bgBaseColor
        radius: appTheme.controlRadiusSmall
        border.color: appTheme.dividerColor
        Label {
            anchors.centerIn: parent
            visible: !list.count
            text: qsTr("No repairs")
            color: appTheme.textMutedColor
        }
        ListView {
            id: list
            objectName: "repairList"
            anchors.fill: parent
            anchors.margins: appTheme.spaceXs
            clip: true
            spacing: appTheme.spaceXs
            model: root.tool
            currentIndex: root.tool.selected
            keyNavigationEnabled: false
            ScrollBar.vertical: AlcedoScrollBar {}
            delegate: Rectangle {
                id: row
                required property int index
                required property bool applied
                required property bool stroke
                required property bool cloned
                required property real pixels
                readonly property bool chosen: root.tool.selected === index && !root.tool.failed
                readonly property color ink: chosen ? appTheme.editorListSelectedInkColor : appTheme.textColor
                readonly property string name: cloned
                    ? (stroke ? qsTr("Clone stroke") : qsTr("Clone spot"))
                    : (stroke ? qsTr("Heal stroke") : qsTr("Heal spot"))
                width: list.width
                height: appTheme.layerIconHitSize + appTheme.spaceMd
                radius: appTheme.controlRadiusSmall
                color: chosen ? appTheme.editorListSelectedFillColor
                              : hover.hovered || root.tool.nearby === index ? appTheme.hoverColor : "transparent"
                enabled: !root.tool.waiting
                HoverHandler {
                    id: hover
                    onHoveredChanged: if (root.tool) root.tool.previewRow(row.index, hovered)
                }
                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: point => {
                        root.tool.select(row.index)
                        root.tool.menuRequested(point.scenePosition)
                    }
                }
                TapHandler { onTapped: root.tool.select(row.index) }
                Accessible.role: Accessible.ListItem
                Accessible.name: qsTr("%1 %2, %3 px").arg(index + 1).arg(name).arg(pixels)
                Accessible.selected: chosen
                Accessible.onPressAction: root.tool.select(row.index)
                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: appTheme.spaceSm
                    anchors.rightMargin: appTheme.spaceXs
                    spacing: appTheme.spaceXs
                    Label {
                        text: String(row.index + 1).padStart(2, "0")
                        color: row.ink
                        opacity: row.applied ? 0.7 : 0.45
                        font.family: appTheme.headlineFontFamily
                        Layout.minimumWidth: appTheme.layerIconHitSize
                    }
                    Label {
                        Layout.fillWidth: true
                        text: row.name
                        opacity: row.applied ? 1 : 0.55
                        color: row.ink
                        elide: Text.ElideRight
                    }
                    Label {
                        text: (row.chosen && root.tool.resizing ? root.tool.resizing : row.pixels) + " px"
                        font.family: appTheme.headlineFontFamily
                        color: row.ink
                        opacity: row.applied ? 0.7 : 0.45
                    }
                    EditorLayerIconButton {
                        Layout.preferredWidth: appTheme.layerIconHitSize
                        Layout.preferredHeight: appTheme.layerIconHitSize
                        active: row.applied || row.chosen
                        activeColor: row.ink
                        iconSrc: row.applied ? "qrc:/panel_icons/eye.svg" : "qrc:/panel_icons/eye-off.svg"
                        actionName: (row.applied ? qsTr("Disable repair %1") : qsTr("Enable repair %1")).arg(row.index + 1)
                        onClicked: root.tool.toggle(row.index)
                    }
                    EditorLayerIconButton {
                        Layout.preferredWidth: appTheme.layerIconHitSize
                        Layout.preferredHeight: appTheme.layerIconHitSize
                        active: true
                        activeColor: row.ink
                        iconSrc: "qrc:/panel_icons/trash.svg"
                        actionName: qsTr("Delete repair %1").arg(row.index + 1)
                        onClicked: root.tool.remove(row.index)
                    }
                }
            }
        }
    }
    AlertBadge { text: root.tool.failed ? "" : root.tool.error }
    DialogActionButton {
        objectName: "repairDone"
        Layout.fillWidth: true
        buttonHeight: appTheme.iconButtonHitSizeCompact
        font.pixelSize: appTheme.fontSizeBody
        text: qsTr("Done")
        enabled: !root.tool.failed
        onClicked: root.tool.finish()
    }
}
