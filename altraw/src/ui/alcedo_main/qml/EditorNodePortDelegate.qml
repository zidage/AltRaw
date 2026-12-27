import QtQuick
import QtQuick.Controls

import QuickQanava 2.0 as Qan

// Scene-image port. The visible control is a small square; the item is a larger
// hit target. A port is a connection control, not a status dot. Qan dock
// placement keeps the output port on the current node bottom.
Qan.PortItem {
    id: portItem
    objectName: "editorNodePort"

    property string portKey: ""
    property bool inputPort: false
    readonly property var host: parent?.hostNodeItem
    readonly property int inputIndex: inputPort && host?.inputIds ? host.inputIds.indexOf(portKey) : -1
    resizable: false
    minimumSize: Qt.size(appTheme.graphPortHitSize, appTheme.graphPortHitSize)
    width: appTheme.graphPortHitSize
    height: appTheme.graphPortHitSize
    activeFocusOnTab: false

    Accessible.role: Accessible.Button
    Accessible.name: inputIndex >= 0 ? qsTr("Input %1").arg(inputIndex + 1)
                                      : inputPort ? qsTr("Input") : qsTr("Output")
    property string connectionDescription: ""
    Accessible.description: connectionDescription
    ToolTip.text: Accessible.name
    ToolTip.visible: hover.hovered
    ToolTip.delay: 400
    HoverHandler {
        id: hover
        blocking: true
        onHoveredChanged: {
            if (portItem.inputIndex >= 0 && portItem.host?.graphAdapter)
                portItem.host.graphAdapter.highlightEdge(hovered
                    ? {destination: portItem.host.nodeId, input: portItem.portKey} : {})
        }
    }

    Rectangle {
        id: visiblePort
        objectName: "editorNodePortSquare"
        anchors.horizontalCenter: parent.horizontalCenter
        y: portItem.inputPort ? 0 : parent.height - height
        width: appTheme.graphPortSize
        height: appTheme.graphPortSize
        radius: 0
        color: appTheme.graphPortFillColor
        border.width: 1.5
        border.color: appTheme.graphPortBorderColor
    }
}
