import QtQuick
import HyprFM

Item {
    id: root

    // "grid" | "detailed" | "miller" | "compact"
    property string viewMode: "grid"
    property bool paneActive: true
    property var fileModel: null
    property var millerParentListing: null
    property var millerPreviewListing: null
    property var folderFilterModel: null
    property bool folderFilterEnabled: true
    property bool folderFilterOpen: false
    readonly property bool editingFolderFilter: filterInput.activeFocus
    readonly property bool folderFilterActive: folderFilterOpen && folderFilterModel !== null
        && folderFilterModel.searchQuery !== ""
    readonly property var displayedModel: folderFilterActive ? folderFilterModel : fileModel
    property string currentPath: ""
    property bool showComputer: false
    property Item scratchpadOverlay: null
    // Why the folder could not be listed; shown instead of an empty view (#74).
    property string loadError: ""
    // How much wider this view will be once a running pane animation ends
    // (negative when it is shrinking). The grid is laid out at that width
    // and clipped by the pane, so its columns do not reflow every frame.
    property real settledWidthOffset: 0

    signal fileActivated(string filePath, bool isDirectory)
    signal openInNewTabRequested(string path)
    signal openInSplitViewRequested(string path)
    signal drivePropertiesRequested(var drive)
    signal featureHintRequested(string message)
    signal contextMenuRequested(string filePath, bool isDirectory, point position)
    signal sideContextMenuRequested(string filePath, bool isDirectory, point position)
    signal selectionChanged()
    signal interactionStarted()
    signal transferRequested(var paths, string destinationPath, bool moveOperation)
    signal sortRequested(string column, bool ascending)

    // Each view is built the first time it is shown and kept after that, so
    // switching back is instant without building unseen views at startup.
    // Null until built.
    readonly property var gridViewItem: gridLoader.item
    readonly property var detailedViewItem: detailedLoader.item
    readonly property var millerViewItem: millerLoader.item
    readonly property var compactViewItem: compactLoader.item
    readonly property var computerViewItem: computerLoader.item
    readonly property var interfaceZoom: interfaceZoomControls
    readonly property bool editingPreview: !root.showComputer && root.viewMode === "miller"
        && !!root.millerViewItem && root.millerViewItem.editingPreview
    readonly property bool hasUnsavedPreviewEdit: !!root.millerViewItem && root.millerViewItem.hasUnsavedPreviewEdit
    readonly property int viewZoomPercent: {
        const view = activeView()
        if (showComputer || !view) return 0
        if (viewMode === "grid") return Math.round(view.gridZoomFactor * 100)
        const defaultHeight = Math.max(Theme.defaultFileRowHeight, view.minRowHeight)
        return Math.round(100 * Math.max(view.rowHeight, view.minRowHeight) / defaultHeight)
    }

    InterfaceZoom {
        id: interfaceZoomControls
        anchors.fill: parent
        z: 100
        fileView: root.activeView()
        viewZoomEnabled: !root.showComputer && root.scratchpadOverlay !== root
        previewControls: !root.showComputer && root.viewMode === "miller" && root.millerViewItem
            && !root.millerViewItem.scratchpadOpen && !root.millerViewItem.editingPreview
            ? root.millerViewItem.previewControls : null
    }

    function clamp(value, lo, hi) {
        return Math.max(lo, Math.min(hi, value))
    }

    // Row views raise their minimum row height with the interface font
    // (minRowHeight). That floor only limits what is shown: the saved row
    // height stays the size the user picked, so enlarging the text and then
    // resetting it brings rows back down instead of keeping them inflated.
    // A view's floor without any font is 22 (see their minRowHeight).
    readonly property int rowHeightFloor: 22
    property bool applyingZoom: false
    // What a newly built view saves: the session value, corrected only for
    // the font-independent range, or the view's own default when none.
    function savedRowHeight(saved, current, maximum) {
        return saved > 0 ? clamp(saved, rowHeightFloor, maximum) : current
    }

    // Zoom is persisted in sessionState. A view takes the saved value when it
    // is built and writes back what it actually accepted, since views clamp:
    // an out-of-range or negative value in session.json would otherwise be
    // shown corrected but never fixed on disk. Values of 0 mean "nothing
    // saved", so the view keeps its own default. Each pane then zooms on its
    // own (Ctrl+Wheel over it, as in other file managers) and keeps writing
    // what it shows, so a new tab or the next start begins there; it does
    // not follow the other pane's writes. The settings sliders mean every
    // pane, and say so with sessionState.applyZoomToAllPanes().
    // Row heights set here come from sessionState or follow a font change, so
    // they are not written back (applyingZoom); see rowHeightFloor. A saved
    // row height outside the font-independent range is corrected in
    // sessionState first, then applied.
    function applyZoom() {
        const grid = root.gridViewItem
        const detailed = root.detailedViewItem
        const miller = root.millerViewItem
        const compact = root.compactViewItem
        const rows = [[compact, "rowHeightCompact"], [detailed, "rowHeightDetailed"], [miller, "rowHeightMiller"]]
        for (var i = 0; i < rows.length; ++i) {
            const view = rows[i][0]
            const key = rows[i][1]
            if (!view || !(sessionState[key] > 0)) continue
            const corrected = clamp(sessionState[key], rowHeightFloor, view.maxRowHeight)
            if (corrected !== sessionState[key])
                sessionState[key] = corrected
        }
        root.applyingZoom = true
        if (compact && sessionState.rowHeightCompact > 0)
            compact.rowHeight = clamp(sessionState.rowHeightCompact, compact.minRowHeight, compact.maxRowHeight)
        if (grid && sessionState.gridColumns > 0)
            grid.columnCount = clamp(sessionState.gridColumns, grid.minColumns, grid.maxColumns)
        if (grid && sessionState.gridIconSize > 0)
            grid.setZoomIconSize(sessionState.gridIconSize, false)
        if (detailed && sessionState.rowHeightDetailed > 0)
            detailed.rowHeight = clamp(sessionState.rowHeightDetailed,
                                       detailed.minRowHeight, detailed.maxRowHeight)
        if (miller && sessionState.rowHeightMiller > 0)
            miller.rowHeight = clamp(sessionState.rowHeightMiller,
                                     miller.minRowHeight, miller.maxRowHeight)
        root.applyingZoom = false
    }

    Connections {
        target: sessionState
        function onZoomAppliedToAllPanes() { root.applyZoom() }
    }

    function activeView() {
        if (showComputer) return computerViewItem
        if (viewMode === "grid") return gridViewItem
        if (viewMode === "miller") return millerViewItem
        if (viewMode === "compact") return compactViewItem
        return detailedViewItem
    }
    property var pendingSelection: null
    onCurrentPathChanged: {
        closeFolderFilter()
        if (pendingSelection && pendingSelection.destination !== currentPath)
            pendingSelection = null
    }
    onFileModelChanged: closeFolderFilter()
    onFolderFilterEnabledChanged: if (!folderFilterEnabled) closeFolderFilter()

    function handleFilterKey(event) {
        if (!folderFilterEnabled || !folderFilterModel || !fileModel || showComputer)
            return
        const view = activeView()
        if (view && view.inlineEdit && (view.inlineEdit.active || view.inlineEdit.pending))
            return
        if (event.key === Qt.Key_Escape && folderFilterOpen) {
            closeFolderFilter(true)
            event.accepted = true
            return
        }
        if ((event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))
                || !event.text || /[\x00-\x1f\x7f]/.test(event.text)
                || (event.key === Qt.Key_Space && !folderFilterOpen))
            return
        if (!folderFilterOpen) {
            folderFilterModel.switchSourceModel(fileModel)
            folderFilterOpen = true
        }
        filterInput.forceActiveFocus()
        filterInput.insert(filterInput.length, event.text)
        filterInput.cursorPosition = filterInput.length
        event.accepted = true
    }

    function updateFolderFilter(query) {
        if (!folderFilterModel || folderFilterModel.searchQuery === query)
            return
        // The row indices refer to a different model at either end of the filter.
        const view = activeView()
        if (view && view.clearSelection && (query === "" || folderFilterModel.searchQuery === ""))
            view.clearSelection()
        folderFilterModel.searchQuery = query
        selectionChanged()
    }

    function closeFolderFilter(refocus) {
        if (!folderFilterOpen)
            return
        filterInput.clear()
        folderFilterOpen = false
        const view = refocus ? activeView() : null
        if (view)
            view.forceActiveFocus()
    }

    function focusFirstFilteredFile() {
        if (displayedModel && displayedModel.rowCount() > 0) {
            const firstPath = displayedModel.filePath
                ? displayedModel.filePath(0)
                : (displayedModel.data(displayedModel.index(0, 0), 258) || "")
            focusPath(firstPath, true)
        }
    }

    Rectangle {
        id: folderFilterBar
        anchors.top: parent.top
        anchors.right: parent.right
        width: Math.min(parent.width, 380)
        height: visible ? Math.max(34, Math.ceil(Theme.fontNormal * 4 / 3) + 14) : 0
        visible: root.folderFilterOpen
        color: Theme.surface
        radius: Theme.radiusSmall
        border.color: filterInput.activeFocus ? Theme.accent : Theme.overlay

        IconSearch {
            id: filterIcon
            anchors.left: parent.left
            anchors.leftMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            size: 16
            color: Theme.accent
        }
        TextInput {
            id: filterInput
            objectName: "folderFilterInput"
            Accessible.name: qsTr("Filter filenames")
            anchors.left: filterIcon.right
            anchors.right: clearFilter.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.leftMargin: 8
            anchors.rightMargin: 3
            verticalAlignment: TextInput.AlignVCenter
            font.pointSize: Theme.fontNormal
            color: Theme.text
            selectionColor: Theme.accent
            selectedTextColor: Theme.base
            clip: true
            onTextChanged: root.updateFolderFilter(text)
            onActiveFocusChanged: if (activeFocus) root.interactionStarted()
            Keys.onEscapePressed: root.closeFolderFilter(true)
            Keys.onDownPressed: root.focusFirstFilteredFile()
            Keys.onReturnPressed: root.focusFirstFilteredFile()
            Keys.onEnterPressed: root.focusFirstFilteredFile()

            Text {
                anchors.fill: parent
                visible: filterInput.text === ""
                text: qsTr("Filter filenames…")
                color: Theme.muted
                font: filterInput.font
                verticalAlignment: Text.AlignVCenter
            }
        }
        HoverRect {
            id: clearFilter
            anchors.right: parent.right
            anchors.rightMargin: 4
            anchors.verticalCenter: parent.verticalCenter
            width: 26
            height: 26
            tooltip: qsTr("Clear filter (Esc)")
            onClicked: root.closeFolderFilter(true)
            IconX {
                anchors.centerIn: parent
                size: 14
                color: Theme.subtext
            }
        }
    }

    function restoreSelection(paths, cursorPath, destination) {
        pendingSelection = {paths: paths, cursor: cursorPath, destination: destination}
        Qt.callLater(applyPendingSelection)
    }
    function applyPendingSelection() {
        const pending = pendingSelection
        const view = activeView()
        if (!pending || !view || !fileModel || fileModel.isLoading) return
        if (fileModel.rootPath !== undefined && fileModel.rootPath !== pending.destination) return
        if (view.rowForPath && view.restoreSelection) {
            var indices = []
            for (var i = 0; i < pending.paths.length; ++i) {
                const row = view.rowForPath(pending.paths[i])
                if (row >= 0) indices.push(row)
            }
            view.restoreSelection(indices, view.rowForPath(pending.cursor))
        }
        pendingSelection = null
    }
    Connections {
        target: root.fileModel
        ignoreUnknownSignals: true
        function onModelReset() { Qt.callLater(root.applyPendingSelection) }
        function onIsLoadingChanged() { Qt.callLater(root.applyPendingSelection) }
    }

    function selectAll() {
        const view = activeView()
        if (view)
            view.selectAll()
    }

    // Only a shown view has a model, and focusPath ignores a view without
    // one, so this only ever reaches the view on screen.
    function focusPath(path, reveal) {
        const view = activeView()
        if (view)
            view.focusPath(path, reveal)
    }

    Loader {
        id: gridLoader
        anchors.left: parent.left
        anchors.top: folderFilterBar.bottom
        anchors.bottom: parent.bottom
        width: Math.max(0, parent.width + root.settledWidthOffset)
        active: root.viewMode === "grid" || item !== null
        sourceComponent: Component {
            FileGridView {
                property bool zoomReady: false
                visible: !root.showComputer && root.viewMode === "grid"
                model: visible ? root.displayedModel : null
                currentPath: root.currentPath
                literalHighlight: root.folderFilterActive

                onFilterKeyPressed: event => root.handleFilterKey(event)
                onFileActivated: (fp, isDir) => root.fileActivated(fp, isDir)
                onContextMenuRequested: (fp, isDir, pos) => root.contextMenuRequested(fp, isDir, pos)
                onSelectedIndicesChanged: root.selectionChanged()
                onInteractionStarted: root.interactionStarted()
                onTransferRequested: (paths, destinationPath, moveOperation) => root.transferRequested(paths, destinationPath, moveOperation)
                onColumnCountChanged: if (zoomReady) sessionState.gridColumns = columnCount
                onZoomIconSizeChanged: if (zoomReady) sessionState.gridIconSize = Math.round(zoomIconSize)

                Component.onCompleted: {
                    if (sessionState.gridColumns > 0)
                        columnCount = root.clamp(sessionState.gridColumns, minColumns, maxColumns)
                    sessionState.gridColumns = columnCount
                    if (sessionState.gridIconSize > 0)
                        setZoomIconSize(sessionState.gridIconSize, false)
                    sessionState.gridIconSize = Math.round(zoomIconSize)
                    zoomReady = true
                }
            }
        }
    }

    Loader {
        id: detailedLoader
        anchors.fill: parent
        anchors.topMargin: folderFilterBar.height
        active: root.viewMode === "detailed" || item !== null
        sourceComponent: Component {
            FileDetailedView {
                property bool zoomReady: false
                visible: !root.showComputer && root.viewMode === "detailed"
                viewModel: visible ? root.displayedModel : null
                folderCountModel: root.fileModel
                currentPath: root.currentPath
                literalHighlight: root.folderFilterActive

                onFilterKeyPressed: event => root.handleFilterKey(event)
                onFileActivated: (fp, isDir) => root.fileActivated(fp, isDir)
                onContextMenuRequested: (fp, isDir, pos) => root.contextMenuRequested(fp, isDir, pos)
                onSortRequested: (col, asc) => root.sortRequested(col, asc)
                onSelectedIndicesChanged: root.selectionChanged()
                onInteractionStarted: root.interactionStarted()
                onTransferRequested: (paths, destinationPath, moveOperation) => root.transferRequested(paths, destinationPath, moveOperation)
                onRowHeightChanged: if (zoomReady && !root.applyingZoom) sessionState.rowHeightDetailed = rowHeight
                // The font sets this floor; react to the view's own value, which a
                // Theme.fontNormal handler could read before it updates.
                onMinRowHeightChanged: if (zoomReady) root.applyZoom()

                Component.onCompleted: {
                    const saved = sessionState.rowHeightDetailed
                    if (saved > 0)
                        rowHeight = root.clamp(saved, minRowHeight, maxRowHeight)
                    sessionState.rowHeightDetailed = root.savedRowHeight(saved, rowHeight, maxRowHeight)
                    zoomReady = true
                }
            }
        }
    }

    Loader {
        id: millerLoader
        anchors.fill: parent
        anchors.topMargin: folderFilterBar.height
        active: root.viewMode === "miller" || item !== null
        sourceComponent: Component {
            FileMillerView {
                paneActive: root.paneActive
                parentListing: root.millerParentListing || millerParentModel
                previewListing: root.millerPreviewListing || millerPreviewModel
                editingFolderFilter: root.editingFolderFilter
                scratchpadOpen: root.scratchpadOverlay === scratchpadHost
                property bool zoomReady: false
                visible: !root.showComputer && root.viewMode === "miller"
                fileModel: visible ? root.displayedModel : null
                currentPath: root.currentPath
                literalHighlight: root.folderFilterActive

                onFilterKeyPressed: event => root.handleFilterKey(event)
                onFileActivated: (fp, isDir) => root.fileActivated(fp, isDir)
                onContextMenuRequested: (fp, isDir, pos) => root.contextMenuRequested(fp, isDir, pos)
                onSideContextMenuRequested: (fp, isDir, pos) => root.sideContextMenuRequested(fp, isDir, pos)
                onSelectionChanged: root.selectionChanged()
                onInteractionStarted: root.interactionStarted()
                onTransferRequested: (paths, destinationPath, moveOperation) => root.transferRequested(paths, destinationPath, moveOperation)
                onRowHeightChanged: if (zoomReady && !root.applyingZoom) sessionState.rowHeightMiller = rowHeight
                // The font sets this floor; react to the view's own value, which a
                // Theme.fontNormal handler could read before it updates.
                onMinRowHeightChanged: if (zoomReady) root.applyZoom()

                Component.onCompleted: {
                    const saved = sessionState.rowHeightMiller
                    if (saved > 0)
                        rowHeight = root.clamp(saved, minRowHeight, maxRowHeight)
                    sessionState.rowHeightMiller = root.savedRowHeight(saved, rowHeight, maxRowHeight)
                    zoomReady = true
                }
            }
        }
    }

    Loader {
        id: compactLoader
        anchors.fill: parent
        anchors.topMargin: folderFilterBar.height
        active: root.viewMode === "compact" || item !== null
        sourceComponent: Component {
            FileCompactView {
                property bool zoomReady: false
                visible: !root.showComputer && root.viewMode === "compact"
                model: visible ? root.displayedModel : null
                currentPath: root.currentPath
                literalHighlight: root.folderFilterActive

                onFilterKeyPressed: event => root.handleFilterKey(event)
                onFileActivated: (fp, isDir) => root.fileActivated(fp, isDir)
                onContextMenuRequested: (fp, isDir, pos) => root.contextMenuRequested(fp, isDir, pos)
                onSelectedIndicesChanged: root.selectionChanged()
                onInteractionStarted: root.interactionStarted()
                onTransferRequested: (paths, destinationPath, moveOperation) => root.transferRequested(paths, destinationPath, moveOperation)
                onRowHeightChanged: if (zoomReady && !root.applyingZoom) sessionState.rowHeightCompact = rowHeight
                // The font sets this floor; react to the view's own value, which a
                // Theme.fontNormal handler could read before it updates.
                onMinRowHeightChanged: if (zoomReady) root.applyZoom()

                Component.onCompleted: {
                    const saved = sessionState.rowHeightCompact
                    if (saved > 0)
                        rowHeight = root.clamp(saved, minRowHeight, maxRowHeight)
                    sessionState.rowHeightCompact = root.savedRowHeight(saved, rowHeight, maxRowHeight)
                    zoomReady = true
                }
            }
        }
    }

    Loader {
        id: computerLoader
        anchors.fill: parent
        active: root.showComputer || item !== null
        sourceComponent: Component {
            ComputerView {
                objectName: "computerView"
                visible: root.showComputer
                viewMode: root.viewMode
                onFileActivated: (path, isDir) => root.fileActivated(path, isDir)
                onOpenInNewTabRequested: path => root.openInNewTabRequested(path)
                onOpenInSplitViewRequested: path => root.openInSplitViewRequested(path)
                onDrivePropertiesRequested: drive => root.drivePropertiesRequested(drive)
                onFeatureHintRequested: message => root.featureHintRequested(message)
                onInteractionStarted: root.interactionStarted()
                onSelectionChanged: root.selectionChanged()
            }
        }
    }

    Text {
        objectName: "loadErrorText"
        anchors.centerIn: parent
        width: Math.min(parent.width - 48, 420)
        visible: !root.showComputer && (root.loadError !== ""
            || (root.folderFilterActive && root.folderFilterModel.count === 0 && !root.fileModel.isLoading))
        text: root.loadError || qsTr("No matching files")
        color: Theme.subtext
        font.pointSize: Theme.fontNormal
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
    }
}
