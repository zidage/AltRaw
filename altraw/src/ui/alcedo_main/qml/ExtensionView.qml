//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ColumnLayout {
    id: view
    required property var entry
    property var initial: ({})
    property var values: ({})
    property string error: ""
    readonly property string viewId: entry.id || ""
    signal edited(var values)
    Layout.fillWidth: true
    spacing: appTheme.spaceSm

    function reset() {
        values = Object.assign({}, initial)
        error = viewId ? appModules.extensionViews.validate(viewId, values) : ""
    }
    Component.onCompleted: reset()
    onViewIdChanged: Qt.callLater(reset)
    onInitialChanged: if (entry?.point?.startsWith("settings.") && !error) Qt.callLater(reset)

    function edit(id, value) {
        const next = Object.assign({}, values)
        next[id] = value
        error = appModules.extensionViews.validate(viewId, next)
        if (!error) {
            values = next
            edited(next)
        }
    }

    ExtensionControls {
        form: view
        controls: view.entry.controls || []
    }
    AlertBadge { text: view.error }
}
