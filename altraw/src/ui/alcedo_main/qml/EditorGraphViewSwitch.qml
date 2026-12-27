//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick

SlidingIconNav {
    id: root
    objectName: "editorGraphViewSwitch"
    required property var session
    currentKey: session?.editorToolPanelPage || "nodes"
    items: [
        { key: "nodes", icon: "qrc:/panel_icons/sitemap.svg",
          label: qsTr("Nodes"), itemObjectName: "editorShowNodes" },
        { key: "maskgroups", icon: "qrc:/panel_icons/box-multiple.svg",
          label: qsTr("Layers"), itemObjectName: "editorShowLayers" }
    ]
    onActivated: key => {
        if (session && currentKey !== key)
            session.editorToolPanelPage = key
    }
}
