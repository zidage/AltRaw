//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import "ExtensionText.js" as ExtensionText
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

Flickable {
    id: page
    required property var entry
    property bool showTitle: true
    property var offsets: ({})
    readonly property string viewId: entry?.id || ""
    objectName: "editorPage_" + viewId
    clip: true
    boundsBehavior: Flickable.StopAtBounds
    contentWidth: width
    contentHeight: content.implicitHeight + 2 * inset
    readonly property int inset: showTitle ? appTheme.spaceMd : 0
    ScrollBar.vertical: AlcedoScrollBar {}
    property string restoredId: ""
    onContentYChanged: if (viewId && restoredId === viewId) offsets[viewId] = contentY
    function restore() {
        restoredId = viewId
        contentY = Math.max(0, Math.min(contentHeight - height, offsets[viewId] || 0))
    }
    onViewIdChanged: Qt.callLater(restore)
    Component.onCompleted: Qt.callLater(restore)
    ColumnLayout {
        id: content
        x: page.inset
        y: page.inset
        width: Math.max(0, page.width - 2 * page.inset)
        spacing: appTheme.spaceMd
        Label {
            visible: page.showTitle
            Layout.fillWidth: true
            text: ExtensionText.text(page.entry, page.entry?.label || "")
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: appTheme.textColor
            font.family: appTheme.uiFontFamily
            font.pixelSize: appTheme.fontSizeTitle
            font.weight: appTheme.fontWeightHeading
        }
        ExtensionView {
            entry: page.entry || {}
        }
        ExtensionSections {
            group: "editor.adjustments.sections/" + page.viewId
        }
    }
}
