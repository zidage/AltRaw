//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ColumnLayout {
    id: rows
    required property var updates
    readonly property var preferences: updates ? updates.privacy : null
    property bool automatic: false
    property bool statistics: false
    property bool dirty: false
    property bool saveFailed: false
    spacing: appTheme.spaceMd

    function reset() {
        automatic = !!preferences && preferences.automaticChecks
        statistics = !!preferences && preferences.usageStatistics
        dirty = false
        saveFailed = false
    }

    function save() {
        saveFailed = !preferences || !preferences.Save(automatic, statistics)
        if (!saveFailed)
            dirty = false
        return !saveFailed
    }

    component Rule: Rectangle {
        Layout.fillWidth: true
        Layout.preferredHeight: 1
        color: appTheme.cardBorderColor
    }

    Rule {}
    ThemeSwitch {
        objectName: "automaticUpdateChecks"
        enabled: !!rows.updates && rows.updates.enabled
        text: qsTr("Automatically check for updates at startup")
        checked: rows.automatic && enabled
        onToggled: function(value) {
            rows.automatic = value
            rows.dirty = true
        }
    }
    Rule {}
    ThemeSwitch {
        objectName: "participateInUsageStatistics"
        text: qsTr("Participate in usage statistics")
        checked: rows.statistics
        onToggled: function(value) {
            rows.statistics = value
            rows.dirty = true
        }
    }
    Rule {}
    RowLayout {
        Layout.fillWidth: true
        Label {
            Layout.fillWidth: true
            text: qsTr("Privacy notice")
            color: appTheme.textColor
            font.family: appTheme.uiFontFamily
            font.pixelSize: appTheme.fontSizeBody
        }
        WelcomeActionButton {
            objectName: "readPrivacyNotice"
            text: qsTr("Read")
            kind: "quiet"
            compact: true
            onClicked: notice.open()
        }
    }
    Label {
        Layout.fillWidth: true
        visible: rows.saveFailed
        text: qsTr("Could not save your privacy choices. Check write access and try again.")
        color: appTheme.dangerColor
        font.family: appTheme.uiFontFamily
        font.pixelSize: appTheme.fontSizeBody
        wrapMode: Text.WordWrap
    }
    PrivacyNoticeDialog { id: notice }
}
