//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

// Shared by inline errors and the viewport. Keep the full provider message as plain text.
ColumnLayout {
    id: root

    required property string detail
    property bool centered: false
    property bool showToggle: true
    property bool detailsOpen: false
    readonly property color secondaryColor: centered ? appTheme.viewportAlertSecondaryTextColor
                                                     : appTheme.textMutedColor

    spacing: 0
    onDetailChanged: {
        detailsOpen = false
        detailFlick.contentY = 0
        copiedTimer.stop()
    }

    function copyDetail() {
        detailText.selectAll()
        detailText.copy()
        detailText.deselect()
        copiedTimer.restart()
    }

    AbstractButton {
        id: detailsToggle
        objectName: "viewportRenderAlertDetailsToggle"
        Layout.alignment: root.centered ? Qt.AlignHCenter : Qt.AlignLeft
        visible: root.showToggle && root.detail.length > 0
        hoverEnabled: true
        padding: 0
        text: root.detailsOpen ? qsTranslate("ViewportRenderAlert", "Hide Details")
                               : qsTranslate("ViewportRenderAlert", "Show Details")
        Accessible.name: text
        onClicked: root.detailsOpen = !root.detailsOpen

        readonly property color inkColor: hovered || visualFocus
                                          ? appTheme.textColor
                                          : root.secondaryColor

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

    Rectangle {
        id: detailWell
        objectName: "viewportRenderAlertDetail"
        Layout.fillWidth: true
        Layout.topMargin: appTheme.spaceSm
        Layout.preferredHeight: detailFlick.height + 2 * appTheme.spaceSm
        visible: root.detailsOpen && root.detail.length > 0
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
                             Math.ceil(lineHeight * appTheme.viewportAlertDetailMaxLines))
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
                // Reserve the scrollbar width before wrapping so overflow cannot change the width.
                width: Math.max(0, detailFlick.width - appTheme.spaceMd)
                objectName: "errorDetailText"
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
            objectName: "viewportRenderAlertCopyButton"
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
            ToolTip.text: copiedTimer.running ? qsTranslate("ViewportRenderAlert", "Copied")
                                              : qsTranslate("ViewportRenderAlert", "Copy")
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
                           : root.secondaryColor
                }
            }
        }

        Timer {
            id: copiedTimer
            interval: appTheme.viewportAlertCopiedMs
        }
    }
}
