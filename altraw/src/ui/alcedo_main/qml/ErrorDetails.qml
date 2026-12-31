//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

// Show the shared diagnostic below an inline warning.
ColumnLayout {
    id: root

    required property string detail
    property bool detailsOpen: false

    spacing: 0
    onDetailChanged: detailsOpen = false

    AbstractButton {
        id: detailsToggle
        objectName: "viewportRenderAlertDetailsToggle"
        Layout.alignment: Qt.AlignLeft
        visible: root.detail.length > 0
        hoverEnabled: true
        padding: 0
        text: root.detailsOpen ? qsTranslate("ViewportRenderAlert", "Hide Details")
                               : qsTranslate("ViewportRenderAlert", "Show Details")
        Accessible.name: text
        onClicked: root.detailsOpen = !root.detailsOpen

        readonly property color inkColor: hovered || visualFocus
                                          ? appTheme.textColor
                                          : appTheme.textMutedColor

        contentItem: Row {
            spacing: appTheme.spaceXs

            Label {
                anchors.verticalCenter: parent.verticalCenter
                text: detailsToggle.text
                color: detailsToggle.inkColor
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeBody
            }

            IconImage {
                anchors.verticalCenter: parent.verticalCenter
                width: appTheme.layerIconGlyphSize
                height: appTheme.layerIconGlyphSize
                sourceSize: Qt.size(appTheme.iconSourceSizeCompact, appTheme.iconSourceSizeCompact)
                source: "qrc:/panel_icons/chevron-right.svg"
                color: detailsToggle.inkColor
                rotation: root.detailsOpen ? 90 : 0
                Behavior on rotation {
                    enabled: !appTheme.reduceMotion
                    NumberAnimation { duration: appTheme.motionFadeMs; easing.type: Easing.OutCubic }
                }
            }
        }
    }

    RenderErrorDetail {
        Layout.fillWidth: true
        Layout.topMargin: appTheme.spaceSm
        visible: root.detailsOpen && root.detail.length > 0
        detail: root.detail
    }
}
