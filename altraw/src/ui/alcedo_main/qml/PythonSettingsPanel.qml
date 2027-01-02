//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ColumnLayout {
    id: page
    required property var runtime
    readonly property string index: address.text
    readonly property string failure: showResult ? runtime.error : ""
    property string saved: ""
    readonly property bool dirty: address.text !== saved
    property bool showResult: true
    spacing: appTheme.spaceMd

    function resetPending() {
        saved = runtime.savedIndex()
        address.text = saved
        showResult = runtime.checking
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

            RowLayout {
                Layout.fillWidth: true
                spacing: appTheme.spaceSm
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
                    onTextChanged: page.showResult = false
                    background: Rectangle {
                        radius: appTheme.controlRadiusSmall
                        color: appTheme.controlFillColor
                        border.color: address.activeFocus ? appTheme.textMutedColor : appTheme.controlBorderColor
                    }
                }
                IconActionButton {
                    objectName: "pythonResetIndex"
                    compact: true
                    iconSrc: "qrc:/panel_icons/reset.svg"
                    actionName: qsTr("Reset")
                    enabled: !page.runtime.checking && address.text !== page.runtime.defaultIndex
                    onClicked: {
                        address.text = page.runtime.defaultIndex
                        page.showResult = false
                    }
                }
                IconActionButton {
                    objectName: "pythonCheckIndex"
                    compact: true
                    enabled: !page.runtime.checking
                    readonly property bool passed: page.showResult && page.runtime.verified
                    actionName: page.runtime.checking ? qsTr("Checking…")
                        : page.dirty ? qsTr("Save and check connectivity") : qsTr("Check connectivity")
                    iconSrc: page.runtime.checking ? "" : page.failure ? "qrc:/panel_icons/close.svg"
                             : passed ? "qrc:/panel_icons/check.svg" : "qrc:/panel_icons/heart-check.svg"
                    iconColorDefault: page.failure ? appTheme.dangerColor
                                      : passed ? appTheme.plotChannelGreenColor : appTheme.iconColor
                    BusyIndicator {
                        anchors.centerIn: parent
                        width: appTheme.iconOpticalSizeCompact
                        height: width
                        running: page.runtime.checking
                    }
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
                text: page.failure.split("\n")[0]
                detail: page.failure
            }
        }
    }
}
