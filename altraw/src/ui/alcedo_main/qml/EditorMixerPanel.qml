//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "editorAdjustmentPanel_mixer"
    required property var controller
    required property bool editable
    readonly property var mixer: controller?.selectedMixer ?? ({})
    readonly property var inputs: mixer.inputs || []
    readonly property bool layerMixer: (mixer.mode ?? -1) >= 0
    readonly property bool writable: editable && !!controller?.canEditMaskGroupStructure
    readonly property string title: layerMixer ? qsTr("Layer Mixer") : qsTr("Parallel Mixer")
    spacing: appTheme.spaceSm

    function submit(action, port, sources) {
        return writable && controller.changeMixer(mixer.id, action, port, sources)
    }
    function move(from, to) {
        if (!writable || !layerMixer || !inputs[from] || !inputs[to] || from === to) return
        if (controller.moveLayerInput(mixer.id, inputs[from].port, mixer.id, inputs[to].port)) {
            rows.currentIndex = to
            rows.forceActiveFocus()
        }
    }
    component Heading: Label {
        font.family: appTheme.uiFontFamily
        font.pixelSize: appTheme.fontSizeSection
        font.weight: appTheme.fontWeightHeading
        color: appTheme.textColor
    }
    component Action: IconActionButton {
        compact: true
        enabled: root.writable
        iconSrc: "qrc:/panel_icons/dots.svg"
    }
    RowLayout {
        spacing: appTheme.spaceSm
        ColorImage {
            source: root.layerMixer ? "qrc:/panel_icons/nodes.svg" : "qrc:/panel_icons/columns-3.svg"
            color: appTheme.textColor
            Layout.preferredWidth: appTheme.iconOpticalSizeCompact
            Layout.preferredHeight: appTheme.iconOpticalSizeCompact
        }
        Heading { text: root.title; Layout.fillWidth: true }
        Action {
            actionName: qsTr("Mixer actions")
            onClicked: groupMenu.popup()
            AppContextMenu {
                id: groupMenu
                AppMenuItem {
                    text: qsTr("Remove Mixer…")
                    onTriggered: change.showChange("remove", {})
                }
            }
        }
    }
    Rectangle {
        Layout.fillWidth: true
        implicitHeight: appTheme.iconButtonHitSizeCompact
        color: appTheme.bgBaseColor
        radius: appTheme.controlRadiusSmall
        RowLayout {
            anchors.fill: parent
            anchors.margins: appTheme.spaceXs
            spacing: appTheme.spaceXs
            Repeater {
                model: [qsTr("Parallel"), qsTr("Layer")]
                DialogActionButton {
                    required property int index
                    required property string modelData
                    objectName: index ? "mixerLayer" : "mixerParallel"
                    readonly property bool current: root.layerMixer === (index === 1)
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    buttonWidth: 0
                    font.pixelSize: appTheme.fontSizeBody
                    buttonRadius: appTheme.controlRadiusSmall
                    text: modelData
                    iconSource: index ? "qrc:/panel_icons/nodes.svg" : "qrc:/panel_icons/columns-3.svg"
                    kind: current ? "light" : "normal"
                    enabled: root.writable
                    Accessible.selected: current
                    onClicked: if (!current) root.submit(index ? "layer" : "parallel", "", [])
                }
            }
        }
    }
    AdjustmentCombo {
        visible: root.layerMixer
        controlObjectName: "mixerCompositeMode"
        showResetButton: false
        model: QtObject {
            readonly property string label: qsTr("Composite Mode")
            readonly property bool enabled: root.writable && root.layerMixer
            readonly property int currentIndex: root.mixer.mode ?? -1
            readonly property var entries: [qsTr("Normal"), qsTr("Color"), qsTr("Luminosity"),
                qsTr("Multiply"), qsTr("Add"), qsTr("Screen"), qsTr("Soft Light"),
                qsTr("Difference")].map(label => ({label: label}))
            function selectIndex(i) {
                if (i === currentIndex) return
                root.submit("mode", String(i), [])
                // The combo must display the published mode until the session accepts this change.
                currentIndexChanged()
            }
        }
    }
    RowLayout {
        Heading { text: qsTr("Inputs"); Layout.fillWidth: true }
        Action {
            iconSrc: "qrc:/panel_icons/plus.svg"
            actionName: qsTr("Add Input")
            onClicked: addMenu.popup()
            AppContextMenu {
                id: addMenu
                AppMenuItem {
                    text: qsTr("New Grade")
                    onTriggered: root.controller.insertConnected("input", {source: root.mixer.id}, null)
                }
                AppMenuItem {
                    text: qsTr("Connect Existing Node…")
                    onTriggered: change.showChange("add", {})
                }
            }
        }
    }
    Rectangle {
        Layout.fillWidth: true
        Layout.preferredHeight: rows.contentHeight + 2 * appTheme.spaceXs
        Layout.minimumHeight: appTheme.iconButtonHitSizeCompact
        color: appTheme.bgBaseColor
        radius: appTheme.controlRadiusSmall
        ListView {
            id: rows
            objectName: "mixerInputs"
            anchors.fill: parent
            anchors.margins: appTheme.spaceXs
            clip: true
            spacing: appTheme.spaceXs
            model: root.inputs
            ScrollBar.vertical: ScrollBar {}
            property int dropIndex: -1
            Keys.onPressed: event => {
                if (!root.layerMixer || !(event.modifiers & Qt.ControlModifier)) return
                if (event.key !== Qt.Key_Up && event.key !== Qt.Key_Down) return
                root.move(currentIndex, currentIndex + (event.key === Qt.Key_Up ? -1 : 1))
                event.accepted = true
            }
            delegate: Rectangle {
                id: row
                required property int index
                required property var modelData
                width: rows.width
                height: appTheme.iconButtonHitSizeCompact
                color: hover.hovered ? appTheme.hoverColor : "transparent"
                radius: appTheme.controlRadiusSmall
                border.width: rows.dropIndex === index || (ListView.isCurrentItem && rows.activeFocus) ? 1 : 0
                border.color: appTheme.textColor
                HoverHandler { id: hover }
                RowLayout {
                    anchors.fill: parent
                    spacing: appTheme.spaceXs
                    AbstractButton {
                        objectName: "mixerInputGrip"
                        id: grip
                        visible: root.layerMixer
                        enabled: root.writable
                        Layout.preferredWidth: appTheme.layerIconHitSize
                        Layout.fillHeight: true
                        Accessible.name: qsTr("Move %1").arg(row.modelData.label)
                        onClicked: moveMenu.popup()
                        Keys.onUpPressed: root.move(row.index, row.index - 1)
                        Keys.onDownPressed: root.move(row.index, row.index + 1)
                        ColorImage {
                            anchors.centerIn: parent
                            source: "qrc:/panel_icons/grip-vertical.svg"
                            color: grip.activeFocus ? appTheme.textColor : appTheme.textMutedColor
                            width: appTheme.layerIconGlyphSize
                            height: width
                        }
                        MouseArea {
                            anchors.fill: parent
                            preventStealing: true
                            cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                            property real start
                            property bool moving
                            onPressed: mouse => {
                                start = mouse.y
                                moving = false
                                grip.forceActiveFocus()
                            }
                            onPositionChanged: mouse => {
                                if (Math.abs(mouse.y - start) >= Qt.styleHints.startDragDistance) moving = true
                                if (!moving) return
                                const p = mapToItem(rows.contentItem, mouse.x, mouse.y)
                                rows.dropIndex = rows.indexAt(p.x, p.y)
                            }
                            onCanceled: rows.dropIndex = -1
                            onReleased: {
                                const target = rows.dropIndex
                                rows.dropIndex = -1
                                if (moving) root.move(row.index, target)
                                else moveMenu.popup()
                            }
                        }
                        AppContextMenu {
                            id: moveMenu
                            AppMenuItem {
                                text: qsTr("Move Up")
                                enabled: row.index > 0
                                onTriggered: root.move(row.index, row.index - 1)
                            }
                            AppMenuItem {
                                text: qsTr("Move Down")
                                enabled: row.index + 1 < rows.count
                                onTriggered: root.move(row.index, row.index + 1)
                            }
                        }
                    }
                    AbstractButton {
                        id: source
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Accessible.name: qsTr("Go to %1").arg(row.modelData.label)
                        onClicked: root.controller.selectNode(row.modelData.id)
                        ToolTip.visible: hovered && name.truncated
                        ToolTip.text: row.modelData.label
                        contentItem: RowLayout {
                            spacing: appTheme.spaceSm
                            ColorImage {
                                source: "qrc:/panel_icons/" + row.modelData.icon + ".svg"
                                color: appTheme.textColor
                                Layout.preferredHeight: appTheme.iconOpticalSizeCompact
                                Layout.preferredWidth: appTheme.iconOpticalSizeCompact
                            }
                            Label {
                                id: name
                                Layout.fillWidth: true
                                text: row.modelData.label
                                color: appTheme.textColor
                                font.pixelSize: appTheme.fontSizeBody
                                elide: Text.ElideRight
                                font.underline: source.visualFocus
                            }
                        }
                    }
                    Action {
                        actionName: qsTr("Input actions for %1").arg(row.modelData.label)
                        onClicked: inputMenu.popup()
                        AppContextMenu {
                            id: inputMenu
                            AppMenuItem {
                                text: qsTr("Reconnect…")
                                onTriggered: change.showChange("reconnect", row.modelData)
                            }
                            AppMenuItem {
                                text: qsTr("Remove Input…")
                                enabled: rows.count > 2
                                onTriggered: change.showChange("removeInput", row.modelData)
                            }
                        }
                    }
                }
            }
        }
    }
    Label {
        Layout.fillWidth: true
        visible: text.length > 0
        text: root.controller?.lastError || ""
        color: appTheme.dangerColor
        wrapMode: Text.Wrap
    }
    Item { Layout.fillHeight: true }
    EditorMixerChange {
        id: change
        panel: root
    }
}
