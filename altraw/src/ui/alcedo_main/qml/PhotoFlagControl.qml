import QtQuick
import "PhotoFlags.js" as PhotoFlags

// Only a flag shared by all selected photos clears on the next click.
Row {
    id: root
    required property int flag
    required property bool editor
    property int buttonSize: appTheme.iconButtonHitSizeCompact
    property bool hasPicks: false
    property bool hasDeletions: false
    signal flagRequested(int value)

    Repeater {
        model: [PhotoFlags.picked, PhotoFlags.markedForDeletion]
        delegate: IconActionButton {
            required property int modelData
            readonly property bool pick: modelData === PhotoFlags.picked
            readonly property bool partial: !selected && (pick ? root.hasPicks : root.hasDeletions)
            readonly property bool filled: selected || partial
            readonly property int requestedFlag: selected ? PhotoFlags.unflagged : modelData

            objectName: root.editor ? (pick ? "editorFilmstripPick" : "editorFilmstripMarkForDeletion")
                                    : "libraryPhotoFlagButton_" + modelData
            compact: root.editor
            width: root.buttonSize
            height: root.buttonSize
            focusOnPointerPress: false
            selected: root.flag === modelData
            fillIdle: "transparent"
            fillSelected: "transparent"
            showHoverFill: false
            showFocusRing: false
            iconSrc: pick ? (filled ? "qrc:/panel_icons/pick-flag.svg"
                                    : "qrc:/panel_icons/pick-flag-outline.svg")
                          : (filled ? "qrc:/panel_icons/trash-filled.svg"
                                    : "qrc:/panel_icons/trash.svg")
            iconColorDefault: selected ? appTheme.iconColor
                              : (partial || activeFocus || pointer.hovered
                                 ? appTheme.textMutedColor : appTheme.ratingStarEmptyColor)
            HoverHandler { id: pointer }

            Accessible.checkable: true
            Accessible.checked: selected
            Accessible.description: partial ? qsTranslate("LibraryMarksControl", "Mixed") : actionName
            actionName: PhotoFlags.action(modelData)
            toolTipText: PhotoFlags.action(requestedFlag)
            toolTipCommandId: (root.editor ? "editor." : "library.")
                              + (selected ? "clearPhotoFlag" : (pick ? "pickPhoto" : "markPhotoForDeletion"))
            onClicked: root.flagRequested(requestedFlag)
        }
    }
}
