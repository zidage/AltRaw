//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import "ExtensionText.js" as ExtensionText
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

ColumnLayout {
    id: root
    readonly property var views: appModules.extensionViews
    readonly property var packages: views.packages
    readonly property var pages: (views.catalog["settings.pages/"] || []).filter(e => e.package)
    property int selected: -1
    readonly property var current: pages[selected] || null
    property int page: 0
    readonly property int count: Math.ceil(packages.length / 4)
    property var enabledDraft: ({})
    property var drafts: ({})
    property var invalid: ({})
    function validation(id, message) {
        const next = Object.assign({}, invalid)
        if (message) next[id] = message
        else delete next[id]
        invalid = next
    }
    property string failure: ""
    property var overlay: null
    property var origin: null
    readonly property var placements: views.catalog["settings.sections/builtin.extensions"] || []
    component Preferences: ExtensionSections {
        required property int position
        group: "settings.sections/" + (root.current ? root.current.id : "builtin.extensions")
        entries: {
            if (root.current) return position === 1 ? (root.views.catalog[group] || []) : []
            const split = root.placements.findIndex(e => e.id === "builtin.installed")
            const end = root.placements.findIndex(e => e.id === "builtin.python")
            return position === 0 ? root.placements.slice(0, split)
                : position === 1 ? root.placements.slice(split + 1, end) : root.placements.slice(end + 1)
        }
        drafts: root.drafts
        onEdited: (id, values) => root.change(id, values)
        onValidation: (id, message) => root.validation(id, message)
    }
    spacing: appTheme.spaceMd
    onCountChanged: page = Math.max(0, Math.min(page, count - 1))

    function resetPending() {
        if (popup.visible) popup.close()
        invalid = {}
        enabledDraft = {}
        drafts = {}
        failure = ""
        page = 0
        python.resetPending()
    }
    function change(id, values) {
        const next = Object.assign({}, drafts)
        next[id] = values
        drafts = next
        failure = ""
    }
    function applyPending() {
        if (Object.keys(invalid).length) {
            failure = Object.values(invalid)[0]
            return false
        }
        python.showResult = true
        failure = views.save(enabledDraft, drafts, python.index)
        if (failure.startsWith("In use: ")) failure = qsTr("%1 is in use.").arg(failure.slice(8))
        return !failure
    }
    function openPreferences(entry, source) {
        origin = source
        overlay = entry
        popup.open()
    }

    component Heading: Label {
        color: appTheme.textColor
        font.pixelSize: appTheme.fontSizeSection
        font.weight: appTheme.fontWeightStrong
    }

    ColumnLayout {
        Layout.fillWidth: true
        Layout.topMargin: 26
        Layout.leftMargin: 34
        Layout.rightMargin: 34
        spacing: appTheme.spaceMd
        AlertBadge { text: root.failure === python.failure ? "" : root.failure }
        Preferences { position: 0 }
        RowLayout {
            visible: !root.current
            spacing: appTheme.spaceSm
            Heading { text: qsTr("Installed") }
            IconActionButton {
                visible: root.count > 1
                enabled: root.page > 0
                compact: true
                rotation: 180
                iconSrc: "qrc:/panel_icons/chevron-right.svg"
                actionName: qsTr("Previous page")
                onClicked: --root.page
            }
            Label {
                visible: root.count > 1
                text: (root.page + 1) + " / " + root.count
                color: appTheme.textMutedColor
                font.family: appTheme.headlineFontFamily
                font.pixelSize: appTheme.fontSizeBody
            }
            IconActionButton {
                visible: root.count > 1
                enabled: root.page + 1 < root.count
                compact: true
                iconSrc: "qrc:/panel_icons/chevron-right.svg"
                actionName: qsTr("Next page")
                onClicked: ++root.page
            }
        }
        GridLayout {
            id: grid
            visible: !root.current && root.count > 0
            Layout.fillWidth: true
            columns: width >= 600 ? 2 : 1
            columnSpacing: appTheme.spaceMd
            rowSpacing: appTheme.spaceMd
            Repeater {
                model: root.packages.slice(root.page * 4, root.page * 4 + 4)
                delegate: PackageCard {
                    id: card
                    required property var modelData
                    readonly property var options: (root.views.catalog["settings.overlays/"] || [])
                        .filter(e => e.package === card.cardKey)
                    Layout.preferredWidth: Layout.maximumWidth
                    Layout.maximumWidth: (grid.width - (grid.columns - 1) * grid.columnSpacing) / grid.columns
                    Layout.alignment: Qt.AlignLeft
                    cardKey: modelData.id
                    namePrefix: "extension"
                    artwork: modelData.icon_data || ""
                    title: ExtensionText.text(modelData, modelData.name || cardKey)
                    subtitle: [modelData.author, modelData.version].filter(Boolean).join("  ")
                    messageText: ExtensionText.text(modelData, modelData.description || "")
                    errorText: modelData.error || ""
                    footer: RowLayout {
                        Repeater {
                            model: card.options.length
                            delegate: IconActionButton {
                                required property int index
                                objectName: "extensionPreferences:" + card.cardKey
                                compact: true
                                iconSrc: "qrc:/panel_icons/adjustments.svg"
                                actionName: qsTr("Preferences for %1").arg(ExtensionText.text(card.options[index], card.options[index].label))
                                onClicked: root.openPreferences(card.options[index], this)
                            }
                        }
                        Item { Layout.fillWidth: true }
                        ThemeSwitch {
                            objectName: "extensionEnabled:" + card.cardKey
                            Layout.fillWidth: false
                            accessibleText: card.title
                            enabled: !card.errorText
                            checked: root.enabledDraft[card.cardKey] ?? !!card.modelData.enabled
                            onToggled: value => {
                                const next = Object.assign({}, root.enabledDraft)
                                next[card.cardKey] = value
                                root.enabledDraft = next
                                root.failure = ""
                            }
                        }
                    }
                }
            }
        }
        Loader {
            Layout.fillWidth: true
            active: !!root.current
            visible: active
            sourceComponent: ExtensionView {
                entry: root.current || {}
                initial: root.drafts[viewId] || root.views.preferences[viewId] || {}
                onEdited: values => root.change(viewId, values)
                onErrorChanged: root.validation(viewId, error)
            }
        }
        Preferences { position: 1 }
        Heading { visible: !root.current; text: qsTr("Python") }
        PythonSettingsPanel {
            id: python
            visible: !root.current
            Layout.fillWidth: true
            runtime: appModules.pythonRuntime
            onIndexChanged: root.failure = ""
        }
        Preferences { position: 2 }
    }

    Popup {
        id: popup
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(2 * 168 + 2 * appTheme.spaceLg, parent.width - 2 * appTheme.spaceLg)
        padding: appTheme.spaceLg
        modal: true
        focus: true
        background: Rectangle { radius: appTheme.panelRadius; color: appTheme.cardSurfaceColor }
        onClosed: {
            root.overlay = null
            if (root.origin) root.origin.forceActiveFocus()
        }
        contentItem: ColumnLayout {
            Heading { text: root.overlay ? ExtensionText.text(root.overlay, root.overlay.label) : "" }
            ScrollView {
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(form.implicitHeight, popup.parent.height / 2)
                id: scroll
                contentWidth: availableWidth
                clip: true
                Loader {
                    id: form
                    active: !!root.overlay
                    width: scroll.availableWidth
                    sourceComponent: ExtensionView {
                        objectName: "extensionOverlay"
                        entry: root.overlay || {}
                        initial: root.drafts[viewId] || root.views.preferences[viewId] || {}
                    }
                }
            }
            DialogActionButton {
                Layout.alignment: Qt.AlignRight
                objectName: "extensionConfirm"
                text: qsTr("Confirm")
                kind: "light"
                buttonHeight: 34
                enabled: !!form.item && !form.item.error
                onClicked: {
                    root.change(form.item.viewId, form.item.values)
                    popup.close()
                }
            }
        }
    }
}
