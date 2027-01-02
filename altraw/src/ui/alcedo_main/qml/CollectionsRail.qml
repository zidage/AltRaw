import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Rail of the folded Collections sidebar in the Library (#1028): Search, Background Tasks,
// All Photos, Collections, and Import. A hover on All Photos or Collections shows the
// sidebar over the workspace after collectionsPeekDelayMs; a click on Collections shows it
// at once.
Rectangle {
    id: rail
    objectName: "collectionsRail"

    property var theme
    property bool allPhotosSelected: false
    // True while the pointer is on a rail button that shows the sidebar.
    readonly property bool peekHovered: allPhotosHover.hovered || collectionsHover.hovered

    property var maintenanceController: null
    signal projectMaintenanceRequested()
    LibraryUtilities { id: utilities; panel: rail }
    signal searchRequested()
    signal backgroundTasksRequested()
    signal allPhotosRequested()
    signal peekRequested()
    signal importRequested(var anchorItem)

    radius: appTheme.panelRadius
    color: theme ? theme.colBgPanel : appTheme.bgPanelColor

    // Icon ink of a rail button: muted, as the editor side panel icons; selection and hover
    // brighten it.
    function iconInk(selected, hovered) {
        return selected || hovered ? appTheme.textColor : appTheme.textMutedColor
    }

    onPeekHoveredChanged: {
        if (peekHovered) {
            peekTimer.restart()
        } else {
            peekTimer.stop()
        }
    }

    Timer {
        id: peekTimer
        interval: appTheme.collectionsPeekDelayMs
        onTriggered: {
            if (rail.peekHovered) {
                rail.peekRequested()
            }
        }
    }

    // A photo drag of the Library over the rail shows the sidebar, so the drag reaches the
    // rows of the tree. The rail names no folder and takes no drop.
    PhotoDropArea {
        objectName: "collectionsRailPhotoDrop"
        anchors.fill: parent
        onContainsDragChanged: {
            if (containsDrag) {
                rail.peekRequested()
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: appTheme.spaceSm
        anchors.bottomMargin: appTheme.spaceSm
        spacing: appTheme.spaceXs

        Repeater {
            model: utilities.entries
            delegate: IconActionButton {
                required property var modelData
                objectName: "collectionsRail" + (modelData.tabId === "search" ? "Search"
                    : modelData.tabId === "background-tasks" ? "BackgroundTasks" : modelData.tabId)
                Layout.alignment: Qt.AlignHCenter
                compact: true
                enabled: modelData.available
                actionName: modelData.label
                toolTipText: modelData.reason || actionName
                iconSrc: modelData.iconSource
                iconColorDefault: rail.iconInk(false, utilityHover.hovered)
                HoverHandler { id: utilityHover }
                onClicked: utilities.run(modelData.tabId)
            }
        }

        Rectangle {
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: appTheme.spaceXl
            Layout.preferredHeight: 1
            Layout.topMargin: appTheme.spaceXs
            Layout.bottomMargin: appTheme.spaceXs
            color: appTheme.dividerColor
        }

        IconActionButton {
            objectName: "collectionsRailAllPhotos"
            Layout.alignment: Qt.AlignHCenter
            compact: true
            selected: rail.allPhotosSelected
            actionName: qsTr("All Photos")
            iconSrc: "qrc:/panel_icons/image.svg"
            iconColorDefault: rail.iconInk(rail.allPhotosSelected, allPhotosHover.hovered)
            onClicked: rail.allPhotosRequested()

            HoverHandler {
                id: allPhotosHover
            }
        }

        IconActionButton {
            objectName: "collectionsRailCollections"
            Layout.alignment: Qt.AlignHCenter
            compact: true
            selected: !rail.allPhotosSelected
            actionName: qsTr("Collections")
            iconSrc: "qrc:/panel_icons/folder.svg"
            iconColorDefault: rail.iconInk(!rail.allPhotosSelected, collectionsHover.hovered)
            onClicked: rail.peekRequested()

            HoverHandler {
                id: collectionsHover
            }
        }

        Item {
            Layout.fillHeight: true
        }

        // The import entry keeps the light fill of the Import button of the open sidebar.
        IconActionButton {
            id: importButton
            objectName: "collectionsRailImport"
            Layout.alignment: Qt.AlignHCenter
            compact: true
            actionName: qsTr("Import")
            iconSrc: "qrc:/panel_icons/tray-download.svg"
            iconColorDefault: rail.theme ? rail.theme.filledActionInk(true) : appTheme.bgBaseColor
            fillIdle: rail.theme ? rail.theme.filledActionFill(true, false, false)
                                 : appTheme.textColor
            fillHover: rail.theme ? rail.theme.filledActionFill(true, true, false)
                                  : appTheme.textColor
            fillPressed: rail.theme ? rail.theme.filledActionFill(true, true, true)
                                    : appTheme.textColor
            onClicked: rail.importRequested(importButton)
        }
    }
}
