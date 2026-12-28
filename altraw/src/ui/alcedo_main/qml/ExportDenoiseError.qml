//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Layouts

ColumnLayout {
    id: root

    required property string text
    required property string detail
    required property bool modelMissing
    required property bool turnOffEnabled
    signal manageRequested()
    signal turnOffRequested()

    readonly property int indent: appTheme.iconOpticalSizeCompact + appTheme.spaceSm

    spacing: appTheme.spaceXs

    AlertBadge {
        text: root.text
    }

    InlineActionRow {
        Layout.leftMargin: root.indent

        leading: InlineActionButton {
            objectName: "exportQueueDetailsToggle"
            visible: root.detail.length > 0 && root.detail !== root.text
            flat: true
            expanded: diagnostics.detailsOpen
            text: qsTranslate("ViewportRenderAlert", "Show Details")
            expandedText: qsTranslate("ViewportRenderAlert", "Hide Details")
            onClicked: diagnostics.detailsOpen = !diagnostics.detailsOpen
        }

        actions: [
            InlineActionButton {
                objectName: "exportQueueManageAiModelsButton"
                visible: root.modelMissing
                text: qsTranslate("ExportInspectorPanel", "Manage")
                onClicked: root.manageRequested()
            },
            InlineActionButton {
                objectName: "exportQueueTurnOffAiDenoiseButton"
                enabled: root.turnOffEnabled
                text: qsTranslate("ExportInspectorPanel", "Turn Off AI Denoise")
                onClicked: root.turnOffRequested()
            }
        ]
    }

    ErrorDetails {
        id: diagnostics
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.leftMargin: root.indent
        detail: root.detail
        showToggle: false
        visible: detailsOpen
    }
}
