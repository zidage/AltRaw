//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Controls.impl
import QtQuick.Layouts
import Alcedo.Main 1.0

ColumnLayout {
    id: root
    property var session: null
    required property var tool
    required property var mask
    required property var scroll
    spacing: appTheme.spaceSm

    component Heading: Label {
        color: appTheme.textColor
        font.family: appTheme.uiFontFamily
        font.pixelSize: appTheme.fontSizeSection
        font.weight: appTheme.fontWeightHeading
        Layout.fillWidth: true
    }

    RowLayout {
        Layout.fillWidth: true
        Heading { text: qsTr("Brush") }
        IconActionButton {
            objectName: "editorBrushUndo"
            compact: true
            iconSrc: "qrc:/panel_icons/reset.svg"
            actionName: qsTr("Undo")
            toolTipCommandId: "editor.undo"
            enabled: !!root.session && !root.tool.busy && root.session.actions.canUndo
            onClicked: root.session.Undo()
        }
        IconActionButton {
            objectName: "editorBrushRedo"
            compact: true
            iconSrc: "qrc:/panel_icons/retry.svg"
            actionName: qsTr("Redo")
            toolTipCommandId: "editor.redo"
            enabled: !!root.session && !root.tool.busy && root.session.actions.canRedo
            onClicked: root.session.Redo()
        }
        IconActionButton {
            objectName: "editorBrushCancel"
            compact: true
            iconSrc: "qrc:/panel_icons/close.svg"
            actionName: qsTr("Cancel Brush edits")
            onClicked: root.mask.cancel()
        }
        IconActionButton {
            id: keyboard
            compact: true
            iconSrc: "qrc:/panel_icons/keyboard.svg"
            actionName: qsTr("Brush shortcuts")
            toolTipCommandId: "brush.help"
            selected: root.tool.helpOpen
            onClicked: root.tool.helpOpen = !root.tool.helpOpen
            Popup {
                id: help
                x: keyboard.width - width
                y: keyboard.height
                width: root.width
                visible: root.tool.helpOpen
                padding: appTheme.spaceMd
                onClosed: root.tool.helpOpen = false
                closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
                background: Rectangle {
                    color: appTheme.bgDeepColor
                    border.color: appTheme.controlBorderColor
                    radius: appTheme.controlRadius
                }
                contentItem: ColumnLayout {
                    spacing: appTheme.spaceSm
                    RowLayout {
                        Heading { text: qsTr("Brush shortcuts") }
                        IconActionButton {
                            compact: true
                            iconSrc: "qrc:/panel_icons/close.svg"
                            actionName: qsTr("Close")
                            onClicked: root.tool.helpOpen = false
                        }
                    }
                    Repeater {
                        model: [
                            [qsTr("Drag horizontally to resize"), "brush.resize"],
                            [qsTr("Hold to erase"), "brush.erase"],
                            [qsTr("Diameter"), "brush.smaller", "brush.larger"],
                            [qsTr("Hardness"), "brush.lessFeather", "brush.moreFeather"],
                            [qsTr("Drag to pan"), "", "", qsTr("Space")],
                            [qsTr("Zoom"), "", "", qsTr("Wheel")],
                            [qsTr("Undo"), "editor.undo"],
                            [qsTr("Redo"), "editor.redo"],
                            [qsTr("Cancel or exit"), "mask.finishEdit"],
                            [qsTr("Confirm"), "mask.confirmEdit"],
                            [qsTr("Brush shortcuts"), "brush.help"]
                        ]
                        delegate: RowLayout {
                            id: row
                            required property var modelData
                            Layout.fillWidth: true
                            Label {
                                Layout.fillWidth: true
                                text: row.modelData[0]
                                color: appTheme.textColor
                                wrapMode: Text.Wrap
                                font.pixelSize: appTheme.fontSizeBody
                            }
                            KeyCapCombo {
                                commandId: row.modelData[1]
                                keys: row.modelData[3] ? [row.modelData[3]] : []
                            }
                            KeyCapCombo {
                                visible: commandId.length > 0
                                commandId: row.modelData[2] || ""
                            }
                        }
                    }
                }
            }
        }
    }
    AlertBadge {
        Layout.fillWidth: true
        text: root.tool.error
    }
    RowLayout {
        visible: root.tool.retryAvailable
        DialogActionButton {
            Layout.fillWidth: true
            text: qsTr("Retry")
            onClicked: root.tool.resolveFailure(true)
        }
        DialogActionButton {
            Layout.fillWidth: true
            text: qsTr("Discard unsaved strokes")
            onClicked: root.tool.resolveFailure(false)
        }
    }
    SegmentedCardSwitcher {
        id: modes
        Layout.fillWidth: true
        currentValue: root.tool.mode
        entries: [
            { label: qsTr("Paint"), value: "paint" },
            { label: qsTr("Erase"), value: "erase", enabled: root.tool.selected },
            { label: qsTr("Move"), value: "move", enabled: root.tool.selected }
        ]
        segmentDecoration: ColorImage {
            width: appTheme.iconOpticalSizeCompact
            height: width
            source: "qrc:/mask_icons/brush-" + parent.entry.value + ".svg"
            color: parent.selected ? modes.selectedInkColor : modes.textColor
        }
        onSelected: function(index, value) { root.tool.setMode(value) }
    }

    EditorDragSlider {
        partName: "editorBrushDiameter"
        enabled: root.tool.mode !== "move"
        label: qsTr("Diameter")
        from: 1
        to: root.tool.maximumDiameter
        precision: 0
        stepSize: 1
        suffix: " px"
        defaultValue: root.tool.defaultDiameter
        value: root.tool.diameter
        flickable: root.scroll
        updateEdit: function(v) { root.tool.diameter = v }
    }
    EditorDragSlider {
        partName: "editorBrushHardness"
        enabled: root.tool.mode !== "move"
        label: qsTr("Hardness")
        from: 0
        to: 100
        precision: 0
        stepSize: 1
        suffix: "%"
        defaultValue: 100
        value: root.tool.hardness
        flickable: root.scroll
        updateEdit: function(v) { root.tool.hardness = v }
        HoverHandler { id: hardnessHover }
        ToolTip.visible: hardnessHover.hovered && !dragging
        ToolTip.text: qsTr("Lower hardness softens the edge of new strokes. The inner dashed circle marks half strength.")
    }
    EditorDragSlider {
        partName: "editorBrushStrength"
        enabled: root.tool.mode !== "move"
        label: qsTr("Strength")
        from: 1
        to: 100
        precision: 0
        stepSize: 1
        suffix: "%"
        defaultValue: 100
        value: root.tool.strength
        flickable: root.scroll
        updateEdit: function(v) { root.tool.strength = v }
        HoverHandler { id: strengthHover }
        ToolTip.visible: strengthHover.hovered && !dragging
        ToolTip.text: qsTr("Below 100%, lift the brush and paint again to build up coverage. Retracing within one stroke counts only once.")
    }

    Rectangle {
        Layout.fillWidth: true
        Layout.topMargin: appTheme.spaceSm
        implicitHeight: 1
        color: appTheme.dividerColor
    }
    Heading { text: qsTr("Mask") }
    EditorDragSlider {
        partName: "editorBrushFeather"
        label: qsTr("Feather")
        from: 0
        to: 50
        stepSize: 0.1
        precision: 1
        suffix: " px"
        defaultValue: 0
        value: root.tool.feather
        flickable: root.scroll
        beginEdit: function() { root.tool.beginFeather() }
        updateEdit: function(v) { root.tool.updateFeather(v) }
        finishEdit: function() { root.tool.finishFeather() }
    }
    EditorDragSlider {
        partName: "editorBrushOpacity"
        enabled: root.tool.selected
        label: qsTr("Opacity")
        from: 0
        to: 100
        stepSize: 1
        precision: 0
        suffix: "%"
        defaultValue: 100
        value: root.tool.selected ? root.mask.maskOpacityPercent : 100
        flickable: root.scroll
        beginEdit: function() { root.mask.beginMaskOpacity() }
        updateEdit: function(v) { root.mask.updateMaskOpacity(v) }
        finishEdit: function() { root.mask.finishAnalyticControl() }
    }
    ThemeCheckBox {
        Layout.fillWidth: true
        enabled: root.tool.selected
        text: qsTr("Invert")
        checked: root.mask.maskInvert
        onToggled: root.mask.toggleMaskInvert(root.mask.selectedMaskNodeId, root.mask.selectedMaskId)
    }
}
