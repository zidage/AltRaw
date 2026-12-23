//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

Dialog {
    id: dialog
    objectName: "privacyNotice"
    z: 35
    width: parent ? Math.min(parent.width - appTheme.spaceXl, appTheme.welcomeCardWidth * 0.6) : 0
    height: parent ? Math.min(parent.height - appTheme.spaceXl, appTheme.welcomeCardHeight) : 0
    onAboutToShow: scroll.contentItem.contentY = 0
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
        RowLayout {
            Layout.fillWidth: true
            Label {
                Layout.fillWidth: true
                text: qsTr("Privacy notice")
                color: appTheme.textColor
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeSection
                font.weight: appTheme.fontWeightHeading
            }
            WelcomeActionButton {
                text: qsTr("Back")
                kind: "quiet"
                compact: true
                onClicked: dialog.close()
            }
        }
        ScrollView {
            id: scroll
            Layout.fillHeight: true
            Layout.fillWidth: true
            contentWidth: availableWidth
            clip: true
            ColumnLayout {
                width: scroll.availableWidth - appTheme.spaceLg
                spacing: appTheme.spaceMd
                Paragraph { heading: true; text: qsTr("Software updates") }
                Paragraph { text: qsTr("Allow startup checks to receive version notifications. You can always check manually when updates are available in this build. Download and installation each require your confirmation.") }
                Paragraph { text: qsTr("Both checks request a release list and its signature from static.aoraw.org. The address includes your platform and release channel. Checks do not send photos, file paths, EXIF or edits.") }
                Paragraph { heading: true; text: qsTr("Usage statistics") }
                Paragraph { text: qsTr("If you opt in, AltRaw sends a count to metrics.aoraw.org when you open or return to the app, at most once per UTC day. The message marks the first use of the day, week (starting Monday) and month. AltRaw stores the last attempt date locally and creates no device or user ID.") }
                Paragraph { text: qsTr("The counter stores the date and three totals until the project deletes them. It stores no IP addresses or individual reports. Turning statistics off stops future reports. Individual counts cannot be removed from existing totals.") }
                Paragraph { heading: true; text: qsTr("Network services") }
                Paragraph { text: qsTr("Cloudflare processes IP addresses and request information for delivery and abuse prevention. Manual checks, downloads and opening the LUT or AI model catalog also use the network. Disabling statistics does not stop these requests.") }
                Paragraph { text: qsTr("Separate analysis of update and download requests can still use a code derived from the IP address to estimate usage. The statistics switch controls only the daily count.") }
                Paragraph { heading: true; text: qsTr("Your choices") }
                Paragraph { text: qsTr("Change either choice in Settings → Updates. Both are optional. You can manage, edit and export photos locally with both off. For questions, contact the maintainers at github.com/zidage/AltRaw/discussions. Do not post private data there.") }
            }
        }
    }

    component Paragraph: Label {
        property bool heading: false
        Layout.fillWidth: true
        color: heading ? appTheme.textColor : appTheme.textMutedColor
        font.family: appTheme.uiFontFamily
        font.pixelSize: heading ? appTheme.fontSizeTitle : appTheme.fontSizeBody
        font.weight: heading ? appTheme.fontWeightStrong : appTheme.fontWeightRegular
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
    }
}
