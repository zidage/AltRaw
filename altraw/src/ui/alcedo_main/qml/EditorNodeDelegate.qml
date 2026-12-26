import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl

import QuickQanava 2.0 as Qan

// Color Grade node card: display name and a default-open Mask drawer.
// Does not show topology numbers, status, On/Off, adjustments, Mask counts,
// or persistent action rows. Rename and Delete stay on the shared menu.
Qan.NodeItem {
    id: root
    objectName: "qan::NodeItem"

    property string nodeKind: "colorGrade"
    property string nodeId: ""
    property bool deletionProtected: false
    property var masks: []
    property string selectedMaskId: ""
    property bool drawerOpen: true
    property var graphAdapter: null
    readonly property var resolvedAdapter: {
        if (root.graphAdapter)
            return root.graphAdapter
        return (root.graph && root.graph.alcedoQanGraph) ? root.graph.alcedoQanGraph : null
    }

    signal maskSelected(string nodeId, string maskId)
    signal maskDeleteRequested(string nodeId, string maskId)

    readonly property string displayName: node ? node.label : ""

    resizable: false
    property real cardWidth: appTheme.graphNodeWidth
    readonly property bool hasMasks: masks && masks.length > 0
    minimumSize: Qt.size(appTheme.graphCompactWidth, appTheme.graphNameRowHeight)
    width: cardWidth
    height: nameRow.height + (hasMasks ? divider.height + maskDrawer.height : 0)
    activeFocusOnTab: false

    Accessible.role: Accessible.Grouping
    Accessible.name: root.displayName
    Accessible.description: {
        const lock = root.deletionProtected ? qsTr("Locked against deletion") : ""
        if (!root.hasMasks) return lock
        return (lock.length ? lock + ", " : "")
                + (root.drawerOpen ? qsTr("Masks expanded") : qsTr("Masks collapsed"))
    }

    onWidthChanged: setDefaultBoundingShape()
    onHeightChanged: setDefaultBoundingShape()
    Component.onCompleted: setDefaultBoundingShape()

    Rectangle {
        id: card
        objectName: "editorNodeCard"
        // QuickQanava parents an invisible selection item at z=1 that covers the
        // whole node. Keep the card above it so Mask rows receive pointer input.
        z: 2
        anchors.fill: parent
        radius: appTheme.controlRadiusSmall
        color: appTheme.cardSurfaceColor
        border.width: appTheme.graphSelectionOutlineWidth
        border.color: root.selected ? appTheme.graphSelectionOutlineColor
                                    : appTheme.graphNodeBorderColor

        Column {
            id: column
            objectName: "editorNodeColumn"
            anchors.left: parent.left
            anchors.right: parent.right
            spacing: 0

            Item {
                id: nameRow
                objectName: "editorNodeNameRow"
                width: parent.width
                height: Math.max(appTheme.graphNameRowHeight,
                                 nameLabel.implicitHeight + appTheme.spaceXs)

                Row {
                    anchors.centerIn: parent
                    width: Math.min(parent.width - appTheme.spaceXs * 2
                                    - (lockIcon.visible ? lockIcon.width + appTheme.spaceXs : 0),
                                    symbol.width + spacing + nameLabel.implicitWidth)
                    anchors.horizontalCenterOffset: lockIcon.visible ? -lockIcon.width / 2 : 0
                    spacing: appTheme.spaceXs
                    ColorImage {
                        id: symbol
                        objectName: "editorGradeSymbol"
                        anchors.verticalCenter: parent.verticalCenter
                        width: appTheme.iconOpticalSizeCompact
                        height: width
                        sourceSize: Qt.size(appTheme.iconSourceSizeCompact, appTheme.iconSourceSizeCompact)
                        source: "qrc:/panel_icons/adjustments.svg"
                        color: appTheme.textColor
                    }
                    Label {
                        id: nameLabel
                        objectName: "editorNodeName"
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.max(0, parent.width - symbol.width - parent.spacing)
                        text: root.displayName
                        color: appTheme.textColor
                        font.pixelSize: root.width < appTheme.graphEndpointWidth
                                        ? appTheme.fontSizeBody : appTheme.fontSizeTitle
                        font.weight: appTheme.fontWeightStrong
                        elide: Text.ElideRight
                        wrapMode: Text.NoWrap
                        Accessible.ignored: true
                    }
                }
                HoverHandler { id: nameHover }
                ToolTip.visible: nameHover.hovered && nameLabel.truncated
                ToolTip.text: root.displayName

                // Passive lock indicator — lock toggling stays on the Mask
                // Groups panel; the card only mirrors the committed state.
                ColorImage {
                    id: lockIcon
                    objectName: "editorNodeLockIcon"
                    anchors.right: parent.right
                    anchors.rightMargin: appTheme.spaceSm
                    anchors.verticalCenter: parent.verticalCenter
                    width: appTheme.fontSizeTitle
                    height: appTheme.fontSizeTitle
                    source: "qrc:/panel_icons/lock.svg"
                    sourceSize.width: width
                    sourceSize.height: height
                    fillMode: Image.Pad
                    smooth: true
                    visible: root.deletionProtected
                    color: appTheme.textMutedColor
                    Accessible.ignored: !root.deletionProtected
                }
            }

            Rectangle {
                id: divider
                visible: root.hasMasks
                objectName: "editorNodeDrawerDivider"
                anchors.horizontalCenter: parent.horizontalCenter
                width: parent.width - 2 * appTheme.graphSelectionOutlineWidth
                height: appTheme.graphNameRowDividerHeight
                color: appTheme.cardBorderColor
            }

            EditorNodeMaskDrawer {
                id: maskDrawer
                visible: root.hasMasks
                width: parent.width
                nodeId: root.nodeId
                masks: root.masks
                selectedMaskId: root.selectedMaskId
                expanded: root.drawerOpen
                surfaceColor: appTheme.graphMaskDrawerSurfaceColor
                onToggled: function (open) {
                    root.drawerOpen = open
                }
                onMaskSelected: function (nodeId, maskId) {
                    if (root.resolvedAdapter)
                        root.resolvedAdapter.notifyMaskRowSelected(root, maskId)
                }
                onMaskDeleteRequested: function (nodeId, maskId) {
                    if (root.resolvedAdapter)
                        root.resolvedAdapter.notifyMaskRowDeleteRequested(root, maskId)
                }
            }
        }
    }

    onDrawerOpenChanged: {
        if (maskDrawer.expanded !== root.drawerOpen) {
            maskDrawer.expanded = root.drawerOpen
        }
    }
}
