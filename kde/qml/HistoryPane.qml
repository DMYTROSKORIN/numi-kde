pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts

// History drawer: saved documents, newest first, pinned on top.
// Keyboard: type to search, ↓/↑ to move, Enter opens, Delete removes,
// Ctrl+F returns to the search field, Esc clears the search / closes.
FocusScope {
    id: root

    signal documentOpened()

    // DocumentModel (or the test's mock host), passed explicitly by Main.qml.
    required property var documentModel
    readonly property var history: documentModel ? documentModel.history : null
    readonly property alias searchField: search
    readonly property alias listView: historyList
    readonly property alias notice: paneNotice

    function pal(name, fallback) {
        const w = Window.window
        return (w && w[name] !== undefined) ? w[name] : fallback
    }

    // Called by the drawer every time it opens.
    function activate() {
        if (!history) return
        search.text = ""
        history.refreshDates()
        const row = history.rowOf(root.documentModel.currentDocumentId)
        historyList.currentIndex = historyList.count > 0 ? Math.max(0, row) : -1
        historyList.positionViewAtIndex(Math.max(0, historyList.currentIndex), ListView.Contain)
        search.forceActiveFocus()
    }

    function openRow(row) {
        if (!history) return
        const id = history.idAt(row)
        if (id !== "" && root.documentModel.openDocument(id))
            root.documentOpened()
    }

    function removeRow(row) {
        if (!history) return
        const id = history.idAt(row)
        if (id === "") return
        const title = history.titleOf(id)
        if (history.remove(id)) {
            historyList.currentIndex = Math.min(row, historyList.count - 1)
            paneNotice.show(qsTr("Deleted “%1”").arg(title), qsTr("Undo"),
                            () => history.undoRemoval())
        }
    }

    function togglePin(row) {
        if (!history) return
        const id = history.idAt(row)
        if (id === "") return
        history.setPinned(id, !history.isPinned(id))
        historyList.currentIndex = history.rowOf(id)
    }

    function clearUnpinned() {
        const n = root.documentModel.clearHistory()
        if (n > 0)
            paneNotice.show(n === 1 ? qsTr("Deleted 1 document") : qsTr("Deleted %1 documents").arg(n),
                            qsTr("Undo"), () => history.undoRemoval())
    }

    Shortcut {
        sequence: "Ctrl+F"
        enabled: root.visible
        onActivated: search.forceActiveFocus()
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 6

        RowLayout {
            Layout.fillWidth: true
            Layout.leftMargin: 4

            Controls.Label {
                text: qsTr("History")
                color: root.pal("numiText", "#f0f0f3")
                font.pixelSize: 13
                font.weight: Font.DemiBold
                Layout.fillWidth: true
                Accessible.role: Accessible.Heading
            }

            Controls.Label {
                text: "Ctrl+H"
                color: root.pal("numiMuted", "#6b6d76")
                font.pixelSize: 10
                Accessible.ignored: true
            }
        }

        Controls.TextField {
            id: search
            Layout.fillWidth: true
            placeholderText: qsTr("Search documents…")
            Accessible.name: qsTr("Search documents")
            onTextChanged: {
                if (root.history) root.history.filterText = text
                historyList.currentIndex = historyList.count > 0 ? 0 : -1
            }
            Keys.onDownPressed: {
                if (historyList.count > 0) {
                    historyList.currentIndex = Math.max(0, historyList.currentIndex)
                    historyList.forceActiveFocus()
                }
            }
            Keys.onReturnPressed: root.openRow(historyList.currentIndex)
            Keys.onEnterPressed: root.openRow(historyList.currentIndex)
            Keys.onEscapePressed: (event) => {
                if (text !== "") { text = ""; event.accepted = true }
                else event.accepted = false
            }
        }

        ListView {
            id: historyList
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 2
            model: root.history
            keyNavigationEnabled: true
            highlightMoveDuration: 0
            Accessible.role: Accessible.List
            Accessible.name: qsTr("Saved documents")

            Controls.ScrollBar.vertical: Controls.ScrollBar {}

            section.property: "section"
            section.criteria: ViewSection.FullString
            section.delegate: Controls.Label {
                required property string section
                width: historyList.width
                topPadding: 8
                bottomPadding: 2
                leftPadding: 6
                text: section.toUpperCase()
                color: root.pal("numiMuted", "#6b6d76")
                font.pixelSize: 10
                font.weight: Font.DemiBold
                Accessible.role: Accessible.Heading
            }

            Keys.onReturnPressed: root.openRow(currentIndex)
            Keys.onEnterPressed: root.openRow(currentIndex)
            Keys.onDeletePressed: root.removeRow(currentIndex)
            Keys.onUpPressed: (event) => {
                if (currentIndex <= 0) search.forceActiveFocus()
                else event.accepted = false
            }
            Keys.onPressed: (event) => {
                // Typing while the list has focus continues the search.
                if (event.text.length === 1 && event.text.charCodeAt(0) >= 32 && event.text.charCodeAt(0) !== 127
                        && !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier))) {
                    search.text += event.text
                    search.forceActiveFocus()
                    event.accepted = true
                }
            }

            delegate: Controls.ItemDelegate {
                id: entry

                required property int index
                required property string documentId
                required property string title
                required property string detail
                required property string dateText
                required property string preview
                required property bool pinned
                required property bool isCurrent

                readonly property bool showActions: hovered || ListView.isCurrentItem || pinned

                width: historyList.width
                padding: 6
                leftPadding: 8
                highlighted: ListView.isCurrentItem && historyList.activeFocus
                hoverEnabled: true
                focusPolicy: Qt.NoFocus

                Accessible.name: title + ", " + detail + ", " + dateText
                                 + (isCurrent ? ", " + qsTr("open now") : "")
                                 + (pinned ? ", " + qsTr("pinned") : "")
                Accessible.description: qsTr("Press Enter to open, Delete to remove")

                Controls.ToolTip.visible: hovered && preview !== ""
                Controls.ToolTip.delay: 900
                Controls.ToolTip.text: preview

                onClicked: {
                    historyList.currentIndex = index
                    root.openRow(index)
                }

                background: Rectangle {
                    radius: 5
                    color: entry.highlighted ? root.pal("controlPressed", "#3a3d45")
                         : entry.hovered ? root.pal("controlHover", "#30333b")
                         : "transparent"
                    border.width: entry.ListView.isCurrentItem && historyList.activeFocus ? 1 : 0
                    border.color: root.pal("numiBlue", "#6fc4e8")
                }

                contentItem: ColumnLayout {
                    spacing: 2

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6

                        Rectangle {
                            // Marks the document that is open in the editor.
                            visible: entry.isCurrent
                            Layout.preferredWidth: 6
                            Layout.preferredHeight: 6
                            radius: 3
                            color: root.pal("numiBlue", "#6fc4e8")
                            Layout.alignment: Qt.AlignVCenter
                        }

                        Controls.Label {
                            text: entry.title
                            color: root.pal("numiText", "#f0f0f3")
                            font.pixelSize: 12
                            font.family: "Menlo, Monaco, Consolas, monospace"
                            font.weight: entry.isCurrent ? Font.DemiBold : Font.Normal
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }

                        Controls.Label {
                            text: entry.dateText
                            color: root.pal("numiMuted", "#6b6d76")
                            font.pixelSize: 10
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 0

                        Controls.Label {
                            text: entry.detail
                            color: root.pal("numiMuted", "#6b6d76")
                            font.pixelSize: 10
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }

                        EntryButton {
                            visible: entry.showActions
                            icon.name: entry.pinned ? "window-unpin" : "window-pin"
                            text: entry.pinned ? qsTr("Unpin") : qsTr("Pin (kept when clearing)")
                            checked: entry.pinned
                            onClicked: root.togglePin(entry.index)
                        }

                        EntryButton {
                            visible: entry.hovered || entry.ListView.isCurrentItem
                            icon.name: "edit-delete"
                            text: qsTr("Delete (Del)")
                            onClicked: root.removeRow(entry.index)
                        }
                    }
                }
            }

            ColumnLayout {
                // Empty state (Kirigami PlaceholderMessage layout).
                anchors.centerIn: parent
                width: parent.width - 24
                visible: historyList.count === 0
                spacing: 6

                Controls.ToolButton {
                    Layout.alignment: Qt.AlignHCenter
                    enabled: false
                    flat: true
                    icon.name: root.history && root.history.filterText !== "" ? "edit-find" : "view-history"
                    icon.width: 48
                    icon.height: 48
                    icon.color: root.pal("numiMuted", "#6b6d76")
                    display: Controls.AbstractButton.IconOnly
                    background: null
                    Accessible.ignored: true
                }

                Controls.Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    text: root.history && root.history.filterText !== ""
                          ? qsTr("No documents match “%1”").arg(root.history.filterText)
                          : qsTr("Your documents will appear here")
                    color: root.pal("numiText", "#f0f0f3")
                    font.pixelSize: 13
                }

                Controls.Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    visible: !root.history || root.history.filterText === ""
                    text: qsTr("Documents are saved automatically while you type. Ctrl+N starts a new one.")
                    color: root.pal("numiMuted", "#6b6d76")
                    font.pixelSize: 11
                }
            }
        }

        HistoryNotice {
            id: paneNotice
            Layout.fillWidth: true
        }

        Controls.Button {
            id: clearButton
            Layout.fillWidth: true
            visible: root.history ? root.history.totalCount > 0 : false
            enabled: root.history ? root.history.clearableCount > 0 : false
            icon.name: "edit-clear-history"
            text: qsTr("Delete unpinned…")
            Accessible.name: qsTr("Delete unpinned documents")
            Controls.ToolTip.visible: hovered
            Controls.ToolTip.delay: 600
            Controls.ToolTip.text: qsTr("Pinned documents and the open document are kept")
            onClicked: confirmDialog.open()
        }
    }

    Controls.Dialog {
        id: confirmDialog
        parent: Controls.Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(360, parent ? parent.width - 40 : 360)
        modal: true
        title: qsTr("Delete unpinned documents?")
        standardButtons: Controls.Dialog.Ok | Controls.Dialog.Cancel

        Controls.Label {
            width: parent.width
            wrapMode: Text.WordWrap
            text: {
                const n = root.history ? root.history.clearableCount : 0
                return (n === 1 ? qsTr("1 document will be deleted.") : qsTr("%1 documents will be deleted.").arg(n))
                       + " " + qsTr("Pinned documents and the open document are kept. You can undo this right after.")
            }
        }

        onOpened: {
            const ok = standardButton(Controls.Dialog.Ok)
            if (ok) ok.text = qsTr("Delete")
        }
        onAccepted: root.clearUnpinned()
        onClosed: search.forceActiveFocus()
    }

    component EntryButton: Controls.ToolButton {
        display: Controls.AbstractButton.IconOnly
        implicitWidth: 24
        implicitHeight: 24
        padding: 2
        icon.width: 16
        icon.height: 16
        icon.color: checked ? root.pal("numiBlue", "#6fc4e8") : root.pal("numiMuted", "#6b6d76")
        focusPolicy: Qt.NoFocus
        Accessible.name: text
        Controls.ToolTip.visible: hovered
        Controls.ToolTip.delay: 600
        Controls.ToolTip.text: text
    }
}
