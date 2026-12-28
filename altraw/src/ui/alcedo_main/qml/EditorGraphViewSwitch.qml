//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick

IconActionButton {
    id: root
    required property var session
    required property bool layers
    signal menuRequested()
    compact: true
    objectName: layers ? "editorShowNodes" : "editorShowLayers"
    iconSrc: layers ? "qrc:/panel_icons/sitemap.svg" : "qrc:/panel_icons/box-multiple.svg"
    actionName: layers ? qsTr("Nodes") : qsTr("Layers")
    onClicked: if (session) session.editorToolPanelPage = layers ? "nodes" : "maskgroups"
    TapHandler {
        acceptedButtons: Qt.RightButton
        onTapped: root.menuRequested()
    }
    Keys.onMenuPressed: menuRequested()
    Keys.onPressed: event => {
        if (event.key === Qt.Key_F10 && event.modifiers & Qt.ShiftModifier) {
            event.accepted = true
            menuRequested()
        }
    }
}
