import "ExtensionText.js" as ExtensionText
import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl
import QtQuick.Layouts

// The Photoshop command adds a temporary tab beside the three permanent tabs.
// `focusedImage` is the compact focused-image inspection DTO supplied by Main.qml.
// The shell owns only navigation; ImageInspectorPanel / ExportInspectorPanel own
// page layout and edit state.
//
// Top inset: the shell is placed with a 10px outer margin in Main.qml; the tab
// strip's topMargin of 4 lands it at 14px from the panel-card top — matching
// the CollectionsPanel search row so the two side panels read as a symmetric
// pair, with the center viewport header sitting slightly higher.
Item {
    id: root

    property var focusedImage: ({})
    // Phase 2: the interaction-policy controller (forwarded to ImageInspectorPanel
    // so its edit controls can bind enabled to the focused-image policy rules).
    property var interactionPolicy: null
    property var selectionState: null
    property int selectedCount: 0
    property string pageId: "builtin.album"
    readonly property int currentPage: ["builtin.album", "builtin.image", "builtin.export",
                                        "builtin.photoshop"].indexOf(pageId)
    readonly property var tabs: appModules.extensionViews.catalog["library.inspector.tabs/"]
        .filter(t => !(t.id === "builtin.photoshop" || t.temporary) || opened.includes(t.id))
    property var opened: []
    property var history: []
    onPageIdChanged: history = history.filter(id => id !== pageId).concat([pageId])
    onTabsChanged: {
        if (!tabs.some(t => t.id === pageId)) {
            pageId = history.slice().reverse().find(id => tabs.some(t => t.id === id)) || "builtin.album"
            strip.forceActiveFocus()
        }
    }
    Connections {
        target: appModules.extensionViews
        function onSaved() {
            root.opened = root.opened.filter(id => root.tabs.some(tab => tab.id === id))
        }
        function onOpenView(entry) {
            if (entry.point.startsWith("library.inspector.")) {
                const id = entry.target || entry.id
                if (!root.opened.includes(id)) root.opened = root.opened.concat([id])
                root.pageId = id
            }
        }
    }
    signal ratingRequested(int rating)
    signal descriptionSaveRequested(string caption)
    signal ratingReasonSaveRequested(string reasons)
    signal contextMenuRequested(var item, real sceneX, real sceneY)
    signal colorLabelSettingsRequested()
    signal aiModelsPageRequested()
    signal messageRequested(string message)

    readonly property color textColor: appTheme.textColor
    readonly property color mutedTextColor: appTheme.textMutedColor
    readonly property color dividerColor: appTheme.dividerColor

    function withAlpha(color, alpha) {
        return Qt.rgba(color.r, color.g, color.b, alpha)
    }

    readonly property bool handoffActive: currentPage === 3
    readonly property bool handoffOpen: opened.includes("builtin.photoshop")
    function closeTab(id) {
        opened = opened.filter(key => key !== id)
        if (id === "builtin.photoshop") handoff.targets = []
    }

    function openPhotoshop(targets) {
        handoff.loadTargets(targets)
        if (!handoffOpen) opened = opened.concat(["builtin.photoshop"])
        pageId = "builtin.photoshop"
    }

    Connections {
        target: appModules.project
        function onProjectChanged() {
            root.closeTab("builtin.photoshop")
            root.opened = []
        }
    }

    function openExportPage() {
        pageId = "builtin.export"
    }

    function startExport() {
        if (exportInspectorPage)
            exportInspectorPage.startExport()
    }

    readonly property bool exportPageActive: currentPage === 2
    readonly property bool exportBusy: exportInspectorPage ? exportInspectorPage.exportBusy : false
    readonly property int exportQueueCount: exportInspectorPage
                                            ? exportInspectorPage.exportQueueCount
                                            : appModules.exportQueue.count
    readonly property bool exportSettingsValid: exportInspectorPage
                                                 ? exportInspectorPage.settingsValid : true

    // Nested inline component (matches the Main.qml CaptionButton pattern;
    // file-level inline components are rejected by this qmlcachegen).
    component InspectorTab: Item {
        id: tab
        property string label: ""
        property url iconSource
        readonly property bool hasIcon: iconSource.toString().length > 0
        property bool active: false
        property bool compact: false
        property bool closable: false
        signal clicked()
        signal closeRequested()

        implicitWidth: titleRow.implicitWidth + (compact ? 6 : 28)
        implicitHeight: 36
        activeFocusOnTab: true
        Keys.onReturnPressed: clicked()
        Keys.onSpacePressed: clicked()
        Keys.onDeletePressed: if (closable) closeRequested()
        onActiveFocusChanged: if (activeFocus) strip.reveal(tab)
        onActiveChanged: if (active) Qt.callLater(strip.reveal, tab)
        onXChanged: if (active) Qt.callLater(strip.reveal, tab)
        Accessible.role: Accessible.PageTab
        Accessible.name: label
        Accessible.selected: active
        Accessible.onPressAction: clicked()

        MouseArea {
            id: tabMouseArea
            anchors.fill: parent
            enabled: !tab.active || tab.hasIcon
            cursorShape: Qt.PointingHandCursor
            hoverEnabled: true
            onClicked: tab.clicked()
        }

        Row {
            id: titleRow
            anchors.centerIn: parent
            spacing: appTheme.spaceXs

            ColorImage {
                anchors.verticalCenter: parent.verticalCenter
                visible: tab.hasIcon
                source: tab.iconSource
                width: appTheme.iconOpticalSizeCompact
                height: width
                sourceSize: Qt.size(width, height)
                color: tabLabel.color
                ToolTip.visible: iconHover.hovered
                ToolTip.text: tab.label
                HoverHandler { id: iconHover }
            }

            Label {
                id: tabLabel
                visible: !tab.hasIcon
                anchors.verticalCenter: parent.verticalCenter
                text: tab.label
                color: tab.active || tabMouseArea.containsMouse
                       ? appTheme.textColor : appTheme.textMutedColor
                font.family: appTheme.uiFontFamily
                font.pixelSize: appTheme.fontSizeCaption
                font.weight: tab.active ? 700 : 600
                font.letterSpacing: tab.compact ? 0.5 : 1.4
                font.capitalization: Font.AllUppercase
            }

            IconActionButton {
                anchors.verticalCenter: parent.verticalCenter
                visible: tab.closable
                width: appTheme.inspectorHeaderActionSize
                height: width
                compact: true
                glyphSizeOverride: 12
                fillIdle: "transparent"
                iconColorDefault: appTheme.textMutedColor
                iconSrc: "qrc:/panel_icons/close.svg"
                actionName: qsTr("Close %1").arg(tab.label)
                onClicked: tab.closeRequested()
            }
        }

        Rectangle {
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 2
            anchors.horizontalCenter: parent.horizontalCenter
            width: Math.min(parent.width, titleRow.implicitWidth + (tab.compact ? 6 : 24))
            height: 2
            color: appTheme.textColor
            visible: tab.active
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        Flickable {
            id: strip
            Layout.fillWidth: true
            Layout.preferredHeight: 36
            Layout.topMargin: 4
            Layout.bottomMargin: 4
            clip: true
            contentWidth: row.width
            contentHeight: height
            boundsBehavior: Flickable.StopAtBounds
            function reveal(tab) {
                if (tab) contentX = Math.max(0, Math.min(tab.x, Math.max(contentX, tab.x + tab.width - width)))
            }
            ScrollBar.horizontal: AlcedoScrollBar {}
            Row {
                id: row
                Repeater {
                    model: root.tabs.length
                    InspectorTab {
                        required property int index
                        readonly property var entry: root.tabs[index]
                        readonly property string key: entry.id
                        compact: root.tabs.length > 3
                        width: Math.max(implicitWidth, strip.width / root.tabs.length)
                        label: ({ "builtin.album": qsTr("Album"), "builtin.image": qsTr("Image"),
                                  "builtin.export": qsTr("Export"), "builtin.photoshop": "Photoshop" })[key]
                               || ExtensionText.text(entry, entry.label || key)
                        iconSource: key === "builtin.photoshop" ? "qrc:/panel_icons/brand-adobe-photoshop.svg" : ""
                        closable: key === "builtin.photoshop" || !!entry.temporary
                        active: root.pageId === key
                        onClicked: root.pageId = key
                        onCloseRequested: root.closeTab(key)
                    }
                }
            }
        }

        ScrollView {
            id: sectionScroll
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(extra.implicitHeight, root.height / 3)
            visible: extra.visible
            clip: true
            contentWidth: availableWidth
            ExtensionSections {
                id: extra
                width: sectionScroll.availableWidth
                group: "library.inspector.sections/" + root.pageId
            }
        }

        // ── Page stack: the whole content tree swaps with the tab ──
        StackLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            currentIndex: root.currentPage < 0 ? 4 : root.currentPage

            AlbumInspectorPanel {
                Layout.fillWidth: true
                Layout.fillHeight: true
                onColorLabelSettingsRequested: root.colorLabelSettingsRequested()
            }

            ImageInspectorPanel {
                Layout.fillWidth: true
                Layout.fillHeight: true
                focusedImage: root.focusedImage
                interactionPolicy: root.interactionPolicy
                onRatingRequested: function(rating) {
                    root.ratingRequested(rating)
                }
                onDescriptionSaveRequested: function(caption) {
                    root.descriptionSaveRequested(caption)
                }
                onRatingReasonSaveRequested: function(reasons) {
                    root.ratingReasonSaveRequested(reasons)
                }
                onContextMenuRequested: function(item, sceneX, sceneY) {
                    root.contextMenuRequested(item, sceneX, sceneY)
                }
            }

            ExportInspectorPanel {
                id: exportInspectorPage
                Layout.fillWidth: true
                Layout.fillHeight: true
                selectionState: root.selectionState
                selectedCount: root.selectedCount
                pageActive: root.currentPage === 2
                onAiModelsPageRequested: root.aiModelsPageRequested()
                onMessageRequested: function(message) { root.messageRequested(message) }
            }

            PhotoshopHandoffPanel {
                id: handoff
                Layout.bottomMargin: 10 + appTheme.spaceMd
                Layout.leftMargin: appTheme.spaceMd
                Layout.rightMargin: appTheme.spaceMd
                Layout.fillWidth: true
                Layout.fillHeight: true
            }
            ScrollView {
                id: extensionScroll
                contentWidth: availableWidth
                clip: true
                Loader {
                    active: root.currentPage < 0
                    width: extensionScroll.availableWidth
                    sourceComponent: ExtensionView {
                        entry: root.tabs.find(t => t.id === root.pageId) || {}
                    }
                }
            }
        }
    }
}
