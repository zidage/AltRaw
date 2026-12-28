//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

Popup {
    id: root
    objectName: "mixerChange"
    required property var panel
    property string action
    property string port
    property string inputName
    property var sources: []
    property var result: ({})
    readonly property bool removeGroup: action === "remove"
    readonly property bool removeInput: action === "removeInput"
    readonly property var destinations: removeGroup ? (panel.mixer.outputs || [])
        : removeInput ? [] : [{label: action === "add" ? qsTr("Add Input")
                                                      : qsTr("Replace %1").arg(inputName)}]
    readonly property var candidates: (panel.mixer.choices || []).filter(node =>
        removeGroup || !panel.inputs.some(input => input.id === node.id))
    modal: true
    focus: true
    parent: panel
    anchors.centerIn: parent
    width: panel.width
    padding: appTheme.spaceMd
    closePolicy: Popup.CloseOnEscape
    background: Rectangle {
        color: appTheme.bgDeepColor
        radius: appTheme.panelRadius
        border.color: appTheme.cardBorderColor
    }
    function showChange(operation, input) {
        action = operation
        port = input.port || ""
        inputName = input.label || ""
        sources = []
        result = ({})
        open()
        preview()
    }
    function preview() {
        const complete = destinations.every((_, i) => !!sources[i])
        result = complete ? panel.controller.previewMixerChange(panel.mixer.id, action, port, sources) : ({})
    }
    Connections {
        target: root.panel
        function onMixerChanged() { root.close() }
    }
    contentItem: ColumnLayout {
        spacing: appTheme.spaceMd
        Label {
            text: root.removeGroup ? qsTr("Remove %1?").arg(root.panel.title)
                : root.removeInput ? qsTr("Remove input %1?").arg(root.inputName)
                : qsTr("Choose a source")
            color: appTheme.textColor
            font.pixelSize: appTheme.fontSizeSection
            font.weight: appTheme.fontWeightHeading
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }
        Flickable {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(fields.implicitHeight, root.panel.height / 2)
            visible: root.destinations.length > 0
            contentHeight: fields.implicitHeight
            clip: true
            ScrollBar.vertical: ScrollBar {}
            ColumnLayout {
                id: fields
                width: parent.width
                Repeater {
                    model: root.visible ? root.destinations : []
                    ColumnLayout {
                        id: field
                        required property int index
                        required property var modelData
                        Layout.fillWidth: true
                        Label {
                            text: field.modelData.label
                            color: appTheme.textColor
                            wrapMode: Text.Wrap
                            Layout.fillWidth: true
                        }
                        AdjustmentCombo {
                            controlObjectName: "mixerReplacement"
                            showResetButton: false
                            model: QtObject {
                                readonly property string label: ""
                                readonly property bool enabled: root.panel.writable
                                readonly property var entries: [{label: qsTr("Select source")}].concat(root.candidates)
                                property int currentIndex: 0
                                function selectIndex(i) {
                                    currentIndex = i
                                    const id = entries[i].id
                                    root.sources[field.index] = !id ? null : root.removeGroup
                                        ? {id: field.modelData.id, port: field.modelData.port, source: id} : id
                                    root.preview()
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
            color: root.result.error ? appTheme.dangerColor : appTheme.textMutedColor
            wrapMode: Text.Wrap
            text: root.result.error || (root.result.detached?.length
                ? qsTr("These Grades will be disconnected. Adjustments and masks are kept.\n%1")
                    .arg(root.result.detached.join(", "))
                : !root.removeInput && !root.candidates.length ? qsTr("No other connected source")
                : root.removeInput ? qsTr("Other connections will be kept.") : "")
        }
        RowLayout {
            DialogActionButton {
                Layout.fillWidth: true
                buttonWidth: 0
                buttonHeight: appTheme.graphNameRowHeight
                objectName: "cancelMixerChange"
                text: qsTr("Cancel")
                onClicked: root.close()
            }
            DialogActionButton {
                Layout.fillWidth: true
                buttonWidth: 0
                buttonHeight: appTheme.graphNameRowHeight
                objectName: "confirmMixerChange"
                kind: "light"
                text: root.removeGroup || root.removeInput ? qsTr("Remove") : qsTr("Connect")
                enabled: root.panel.writable && !!root.result.detached
                onClicked: {
                    if (root.panel.submit(root.action, root.port, root.sources)) root.close()
                    else root.result = {error: root.panel.controller.lastError}
                }
            }
        }
    }
}
