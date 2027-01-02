//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import "ExtensionText.js" as ExtensionText
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ColumnLayout {
    id: sections
    required property string group
    property var drafts: ({})
    signal edited(string id, var values)
    signal validation(string id, string message)
    property var entries: (typeof appModules !== "undefined" && appModules?.extensionViews?.catalog[group] || []).filter(e => e.package)
    visible: entries.length > 0
    Layout.fillWidth: true
    spacing: appTheme.spaceMd
    Repeater {
        model: sections.entries.length
        delegate: CollapsibleSection {
            required property int index
            readonly property var entry: sections.entries[index]
            Layout.fillWidth: true
            objectName: "extensionSection_" + (entry?.id || "")
            title: ExtensionText.text(entry, entry?.label || "")
            bodyContentHeight: content.implicitHeight
            ExtensionView {
                id: content
                width: parent.width
                entry: parentSection.entry || {}
                initial: sections.drafts[viewId] || appModules.extensionViews.preferences[viewId] || {}
                onEdited: values => sections.edited(viewId, values)
                onErrorChanged: sections.validation(viewId, error)
            }
            id: parentSection
        }
    }
}
