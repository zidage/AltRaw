import QtQuick
import "PhotoFlags.js" as PhotoFlags

// The owner publishes the flag after a successful write. A mixed selection has no filled icon.
Row {
    id: root
    required property int flag
    required property bool editor
    signal flagRequested(int value)

    Repeater {
        model: [PhotoFlags.picked, PhotoFlags.markedForDeletion]
        delegate: IconActionButton {
            required property int modelData
            readonly property bool pick: modelData === PhotoFlags.picked
            readonly property int requestedFlag: selected ? PhotoFlags.unflagged : modelData

            objectName: root.editor ? (pick ? "editorFilmstripPick" : "editorFilmstripMarkForDeletion")
                                    : "libraryPhotoFlagButton_" + modelData
            compact: true
            focusOnPointerPress: false
            selected: root.flag === modelData
            fillIdle: "transparent"
            fillSelected: "transparent"
            showHoverFill: false
            showFocusRing: false
            iconSrc: pick ? (selected ? "qrc:/panel_icons/pick-flag.svg"
                                      : "qrc:/panel_icons/pick-flag-outline.svg")
                          : (selected ? "qrc:/panel_icons/trash-filled.svg"
                                      : "qrc:/panel_icons/trash.svg")
            iconColorDefault: activeFocus || pointer.hovered ? appTheme.textMutedColor
                              : (selected ? appTheme.textColor : appTheme.ratingStarEmptyColor)
            HoverHandler { id: pointer }

            Accessible.checkable: true
            Accessible.checked: selected
            actionName: PhotoFlags.action(modelData)
            toolTipText: PhotoFlags.action(requestedFlag)
            toolTipCommandId: (root.editor ? "editor." : "library.")
                              + (selected ? "clearPhotoFlag" : (pick ? "pickPhoto" : "markPhotoForDeletion"))
            onClicked: root.flagRequested(requestedFlag)
        }
    }
}
