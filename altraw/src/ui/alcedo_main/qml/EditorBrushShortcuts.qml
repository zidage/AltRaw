//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

import QtQuick
import Alcedo.Main 1.0

Item {
    id: root
    required property var tool
    required property bool inputEnabled
    readonly property string scope: tool && inputEnabled ? "editor.maskEdit" : ""
    readonly property var hostWindow: root.Window.window
    onHostWindowChanged: bindTool()

    function bindTool() {
        if (!tool) return
        tool.bindWindow(inputEnabled ? hostWindow : null)
        tool.setModifierKeys(ShortcutRegistry.modifierBitsForCommand("brush.resize"),
                             ShortcutRegistry.modifierBitsForCommand("brush.erase"))
    }
    onToolChanged: bindTool()
    onInputEnabledChanged: bindTool()
    Component.onCompleted: bindTool()
    Component.onDestruction: if (tool) tool.bindWindow(null)
    Connections {
        target: ShortcutRegistry
        function onCommandBindingChanged(id) {
            if (id === "brush.resize" || id === "brush.erase") root.bindTool()
        }
    }
    RegisteredShortcut {
        commandId: "brush.help"
        activeScope: root.scope
        onActivated: root.tool.helpOpen = !root.tool.helpOpen
    }
    Repeater {
        model: ["brush.smaller", "brush.larger", "brush.lessFeather", "brush.moreFeather"]
        delegate: RegisteredShortcut {
            required property string modelData
            required property int index
            commandId: modelData
            activeScope: root.scope
            onActivated: root.tool.step(index >= 2, index % 2 === 0 ? -1 : 1)
        }
    }
}
