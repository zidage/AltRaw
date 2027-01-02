//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

pragma ComponentBehavior: Bound
import "ExtensionText.js" as ExtensionText
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

GridLayout {
    id: group
    required property var form
    required property var controls
    property bool grid: false
    columns: grid && width >= 2 * 168 + columnSpacing ? 2 : 1
    Layout.fillWidth: true
    columnSpacing: appTheme.spaceSm
    rowSpacing: appTheme.spaceSm

    Repeater {
        model: group.controls
        delegate: Loader {
            id: field
            required property var modelData
            readonly property var spec: modelData
            readonly property string label: ExtensionText.text(group.form?.entry, spec.label)
            readonly property var value: group.form?.values[spec.id] ?? spec.default
            Layout.fillWidth: true
            Layout.preferredWidth: 1
            function set(v) { group.form.edit(spec.id, v) }
            sourceComponent: ({ "grid": nested, "section": section, "button": action,
                                "switch": toggle, "choice": choice, "slider": slider })[spec.type]

            Component {
                id: nested
                Loader {
                    Component.onCompleted: setSource(Qt.resolvedUrl("ExtensionControls.qml"), {
                        form: group.form, controls: field.spec.controls, grid: field.spec.type === "grid"
                    })
                }
            }
            Component {
                id: section
                CollapsibleSection {
                    title: field.label
                    bodyContentHeight: body.implicitHeight
                    Loader {
                        id: body
                        width: parent.width
                        sourceComponent: nested
                    }
                }
            }
            Component {
                id: action
                DialogActionButton {
                    objectName: "extensionCommand_" + field.spec.command
                    readonly property string reason: appModules.extensionViews.catalog
                        && appModules.extensionViews.reason(field.spec.command)
                    text: field.label
                    buttonHeight: appTheme.iconButtonHitSizeCompact
                    enabled: !reason && !!group.form && !group.form.error
                    Accessible.name: text
                    Accessible.description: reason
                    ToolTip.text: reason || text
                    ToolTip.visible: hover.hovered || activeFocus
                    HoverHandler { id: hover }
                    onClicked: appModules.extensionViews.invoke(field.spec.command, group.form.values)
                }
            }
            Component {
                id: toggle
                ThemeSwitch {
                    text: field.label
                    checked: field.value
                    onToggled: checked => field.set(checked)
                }
            }
            Component {
                id: choice
                AdjustmentCombo {
                    showResetButton: false
                    model: QtObject {
                        readonly property bool enabled: true
                        readonly property string label: field.label
                        readonly property var entries: field.spec.choices.map(v =>
                            ({ value: v, label: ExtensionText.text(group.form?.entry, v) }))
                        readonly property int currentIndex: field.spec.choices.indexOf(field.value)
                        function selectIndex(i) { field.set(field.spec.choices[i]) }
                    }
                }
            }
            Component {
                id: slider
                AdjustmentSlider {
                    model: QtObject {
                        readonly property bool enabled: true
                        readonly property string label: field.label
                        readonly property real value: field.value
                        readonly property real minimum: field.spec.min
                        readonly property real maximum: field.spec.max
                        readonly property real railMinimum: minimum
                        readonly property real railMaximum: maximum
                        readonly property real defaultValue: field.spec.default
                        readonly property real step: 0.01
                        readonly property int precision: 2
                        readonly property string suffix: ""
                        readonly property bool valid: !!group.form && !group.form.error
                        function beginDrag() {}
                        function finishDrag() {}
                        function commitImmediately() {}
                        function updateDrag(v) { field.set(v) }
                        function editValue(v) { field.set(v) }
                        function reset() { field.set(defaultValue) }
                        function setInvalid(message) { group.form.error = message }
                    }
                }
            }
        }
    }
}
