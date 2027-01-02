//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ColumnLayout {
    id: page
    required property var runtime
    property string saved: ""
    readonly property bool dirty: address.text !== saved
    property bool showResult: true
    spacing: appTheme.spaceMd

    function resetPending() {
        saved = runtime.savedIndex()
        address.text = saved
        showResult = true
    }

    function applyPending() {
        if (!dirty)
            return true
        showResult = true
        if (!runtime.saveIndex(address.text))
            return false
        saved = runtime.savedIndex()
        return true
    }

    BentoTile {
        Layout.fillWidth: true
        Layout.topMargin: 26
        Layout.leftMargin: 34
        Layout.rightMargin: 34
        contentHeight: form.implicitHeight

        ColumnLayout {
            id: form
            width: parent.width
            spacing: appTheme.spaceMd

            Label {
                id: title
                text: qsTr("pip index URL")
                color: appTheme.textColor
                font.pixelSize: appTheme.fontSizeSection
                font.weight: appTheme.fontWeightStrong
            }

            TextField {
                id: address
                objectName: "pythonIndexUrl"
                Layout.fillWidth: true
                Accessible.name: title.text
                enabled: !page.runtime.checking
                selectByMouse: true
                inputMethodHints: Qt.ImhUrlCharactersOnly
                color: appTheme.textColor
                font.pixelSize: appTheme.fontSizeBody
                padding: appTheme.spaceMd
                onTextEdited: page.showResult = false
                background: Rectangle {
                    radius: appTheme.controlRadiusSmall
                    color: appTheme.controlFillColor
                    border.color: address.activeFocus ? appTheme.textMutedColor : appTheme.controlBorderColor
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: appTheme.spaceSm
                DialogActionButton {
                    objectName: "pythonResetIndex"
                    text: qsTr("Reset")
                    buttonHeight: 34
                    buttonWidth: implicitContentWidth + 2 * appTheme.spaceXl
                    enabled: !page.runtime.checking && address.text !== page.runtime.defaultIndex
                    onClicked: {
                        address.text = page.runtime.defaultIndex
                        page.showResult = false
                    }
                }
                Item { Layout.fillWidth: true }
                DialogActionButton {
                    objectName: "pythonCheckIndex"
                    text: page.runtime.checking ? qsTr("Checking…")
                        : page.dirty ? qsTr("Save and check") : qsTr("Check")
                    buttonHeight: 34
                    buttonWidth: implicitContentWidth + 2 * appTheme.spaceXl
                    enabled: !page.runtime.checking
                    onClicked: {
                        if (page.applyPending()) {
                            page.showResult = true
                            page.runtime.check()
                        }
                    }
                }
            }

            AlertBadge {
                objectName: "pythonIndexError"
                text: page.showResult ? page.runtime.error : ""
            }
            Label {
                Layout.fillWidth: true
                visible: page.showResult && !page.dirty && page.runtime.verified
                text: qsTr("NumPy and Pillow downloads verified.")
                color: appTheme.textMutedColor
                font.pixelSize: appTheme.fontSizeBody
                wrapMode: Text.Wrap
            }
        }
    }
}
