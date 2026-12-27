//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import QtQuick.Controls

Item {
    id: root
    objectName: "editorViewportCompareAction"
    required property var comparison
    required property bool exportOpen
    readonly property string reason: exportOpen ? qsTr("Close export to compare")
                                                : comparison?.openUnavailableReason ?? ""
    width: button.implicitWidth
    height: button.implicitHeight

    IconActionButton {
        id: button
        objectName: "editorViewportCompareButton"
        anchors.fill: parent
        compact: true
        iconSrc: "qrc:/panel_icons/compare.svg"
        actionName: qsTr("Compare before and after")
        enabled: !root.exportOpen && !!root.comparison?.canOpen
        Accessible.description: root.reason
        onClicked: root.comparison.openBeforeAfter()
    }
    HoverHandler { id: hover }
    ToolTip.visible: hover.hovered && !button.enabled && reason.length > 0
    ToolTip.text: reason
}
