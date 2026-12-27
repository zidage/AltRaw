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
    implicitWidth: appTheme.spaceLg + appTheme.spaceMd
    implicitHeight: implicitWidth
    activeFocusOnTab: true
    readonly property var dataMap: model && popup.visible ? model.reading : ({})
    readonly property color gold: appTheme.backgroundTaskWorkingColor
    readonly property color ink: model?.severity === 2 ? appTheme.memoryLimitColor
                                 : model?.severity === 1 ? gold : appTheme.textMutedColor
    Accessible.role: Accessible.Indicator
    Accessible.name: qsTr("GPU memory")
    Accessible.description: model?.reason ?? ""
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
    ColorImage {
        anchors.centerIn: parent
        width: appTheme.spaceLg
        height: width
        source: "qrc:/panel_icons/gpu.svg"
        color: root.ink
    }
    ColorImage {
        objectName: "memoryLimitMark"
        visible: root.model?.severity === 2
        anchors.verticalCenter: parent.verticalCenter
        x: parent.width - appTheme.spaceXs - width / 2
        width: appTheme.iconOpticalSizeCompact
        height: width
        source: "qrc:/panel_icons/exclamation-mark.svg"
        color: root.ink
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
    component Stripes: Item {
        clip: true
        Repeater {
            model: parent.visible && parent.width > 0 ? Math.ceil(parent.width / appTheme.spaceSm) + 3 : 0
            Rectangle {
                required property int index
                x: (index - 1) * appTheme.spaceSm
                anchors.verticalCenter: parent.verticalCenter
                width: appTheme.spaceXs
                height: parent.height * 2
                rotation: 35
                color: root.gold
            }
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
                font.pixelSize: appTheme.fontSizeTitle
                font.weight: appTheme.fontWeightStrong
                text: meter.forecast ? qsTr("Full-resolution export peak") : qsTr("Current edit")
            }
            Caption {
                color: appTheme.textMutedColor
                font.pixelSize: appTheme.fontSizeCaption
                text: meter.forecast ? root.dataMap.extent ?? "" : root.dataMap.earlier
                      ? qsTr("Earlier frame") : root.dataMap.pending ? qsTr("Rendering") : meter.values ? qsTr("Measured") : ""
            }
        }
        Rectangle {
            id: track
            objectName: meter.forecast ? "exportMemoryBar" : "editMemoryBar"
            visible: !!meter.values
            width: parent.width
            height: appTheme.spaceMd
            color: appTheme.controlBorderColor
            function segment(bytes) {
                const scale = root.dataMap.scale
                return scale > 0 && bytes > 0 ? width * Math.min(1, bytes / scale) : 0
            }
            Rectangle {
                id: gpu
                height: parent.height
                width: track.segment(meter.values?.device)
                color: appTheme.editorSliderHandleColor
            }
            Stripes {
                objectName: meter.forecast ? "exportHistory" : "lastSwap"
                x: gpu.width
                width: track.segment(meter.values?.last)
                height: parent.height
            }
            Rectangle {
                objectName: meter.forecast ? "exportSwap" : "currentSwap"
                x: gpu.width
                width: track.segment(meter.values?.swap)
                height: parent.height
                color: root.gold
            }
            Repeater {
                model: 11
                Rectangle {
                    required property int index
                    x: Math.round((index + 1) * track.width / 12)
                    anchors.bottom: parent.bottom
                    width: 1
                    height: appTheme.spaceXs
                    color: appTheme.bgDeepColor
                }
            }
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
                    Stripes {
                        width: appTheme.spaceMd
                        height: appTheme.spaceSm
                        anchors.verticalCenter: parent.verticalCenter
                        visible: parent.modelData === "last"
                    }
                    Caption {
                        font.pixelSize: appTheme.fontSizeCaption
                        anchors.verticalCenter: parent.verticalCenter
                        text: parent.modelData === "device" ? qsTr("GPU") : parent.modelData === "last"
                              ? qsTr("Last swap") : meter.forecast ? qsTr("Est. swap") : qsTr("Swap")
                    }
                    Value {
                        text: meter.values?.[parent.modelData + "Text"] ?? ""
                        color: parent.modelData === "device" ? appTheme.textColor : root.gold
                    }
                }
            }
            Caption {
                visible: !meter.forecast && !meter.values?.swap && !meter.values?.last && !!text
                text: root.dataMap.available ?? ""
                color: appTheme.textMutedColor
                font.pixelSize: appTheme.fontSizeCaption
                topPadding: (appTheme.fontSizeBody - font.pixelSize) / 2
            }
        }
        Caption {
            width: parent.width
            visible: !meter.values
            text: meter.problem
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
                        text: root.model?.reason ?? ""
                        color: root.model?.severity ? root.ink : appTheme.textColor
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
                    problem: root.dataMap.problem ?? ""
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
