import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

// An inline error stays on its parent's surface. Only the icon carries the warning color.
ColumnLayout {
    id: root

    property string text: ""
    property string detail: ""

    visible: text.length > 0
    Layout.fillWidth: true
    spacing: appTheme.spaceXs
    Accessible.role: Accessible.AlertMessage
    Accessible.name: text

    RowLayout {
        Layout.fillWidth: true
        spacing: appTheme.spaceSm

        IconImage {
            Layout.alignment: Qt.AlignTop
            Layout.preferredWidth: appTheme.iconOpticalSizeCompact
            Layout.preferredHeight: appTheme.iconOpticalSizeCompact
            sourceSize: Qt.size(appTheme.iconSourceSizeCompact, appTheme.iconSourceSizeCompact)
            source: "qrc:/panel_icons/alert-triangle.svg"
            color: appTheme.dangerColor
            Accessible.ignored: true
        }

        Label {
            objectName: "inlineErrorMessage"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: root.text
            textFormat: Text.PlainText
            color: appTheme.textColor
            wrapMode: Text.Wrap
            font.family: appTheme.uiFontFamily
            font.pixelSize: appTheme.fontSizeCaption
            font.weight: appTheme.fontWeightStrong
        }
    }

    Loader {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.leftMargin: appTheme.iconOpticalSizeCompact + appTheme.spaceSm
        active: root.visible && root.detail.length > 0 && root.detail !== root.text
        visible: active
        sourceComponent: ErrorDetails {
            detail: root.detail
        }
    }
}
