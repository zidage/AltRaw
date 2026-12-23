.pragma library

// Keep these codes in the order defined by the Image domain's PhotoFlag enum.
// Kept is a filter for all photos without a deletion mark, never a stored flag.
var keptFilter = -2
var unflagged = 0
var picked = 1
var markedForDeletion = 2

function label(flag) {
    switch (flag) {
    case unflagged: return qsTranslate("PhotoFlags", "Unflagged")
    case picked: return qsTranslate("PhotoFlags", "Picked")
    case markedForDeletion: return qsTranslate("PhotoFlags", "Marked for Deletion")
    default: return ""
    }
}

function action(flag) {
    switch (flag) {
    case unflagged: return qsTranslate("PhotoFlags", "Clear Flag")
    case picked: return qsTranslate("PhotoFlags", "Pick")
    case markedForDeletion: return qsTranslate("PhotoFlags", "Mark for Deletion")
    default: return ""
    }
}
