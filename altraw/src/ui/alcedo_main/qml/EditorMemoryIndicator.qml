//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

Item {
    id: root
    objectName: "editorMemoryIndicator"
    required property var model
    implicitWidth: appTheme.iconButtonHitSizeCompact * 5
    implicitHeight: appTheme.iconButtonHitSizeCompact
    activeFocusOnTab: true
    readonly property var dataMap: model?.reading ?? ({})
    readonly property color gold: appTheme.backgroundTaskWorkingColor
    readonly property color ink: model?.severity === 2 ? appTheme.memoryLimitColor
                                 : model?.severity === 1 ? gold : appTheme.textMutedColor
    Accessible.role: Accessible.Indicator
    Accessible.name: qsTr("GPU memory")
    Accessible.description: [qsTr("Edit"), dataMap.edit?.deviceText ?? "—",
                             qsTr("Export"), dataMap.full?.deviceText ?? "—",
                             model?.reason ?? ""].join(" ")
    onVisibleChanged: if (!visible) dismiss()
    Connections {
        target: root.Window.window
        function onActiveChanged() { if (!root.Window.window.active) root.dismiss() }
    }
    onActiveFocusChanged: {
        if (activeFocus) showReport()
        else dismiss()
    }
    Keys.onEscapePressed: dismiss()
    Keys.onReturnPressed: toggleDetails()
    Keys.onSpacePressed: toggleDetails()
    Keys.onDownPressed: scroll(appTheme.spaceXl)
    Keys.onUpPressed: scroll(-appTheme.spaceXl)

    function scroll(delta) {
        view.contentY = Math.max(0, Math.min(view.contentY + delta, view.contentHeight - view.height))
    }
    function toggleDetails() {
        if (!popup.visible) showReport()
        else notes.visible = !notes.visible
    }
    function dismiss() {
        dwell.stop()
        leave.stop()
        popup.close()
    }
    function showReport() {
        if (!visible || !model || popup.visible) return
        const overlay = Overlay.overlay
        if (!overlay) return
        const pos = root.mapToItem(overlay, width, height)
        popup.x = Math.max(popup.margins, Math.min(pos.x - popup.width / 2,
                            overlay.width - popup.width - popup.margins))
        popup.y = pos.y + appTheme.spaceSm
        popup.open()
    }
    Component.onCompleted: model?.PhotoChanged.connect(dismiss)
    Component.onDestruction: model?.PhotoChanged.disconnect(dismiss)
    Timer { id: dwell; interval: 350; onTriggered: root.showReport() }
    Timer {
        id: leave
        interval: 240
        onTriggered: if (!hover.hovered && !inside.hovered && !root.activeFocus) root.dismiss()
    }
    HoverHandler {
        id: hover
        onHoveredChanged: {
            if (hovered) dwell.restart()
            else { dwell.stop(); leave.restart() }
        }
    }
    Rectangle {
        anchors.fill: parent
        color: "transparent"
        border.width: root.activeFocus ? 1 : 0
        border.color: appTheme.textMutedColor
        radius: appTheme.controlRadiusSmall
    }
    TapHandler { onTapped: popup.visible ? root.dismiss() : root.showReport() }
    RowLayout {
        anchors.fill: parent
        spacing: appTheme.spaceSm
        ColorImage {
            Layout.preferredWidth: appTheme.spaceLg
            Layout.preferredHeight: appTheme.spaceLg
            source: "qrc:/panel_icons/gpu.svg"
            color: appTheme.textMutedColor
        }
        Column {
            Layout.fillWidth: true
            CompactMeter { forecast: false }
            CompactMeter { forecast: true }
        }
    }
    component CompactMeter: RowLayout {
        id: row
        required property bool forecast
        readonly property var values: forecast ? root.dataMap.full : root.dataMap.edit
        width: parent.width
        height: appTheme.lineHeightSection
        spacing: appTheme.spaceSm
        EditorRowLabel {
            Layout.preferredWidth: appTheme.iconButtonHitSizeCompact - appTheme.spaceXs
            font.pixelSize: appTheme.fontSizeCaption
            displayText: row.forecast ? qsTr("Export") : qsTr("Edit")
            color: appTheme.textColor
        }
        Track {
            objectName: row.forecast ? "exportPressure" : "editPressure"
            Layout.fillWidth: true
            Layout.preferredHeight: appTheme.spaceXs
            forecast: row.forecast
            values: row.values
        }
        EditorRowLabel {
            objectName: row.forecast ? "exportReading" : "editReading"
            Layout.preferredWidth: appTheme.iconButtonHitSizeCompact * 2
            horizontalAlignment: Text.AlignRight
            font.family: appTheme.headlineFontFamily
            font.features: ({ "tnum": 1 })
            font.pixelSize: appTheme.fontSizeCaption
            font.weight: appTheme.fontWeightStrong
            color: !row.forecast && root.dataMap.earlier ? appTheme.textMutedColor : appTheme.textColor
            displayText: row.values ? (row.forecast ? "≈ " : "") + row.values.deviceText : "—"
        }
    }

    component Caption: Text {
        color: appTheme.textColor
        font.family: appTheme.uiFontFamily
        font.pixelSize: appTheme.fontSizeBody
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
    }
    component Value: Caption {
        font.family: appTheme.headlineFontFamily
        font.features: ({ "tnum": 1 })
        font.weight: appTheme.fontWeightStrong
    }
    component Track: Rectangle {
        id: track
        required property var values
        required property bool forecast
        color: appTheme.controlBorderColor
        readonly property real scaleBytes: root.dataMap.scale || 0
        readonly property real used: scaleBytes ? width * (values?.device ?? 0) / scaleBytes : 0
        readonly property bool hasLimit: forecast && !!values && scaleBytes > 0
                                          && root.dataMap.headroom !== undefined
        readonly property real limit: hasLimit ? width * root.dataMap.headroom / scaleBytes : width
        Rectangle {
            height: parent.height
            width: Math.min(track.used, track.limit)
            color: appTheme.editorSliderHandleColor
        }
        Item {
            x: track.limit
            width: Math.max(0, track.used - x)
            height: parent.height
            clip: true
            Repeater {
                model: parent.width > 0 ? Math.ceil(parent.width / appTheme.spaceXs) + 3 : 0
                Rectangle {
                    required property int index
                    x: (index - 1) * appTheme.spaceXs
                    anchors.verticalCenter: parent.verticalCenter
                    width: 1
                    height: parent.height * 2
                    rotation: 35
                    color: appTheme.editorSliderHandleColor
                }
            }
        }
        Rectangle {
            visible: track.hasLimit
            x: Math.min(track.width - 1, Math.round(track.limit))
            anchors.verticalCenter: parent.verticalCenter
            width: 1
            height: parent.height + appTheme.spaceXs
            color: appTheme.textColor
        }
    }
    component Meter: Column {
        id: meter
        required property var values
        required property bool forecast
        property string problem
        width: parent.width
        spacing: appTheme.spaceSm
        RowLayout {
            width: parent.width
            Caption {
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignBaseline
                font.pixelSize: appTheme.fontSizeTitle
                font.weight: appTheme.fontWeightStrong
                text: meter.forecast ? qsTr("Full-resolution export peak") : qsTr("Current edit")
            }
            Caption {
                Layout.alignment: Qt.AlignBaseline
                color: appTheme.textMutedColor
                font.pixelSize: appTheme.fontSizeCaption
                text: meter.forecast ? root.dataMap.extent ?? "" : root.dataMap.earlier
                      ? qsTr("Earlier frame") : root.dataMap.pending ? qsTr("Rendering") : meter.values ? qsTr("Measured") : ""
            }
        }
        Track {
            objectName: meter.forecast ? "exportMemoryBar" : "editMemoryBar"
            width: parent.width
            height: appTheme.spaceSm
            forecast: meter.forecast
            values: meter.values
        }
        Flow {
            width: parent.width
            visible: !!meter.values
            spacing: appTheme.spaceMd
            Repeater {
                model: ["device", "swap", "last"]
                Row {
                    required property string modelData
                    spacing: appTheme.spaceXs
                    visible: modelData === "device" || !!meter.values?.[modelData]
                    Caption {
                        font.pixelSize: appTheme.fontSizeCaption
                        anchors.baseline: amount.baseline
                        text: parent.modelData === "device" ? qsTr("GPU") : parent.modelData === "last"
                              ? qsTr("Last swap") : meter.forecast ? qsTr("Peak swap") : qsTr("Swap")
                    }
                    Value {
                        id: amount
                        text: meter.values?.[parent.modelData + "Text"] ?? ""
                        color: parent.modelData === "device" ? appTheme.textColor : root.gold
                    }
                }
            }
            Caption {
                visible: meter.forecast && !!text
                text: root.dataMap.headroom !== undefined ? root.dataMap.available ?? "" : ""
                color: appTheme.textMutedColor
                font.pixelSize: appTheme.fontSizeCaption
                topPadding: (appTheme.fontSizeBody - font.pixelSize) / 2
            }
        }
        Caption {
            width: parent.width
            visible: !meter.values || (meter.forecast && root.dataMap.withoutSwap === true)
            text: meter.values ? qsTr("Estimate without swap") : meter.problem
            color: meter.forecast && root.model?.severity === 2 ? root.ink : appTheme.textColor
        }
    }
    Popup {
        id: popup
        objectName: "memoryReport"
        parent: Overlay.overlay
        margins: appTheme.spaceSm
        padding: appTheme.spaceLg
        width: Math.min(appTheme.memoryReportWidth, Math.max(0, (parent?.width ?? 0) - 2 * margins))
        height: Math.min(body.implicitHeight + 2 * padding,
                         Math.max(0, (parent?.height ?? 0) - y - margins))
        onAboutToShow: root.model.inspect(true)
        onClosed: {
            root.model?.inspect(false)
            notes.visible = false
            view.contentY = 0
        }
        background: Rectangle {
            color: appTheme.bgDeepColor
            radius: appTheme.panelRadius
            border.color: appTheme.controlBorderColor
            HoverHandler {
                id: inside
                onHoveredChanged: if (!hovered) leave.restart()
            }
        }
        contentItem: Flickable {
            id: view
            Shortcut {
                sequence: "Escape"
                enabled: popup.visible && !root.activeFocus
                onActivated: root.dismiss()
            }
            clip: true
            contentHeight: body.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar {}
            Column {
                id: body
                width: view.width
                spacing: appTheme.spaceLg
                RowLayout {
                    width: parent.width
                    Caption {
                        Layout.fillWidth: true
                        text: qsTr("GPU memory")
                        font.pixelSize: appTheme.fontSizeSection
                        font.weight: appTheme.fontWeightHeading
                    }
                    Value { text: root.dataMap.range ?? "" }
                }
                Rectangle { width: parent.width; height: 1; color: appTheme.dividerColor }
                Meter {
                    forecast: false
                    values: root.dataMap.edit
                    problem: root.dataMap.measurement || qsTr("No measured frame")
                }
                Meter {
                    forecast: true
                    values: root.dataMap.full
                    problem: root.dataMap.pending ? qsTr("Checking memory") : root.dataMap.problem ?? ""
                }
                Caption {
                    width: parent.width
                    text: root.model?.reason ?? ""
                    color: root.model?.severity ? root.ink : appTheme.textColor
                }
                Rectangle { width: parent.width; height: 1; color: appTheme.dividerColor }
                RowLayout {
                    width: parent.width
                    visible: !!root.dataMap.details
                    Caption { text: qsTr("Memory details"); Layout.fillWidth: true }
                    ColorImage {
                        source: "qrc:/panel_icons/chevron-right.svg"
                        color: appTheme.iconColor
                        sourceSize.width: appTheme.spaceLg
                        sourceSize.height: appTheme.spaceLg
                        rotation: notes.visible ? 90 : 0
                    }
                    TapHandler { onTapped: root.toggleDetails() }
                }
                Caption {
                    id: notes
                    width: parent.width
                    visible: false
                    text: root.dataMap.details ?? ""
                }
            }
        }
    }
}
