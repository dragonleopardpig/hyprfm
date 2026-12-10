.pragma library

// Sort directions named by what they show. FileSystemModel's "ascending"
// lists the LARGEST files and the NEWEST dates first (Qt's QDir order), which
// a bare "Ascending" never said: the menus and settings use these words.
function columnLabel(column) {
    switch (column) {
    case "size": return qsTr("Size")
    case "modified": return qsTr("Date Modified")
    case "type": return qsTr("Type")
    default: return qsTr("Name")
    }
}

function directionLabel(column, ascending) {
    switch (column) {
    case "size": return ascending ? qsTr("Largest first") : qsTr("Smallest first")
    case "modified": return ascending ? qsTr("Newest first") : qsTr("Oldest first")
    default: return ascending ? qsTr("A to Z") : qsTr("Z to A")   // name, type
    }
}
