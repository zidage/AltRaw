//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl

// The same selectable diagnostic and copy action for viewport, export and inline errors.
Rectangle {
    id: root
    required property string detail
    property int maxLines: appTheme.viewportAlertDetailMaxLines
    property string namePrefix: "viewportRenderAlert"
    objectName: namePrefix + "Detail"
    implicitHeight: Math.max(detailFlick.height + 2 * appTheme.spaceSm,
                             copyButton.height + 2 * appTheme.spaceXs)
    onDetailChanged: {
        detailFlick.contentY = 0
        copiedTimer.stop()
    }

    function copyDetail() {
        detailText.selectAll()
        detailText.copy()
        detailText.deselect()
        copiedTimer.restart()
    }

    radius: appTheme.controlRadius
    color: appTheme.viewportAlertDetailFillColor
    border.width: 1
    border.color: appTheme.glassStrokeColor

    Flickable {
        id: detailFlick
        anchors.left: parent.left
        anchors.right: copyButton.left
        anchors.top: parent.top
        anchors.leftMargin: appTheme.spaceMd
        anchors.rightMargin: appTheme.spaceXs
        anchors.topMargin: appTheme.spaceSm
        // Whole lines of the laid-out text (the line height of the mono font with its
        // fallbacks), up to viewportAlertDetailMaxLines.
        readonly property real lineHeight: detailText.lineCount > 0
                                           ? detailText.contentHeight / detailText.lineCount
                                           : detailText.font.pixelSize
        height: Math.min(detailText.implicitHeight,
                         Math.ceil(lineHeight * root.maxLines))
        contentWidth: width
        contentHeight: detailText.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        readonly property bool overflows: contentHeight > height + 1

        ScrollBar.vertical: AlcedoScrollBar {
            policy: detailFlick.overflows ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
        }

        TextEdit {
            id: detailText
            objectName: "errorDetailText"
            // Keep the gutter stable. The wrapped text height determines scrollbar visibility.
            width: Math.max(0, detailFlick.width - appTheme.spaceSm)
            text: root.detail
            textFormat: TextEdit.PlainText
            readOnly: true
            selectByMouse: true
            wrapMode: TextEdit.WrapAtWordBoundaryOrAnywhere
            color: appTheme.textColor
            selectedTextColor: appTheme.bgCanvasColor
            selectionColor: appTheme.textColor
            font.family: appTheme.monoFontFamily
            font.pixelSize: appTheme.fontSizeCaption
        }
    }

    AbstractButton {
        id: copyButton
        objectName: root.namePrefix + "CopyButton"
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.rightMargin: appTheme.spaceXs
        anchors.topMargin: appTheme.spaceXs
        width: appTheme.layerIconHitSize
        height: appTheme.layerIconHitSize
        hoverEnabled: true
        padding: 0
        Accessible.name: qsTranslate("ViewportRenderAlert", "Copy")
        ToolTip.visible: hovered || copiedTimer.running
        ToolTip.text: copiedTimer.running ? qsTranslate("ViewportRenderAlert", "Copied") : qsTranslate("ViewportRenderAlert", "Copy")
        onClicked: root.copyDetail()

        contentItem: Item {
            IconImage {
                anchors.centerIn: parent
                width: appTheme.layerIconGlyphSize
                height: appTheme.layerIconGlyphSize
                sourceSize: Qt.size(appTheme.iconSourceSizeCompact,
                                    appTheme.iconSourceSizeCompact)
                source: "qrc:/panel_icons/clipboard.svg"
                color: copyButton.hovered || copyButton.visualFocus
                       ? appTheme.textColor
                       : appTheme.viewportAlertSecondaryTextColor
            }
        }
    }

    Timer {
        id: copiedTimer
        interval: appTheme.viewportAlertCopiedMs
    }
}
