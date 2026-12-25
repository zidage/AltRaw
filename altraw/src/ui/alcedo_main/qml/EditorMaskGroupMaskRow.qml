import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

// One Mask row inside an EditorMaskGroupDelegate body. The row carries its own
// (NodeId, MaskId): selection and delete commands target this Mask even when
// another Mask is currently selected for editing.
//
// Selection follows docs/VI/README.md: the row keeps its fill, text, and SVG
// colors and changes only its neutral outer outline.
Item {
    id: root
    objectName: "editorMaskGroupMaskRow"

    property string nodeId: ""
    property string maskId: ""
    property string sourceKind: ""
    property string displayName: ""
    property bool maskEnabled: true
    property bool deletionProtected: false
    property bool maskInverted: false
    property real opacityValue: 1.0
    property bool selected: false
    // Row commands (delete) share the group admission rule: the session
    // must be editable, no node command may be in flight, and no incomplete
    // draft may own the graph.
    property bool actionsEnabled: true
    property string actionsDisabledReason: ""
    property color textColor: appTheme.textColor
    property color mutedColor: appTheme.textMutedColor
    property color hoverColor: appTheme.hoverColor
    property color selectionOutlineColor: appTheme.graphSelectionOutlineColor
    property real selectionOutlineWidth: appTheme.graphSelectionOutlineWidth
    property var maskThumbnails: null
    property string maskThumbUrl: ""

    property int operation: 0
    property bool operandInverted: false
    property string opening: ""
    property string closing: ""
    // Both the first operand (0) and a union (1) display Add.
    readonly property var labels: [qsTr("Add"), qsTr("Add"), qsTr("Intersect"),
                                   qsTr("Subtract"), qsTr("XOR")]
    readonly property var icons: ["add", "add", "intersect", "subtract", "xor", "invert"]
    function operationIcon(code) {
        return "qrc:/panel_icons/mask-" + icons[code] + ".svg"
    }
    signal operationRequested(int code)
    signal moveRequested(int delta)
    signal clicked()
    signal deleteClicked()
    signal navigateUp()
    signal navigateDown()

    readonly property string typeLabel: {
        if (root.sourceKind === "linearGradient") {
            return qsTr("Gradient")
        }
        if (root.sourceKind === "radial") {
            return qsTr("Radial")
        }
        if (root.sourceKind === "brush") {
            return qsTr("Brush")
        }
        if (root.sourceKind === "aiSegmentation") {
            return qsTr("AI")
        }
        return ""
    }
    readonly property string rowName: root.displayName.length > 0
                                      ? root.displayName
                                      : root.typeLabel
    readonly property url typeIconSrc: {
        if (root.sourceKind === "linearGradient") {
            return "qrc:/mask_icons/gradient.svg"
        }
        if (root.sourceKind === "radial") {
            return "qrc:/mask_icons/radial.svg"
        }
        if (root.sourceKind === "brush") {
            return "qrc:/mask_icons/brush-paint.svg"
        }
        return ""
    }
    readonly property bool isAiMask: root.sourceKind === "aiSegmentation"
    readonly property int opacityPercent: Math.round(root.opacityValue * 100)
    readonly property color inkColor: root.maskEnabled ? root.textColor : root.mutedColor
    readonly property color iconTint: root.mutedColor

    implicitWidth: 240
    implicitHeight: Math.max(appTheme.layerIconHitSize,
                             appTheme.maskGroupMaskPreviewSize + appTheme.spaceXs * 2,
                             maskTextColumn.implicitHeight + appTheme.spaceXs * 2)
    height: implicitHeight
    activeFocusOnTab: true

    Accessible.role: Accessible.Button
    Accessible.name: {
        var name = root.rowName.length > 0 ? root.rowName : qsTr("Mask")
        var parts = [name, qsTr("%1% opacity").arg(root.opacityPercent)]
        if (!root.maskEnabled) {
            parts.push(qsTr("disabled"))
        }
        if (root.maskInverted) {
            parts.push(qsTr("inverted"))
        }
        if (root.selected) {
            parts.push(qsTr("selected"))
        }
        parts.push(root.labels[root.operation])
        if (root.operandInverted)
            parts.push(qsTr("Invert"))
        return parts.join(", ")
    }
    Accessible.description: {
        if (!root.actionsEnabled) {
            return root.actionsDisabledReason
        }
        return ""
    }
    Accessible.onPressAction: root.clicked()

    function refreshMaskThumb() {
        maskThumbUrl = (root.maskThumbnails && root.nodeId.length > 0 && root.maskId.length > 0)
                ? String(root.maskThumbnails.thumbnailUrl(root.nodeId, root.maskId) || "")
                : ""
    }

    onNodeIdChanged: refreshMaskThumb()
    onMaskIdChanged: refreshMaskThumb()
    onMaskThumbnailsChanged: refreshMaskThumb()

    Connections {
        target: root.maskThumbnails
        function onThumbnailUrlChanged(changedNodeId, changedMaskId) {
            if (changedNodeId === root.nodeId && changedMaskId === root.maskId) {
                root.refreshMaskThumb()
            }
        }
    }

    Keys.onPressed: function (event) {
        if ((event.modifiers & Qt.ControlModifier)
                && (event.key === Qt.Key_Up || event.key === Qt.Key_Down)) {
            if (root.actionsEnabled)
                root.moveRequested(event.key === Qt.Key_Up ? -1 : 1)
            event.accepted = true
        } else if (event.key === Qt.Key_Space || event.key === Qt.Key_Return
                || event.key === Qt.Key_Enter) {
            root.clicked()
            event.accepted = true
        } else if (event.key === Qt.Key_Up) {
            root.navigateUp()
            event.accepted = true
        } else if (event.key === Qt.Key_Down) {
            root.navigateDown()
            event.accepted = true
        } else if ((event.key === Qt.Key_Delete || event.key === Qt.Key_Backspace)
                   && root.actionsEnabled && !root.deletionProtected) {
            root.deleteClicked()
            event.accepted = true
        }
    }

    Rectangle {
        objectName: "editorMaskGroupMaskRowWash"
        anchors.fill: parent
        radius: appTheme.controlRadiusSmall
        color: rowMouse.containsMouse || root.activeFocus ? root.hoverColor : "transparent"
        border.width: root.selected ? root.selectionOutlineWidth
                                    : (root.activeFocus ? 1 : 0)
        border.color: root.selected ? root.selectionOutlineColor : root.inkColor
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: appTheme.spaceSm
        anchors.rightMargin: appTheme.spaceXs
        spacing: appTheme.spaceSm

        // Preview well: an AI Mask shows the AI lettermark; other kinds show
        // the type glyph until the coverage thumbnail lands in the same slot.
        EditorAiMaskTile {
            objectName: "editorMaskGroupMaskPreviewAiTile"
            Layout.preferredWidth: appTheme.maskGroupMaskPreviewSize
            Layout.preferredHeight: appTheme.maskGroupMaskPreviewSize
            Layout.alignment: Qt.AlignVCenter
            visible: root.isAiMask
            inkColor: root.textColor
        }

        Rectangle {
            objectName: "editorMaskGroupMaskPreview"
            Layout.preferredWidth: appTheme.maskGroupMaskPreviewSize
            Layout.preferredHeight: appTheme.maskGroupMaskPreviewSize
            Layout.alignment: Qt.AlignVCenter
            visible: !root.isAiMask
            radius: appTheme.controlRadiusSmall
            color: appTheme.bgBaseColor
            border.width: 1
            border.color: "transparent"
            Accessible.ignored: true

            ColorImage {
                anchors.centerIn: parent
                width: appTheme.iconOpticalSizeCompact
                height: appTheme.iconOpticalSizeCompact
                source: root.typeIconSrc
                sourceSize.width: appTheme.iconSourceSizeCompact
                sourceSize.height: appTheme.iconSourceSizeCompact
                fillMode: Image.PreserveAspectFit
                smooth: true
                color: root.iconTint
                visible: root.typeIconSrc.toString().length > 0
                         && maskThumb.source.toString().length === 0
            }

            Image {
                id: maskThumb
                objectName: "editorMaskGroupMaskPreviewImage"
                anchors.fill: parent
                source: root.maskThumbUrl
                cache: false
                asynchronous: true
                fillMode: Image.PreserveAspectFit
                smooth: true
                visible: source.toString().length > 0
            }
        }

        Column {
            id: maskTextColumn
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignVCenter
            spacing: 0

            Text {
                objectName: "editorMaskGroupMaskName"
                width: parent.width
                text: root.rowName
                color: root.inkColor
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeBody
                font.weight: root.selected ? appTheme.fontWeightStrong
                                           : appTheme.fontWeightRegular
                wrapMode: Text.Wrap
                Accessible.ignored: true
            }

            Text {
                objectName: "editorMaskGroupMaskSummary"
                width: parent.width
                text: (root.maskEnabled ? "" : qsTr("Off") + "  ")
                      + qsTr("%1% opacity").arg(root.opacityPercent)
                      + (root.maskInverted ? "  " + qsTr("Inverted") : "")
                color: root.mutedColor
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeCaption
                wrapMode: Text.Wrap
                Accessible.ignored: true
            }
        }

        Row {
            id: iconStrip
            objectName: "editorMaskGroupMaskIconStrip"
            Layout.alignment: Qt.AlignVCenter
            spacing: 0

            AbstractButton {
                id: combineSlot
                objectName: "editorMaskGroupMaskCombineMode"
                width: Math.max(implicitContentWidth + appTheme.spaceSm, appTheme.layerIconHitSize)
                height: appTheme.layerIconHitSize
                enabled: root.actionsEnabled
                activeFocusOnTab: true
                hoverEnabled: true
                text: root.labels[root.operation]
                Accessible.name: qsTr("Combine %1: %2").arg(root.rowName).arg(text)
                ToolTip.visible: hovered && !relationMenu.visible
                ToolTip.text: Accessible.name
                ToolTip.delay: 400
                background: Rectangle {
                    color: combineSlot.hovered || relationMenu.visible ? root.hoverColor : "transparent"
                    radius: appTheme.controlRadiusSmall
                    border.width: combineSlot.visualFocus ? 1 : 0
                    border.color: root.inkColor
                }
                contentItem: RowLayout {
                    spacing: appTheme.spaceXs
                    Text {
                        visible: text.length > 0
                        text: root.opening
                        color: root.inkColor
                        font.pixelSize: appTheme.fontSizeBody
                    }
                    ColorImage {
                        objectName: "editorMaskOperationIcon"
                        Layout.preferredWidth: appTheme.iconOpticalSizeCompact
                        Layout.preferredHeight: appTheme.iconOpticalSizeCompact
                        sourceSize: Qt.size(appTheme.iconSourceSizeCompact, appTheme.iconSourceSizeCompact)
                        source: root.operationIcon(root.operation)
                        color: root.inkColor
                        fillMode: Image.PreserveAspectFit
                    }
                    ColorImage {
                        visible: root.operandInverted
                        Layout.preferredWidth: appTheme.layerIconGlyphSize
                        Layout.preferredHeight: appTheme.layerIconGlyphSize
                        source: root.operationIcon(5)
                        color: root.inkColor
                    }
                    Text {
                        text: (root.width >= 260 ? combineSlot.text : "") + root.closing + " ▾"
                        color: root.inkColor
                        font.family: appTheme.uiFontFamily
                        font.pixelSize: appTheme.fontSizeBody
                    }
                }
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: {
                    relationMenu.popup(combineSlot, 0, height)
                    relationMenu.currentIndex = root.operation === 0 ? 4 : root.operation - 1
                }

                AppContextMenu {
                    id: relationMenu
                    objectName: "editorMaskRelationMenu"
                    AppMenuItem {
                        visible: root.operation !== 0
                        enabled: visible
                        height: visible ? implicitHeight : 0
                        icon.source: root.operationIcon(1)
                        text: root.labels[1]
                        checked: root.operation === 1
                        onTriggered: root.operationRequested(1)
                    }
                    AppMenuItem {
                        visible: root.operation !== 0
                        enabled: visible
                        height: visible ? implicitHeight : 0
                        icon.source: root.operationIcon(2)
                        text: root.labels[2]
                        checked: root.operation === 2
                        onTriggered: root.operationRequested(2)
                    }
                    AppMenuItem {
                        visible: root.operation !== 0
                        enabled: visible
                        height: visible ? implicitHeight : 0
                        icon.source: root.operationIcon(3)
                        text: root.labels[3]
                        checked: root.operation === 3
                        onTriggered: root.operationRequested(3)
                    }
                    AppMenuItem {
                        visible: root.operation !== 0
                        enabled: visible
                        height: visible ? implicitHeight : 0
                        icon.source: root.operationIcon(4)
                        text: root.labels[4]
                        checked: root.operation === 4
                        onTriggered: root.operationRequested(4)
                    }
                    AppMenuItem {
                        icon.source: root.operationIcon(5)
                        text: qsTr("Invert")
                        checkable: true
                        checked: root.operandInverted
                        Accessible.description: qsTr("Invert after range and opacity")
                        onTriggered: root.operationRequested(5)
                    }
                }
            }

            Item {
                width: appTheme.layerIconHitSize
                height: appTheme.layerIconHitSize

                EditorLayerIconButton {
                    id: deleteButton
                    objectName: "editorMaskGroupMaskDeleteButton"
                    anchors.fill: parent
                    enabled: root.actionsEnabled && !root.deletionProtected
                    iconSrc: "qrc:/panel_icons/trash.svg"
                    activeColor: root.textColor
                    idleColor: root.mutedColor
                    hoverColor: root.hoverColor
                    focusRingColor: root.inkColor
                    actionName: qsTr("Delete %1").arg(root.rowName)
                    disabledReason: root.deletionProtected ? qsTr("Unlock %1 before deleting").arg(root.rowName)
                                                           : root.actionsDisabledReason
                    onClicked: root.deleteClicked()
                }
            }
        }
    }

    Rectangle {
        visible: rowMouse.moving
        width: parent.width
        height: 2
        color: root.selectionOutlineColor
        y: Math.round(rowMouse.offset / root.height) * root.height
           + (rowMouse.offset > 0 ? root.height - height : 0)
        z: 2
    }

    MouseArea {
        id: rowMouse
        anchors.fill: parent
        // Keep the icon strip exclusive: a press on its slots must not also
        // select the row.
        anchors.rightMargin: iconStrip.width + appTheme.spaceXs
        hoverEnabled: true
        preventStealing: true
        property real startY: 0
        property real offset: 0
        property bool moving: false
        property bool held: false
        onPressed: function (mouse) {
            startY = mouse.y
            offset = 0
            moving = false
            held = false
            root.forceActiveFocus(Qt.MouseFocusReason)
        }
        onPressAndHold: held = true
        onPositionChanged: function (mouse) {
            if (pressed && root.actionsEnabled
                    && Math.abs(mouse.y - startY) >= Qt.styleHints.startDragDistance)
                moving = true
            if (moving)
                offset = mouse.y - startY
        }
        onCanceled: moving = false
        onReleased: function (mouse) {
            if (moving) {
                moving = false
                root.moveRequested(Math.round((mouse.y - startY) / root.height))
            } else if (!held && containsMouse) {
                root.clicked()
            }
        }
        cursorShape: moving ? Qt.ClosedHandCursor : Qt.PointingHandCursor
    }
}
