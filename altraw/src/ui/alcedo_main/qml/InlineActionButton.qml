//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Controls.impl
import QtQuick.Layouts

Button {
    id: control

    property string expandedText: ""
    readonly property bool disclosure: expandedText.length > 0
    property bool expanded: false
    readonly property color ink: !enabled || (flat && !hovered && !visualFocus && !down)
                                 ? appTheme.textMutedColor : appTheme.textColor

    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
    padding: 0
    horizontalPadding: flat ? 0 : appTheme.spaceSm
    // Keep the same width for both translations of a disclosure.
    implicitWidth: leftPadding + rightPadding + (disclosure
        ? Math.ceil(Math.max(metrics.advanceWidth(text), metrics.advanceWidth(expandedText)))
          + appTheme.spaceXs + appTheme.layerIconGlyphSize
        : contentItem.implicitWidth)
    implicitHeight: Math.max(appTheme.inlineActionHeight, contentItem.implicitHeight)
    hoverEnabled: true
    font.family: appTheme.uiFontFamily
    font.pixelSize: appTheme.fontSizeBody
    font.weight: appTheme.fontWeightRegular
    Accessible.name: label.text

    FontMetrics { id: metrics; font: control.font }

    contentItem: Row {
        spacing: appTheme.spaceXs

        Label {
            id: label
            anchors.verticalCenter: parent.verticalCenter
            text: control.expanded && control.disclosure ? control.expandedText : control.text
            textFormat: Text.PlainText
            font: control.font
            color: control.ink
        }

        IconImage {
            visible: control.disclosure
            anchors.verticalCenter: parent.verticalCenter
            width: appTheme.layerIconGlyphSize
            height: width
            sourceSize: Qt.size(appTheme.iconSourceSizeCompact, appTheme.iconSourceSizeCompact)
            source: "qrc:/panel_icons/chevron-right.svg"
            color: control.ink
            rotation: control.expanded ? 90 : 0
            Behavior on rotation {
                enabled: !appTheme.reduceMotion
                NumberAnimation { duration: appTheme.motionFadeMs; easing.type: Easing.OutCubic }
            }
        }
    }

    background: Rectangle {
        radius: appTheme.badgeRadius
        color: control.flat ? "transparent"
                            : control.down ? appTheme.controlPressedFillColor
                            : control.hovered ? appTheme.controlHoveredFillColor
                                              : appTheme.controlFillColor
        border.width: control.visualFocus ? 1 : 0
        border.color: appTheme.textColor
    }
}
