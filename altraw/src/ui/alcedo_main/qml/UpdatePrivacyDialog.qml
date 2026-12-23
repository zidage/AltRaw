//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

Dialog {
    id: dialog
    objectName: "updatePrivacyDialog"
    required property var updates
    z: 30
    width: parent ? Math.min(parent.width - appTheme.spaceXl,
                             appTheme.welcomeEmptyContentWidth + padding * 2) : 0
    onAboutToShow: choices.reset()
    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    padding: appTheme.spaceXl
    background: Rectangle {
        color: appTheme.cardSurfaceColor
        radius: appTheme.panelRadius
        border.color: appTheme.cardBorderColor
    }
    Overlay.modal: Rectangle { color: appTheme.overlayColor }

    contentItem: ColumnLayout {
        spacing: appTheme.spaceLg
        Row {
            Repeater {
                model: ["Alt", "Raw"]
                Label {
                    required property string modelData
                    required property int index
                    text: modelData
                    color: index === 0 ? appTheme.accentColor : appTheme.textColor
                    font.family: appTheme.headlineFontFamily
                    font.pixelSize: appTheme.fontSizeHeadline
                    font.weight: appTheme.fontWeightHeading
                }
            }
        }
        Label {
            text: qsTr("Updates and privacy")
            color: appTheme.textColor
            font.family: appTheme.uiFontFamily
            font.pixelSize: appTheme.fontSizeSection
            font.weight: appTheme.fontWeightHeading
        }
        UpdatePrivacyRows {
            id: choices
            Layout.fillWidth: true
            updates: dialog.updates
        }
        WelcomeActionButton {
            objectName: "savePrivacyChoices"
            Layout.alignment: Qt.AlignRight
            text: qsTr("Save and continue")
            kind: "primary"
            onClicked: {
                if (choices.save())
                    dialog.accept()
            }
        }
    }
}
