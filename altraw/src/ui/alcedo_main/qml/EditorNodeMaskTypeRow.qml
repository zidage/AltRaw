import QtQuick
import QtQuick.Controls.impl
import QtQuick.Layouts

// One Mask source-type row inside a Color Grade drawer. Selection is
// NodeId/MaskId owned. A right click deletes only through the row menu.
Item {
    id: root
    objectName: "editorNodeMaskTypeRow"

    property string sourceKind: ""
    property string maskId: ""
    property bool selected: false

    signal clicked
    signal deleteClicked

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

    property int operation: 0
    property bool operandInverted: false
    property string opening: ""
    property string closing: ""
    readonly property var operations: ["add", "add", "intersect", "subtract", "xor"]
    readonly property var labels: [qsTr("Add"), qsTr("Add"), qsTr("Intersect"), qsTr("Subtract"), qsTr("XOR")]
    readonly property string description: typeLabel + " " + labels[operation]
                                          + (operandInverted ? " " + qsTr("Invert") : "")
    readonly property color ink: selected ? appTheme.editorListSelectedInkColor : appTheme.textColor

    implicitWidth: appTheme.graphNodeWidth
    implicitHeight: Math.max(appTheme.graphMaskRowHeight,
                             typeName.implicitHeight + appTheme.spaceXs * 2)
    height: implicitHeight
    activeFocusOnTab: true

    Accessible.role: Accessible.Button
    Accessible.name: root.description
    readonly property bool showDescription: rowMouse.containsMouse && !deleteMenu.visible
    Accessible.ignored: !root.visible || root.typeLabel.length === 0
    Accessible.onPressAction: root.clicked()

    Keys.onPressed: function (event) {
        if (event.key === Qt.Key_Space || event.key === Qt.Key_Return
                || event.key === Qt.Key_Enter) {
            root.clicked()
            event.accepted = true
        } else if (event.key === Qt.Key_Delete || event.key === Qt.Key_Backspace) {
            root.deleteClicked()
            event.accepted = true
        }
    }

    Rectangle {
        objectName: "editorNodeMaskTypeRowWash"
        anchors.fill: parent
        anchors.leftMargin: appTheme.graphSelectionOutlineWidth
        anchors.rightMargin: appTheme.graphSelectionOutlineWidth
        color: root.selected ? appTheme.editorListSelectedFillColor
                            : (rowMouse.containsMouse || root.activeFocus
                               ? appTheme.hoverColor : "transparent")
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: appTheme.spaceSm
        anchors.rightMargin: appTheme.spaceSm
        spacing: appTheme.spaceXs

        Text {
            id: typeName
            Layout.fillWidth: true
            text: root.typeLabel
            color: root.ink
            font.pixelSize: appTheme.fontSizeBody
            elide: Text.ElideRight
            Accessible.ignored: true
        }
        Text {
            visible: text.length > 0
            text: root.opening
            color: root.ink
            font.pixelSize: appTheme.fontSizeBody
        }
        ColorImage {
            objectName: "editorNodeMaskOperationIcon"
            Layout.preferredWidth: appTheme.iconOpticalSizeCompact
            Layout.preferredHeight: appTheme.iconOpticalSizeCompact
            sourceSize: Qt.size(appTheme.iconSourceSizeCompact, appTheme.iconSourceSizeCompact)
            source: "qrc:/panel_icons/mask-" + root.operations[root.operation] + ".svg"
            color: root.ink
        }
        ColorImage {
            visible: root.operandInverted
            Layout.preferredWidth: appTheme.layerIconGlyphSize
            Layout.preferredHeight: appTheme.layerIconGlyphSize
            source: "qrc:/panel_icons/mask-invert.svg"
            color: root.ink
        }
        Text {
            visible: text.length > 0
            text: root.closing
            color: root.ink
            font.pixelSize: appTheme.fontSizeBody
        }
    }

    AppContextMenu {
        id: deleteMenu
        objectName: "editorNodeMaskMenu"
        AppMenuItem {
            objectName: "editorNodeMaskRemove"
            text: qsTr("Delete %1").arg(root.typeLabel)
            onTriggered: root.deleteClicked()
        }
    }

    MouseArea {
        id: rowMouse
        anchors.fill: parent
        hoverEnabled: true
        preventStealing: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        cursorShape: Qt.PointingHandCursor
        // Select on press; the graph also hit-tests rows.
        onPressed: function (mouse) {
            mouse.accepted = true
            if (mouse.button === Qt.RightButton)
                deleteMenu.popup()
            else
                root.clicked()
        }
    }
}
