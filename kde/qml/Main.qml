pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as Controls
import QtCore

Controls.ApplicationWindow {
    id: root

    // The C++ objects, passed by main.cpp with setInitialProperties (no context
    // properties): DocumentModel, ShortcutManager, UpdateChecker.
    required property var documentModel
    required property var shortcutManager
    required property var updateChecker

    width: windowSettings.savedWidth
    height: windowSettings.savedHeight
    minimumWidth: 420
    minimumHeight: 320
    visible: false
    title: qsTr("Numi-KDE")
    color: "transparent"
    flags: Qt.Window | Qt.FramelessWindowHint

    property bool alwaysOnTop: windowSettings.alwaysOnTop
    onAlwaysOnTopChanged: {
        windowSettings.alwaysOnTop = alwaysOnTop
        // We DO NOT change root.flags here. Changing flags causes the window
        // to recreate and jump to the center of the screen.
        // The C++ DocumentModel::setKeepAbove handles the actual window state.
        if (root.documentModel) {
            Qt.callLater(() => root.documentModel.setKeepAbove(root.alwaysOnTop))
        }
    }

    property int fontSize: windowSettings.fontSize
    onFontSizeChanged: windowSettings.fontSize = fontSize

    property int resultWidth: windowSettings.resultWidth
    onResultWidthChanged: windowSettings.resultWidth = resultWidth

    property int decimalPlaces: windowSettings.decimalPlaces
    onDecimalPlacesChanged: {
        windowSettings.decimalPlaces = decimalPlaces
        if (root.documentModel) {
            root.documentModel.decimalPlaces = decimalPlaces
        }
    }

    property bool showResultsSeparator: windowSettings.showResultsSeparator
    onShowResultsSeparatorChanged: windowSettings.showResultsSeparator = showResultsSeparator

    property bool escHidesWindow: windowSettings.escHidesWindow
    onEscHidesWindowChanged: windowSettings.escHidesWindow = escHidesWindow

    // Only save x/y after user-initiated movement or resize. Compositor remap
    // placement must never overwrite the last user position.
    property bool positionSaveEnabled: false

    readonly property color numiWindow: "#22242a"
    readonly property color numiTitle: "#5d5f69"
    readonly property color numiText: "#f0f0f3"
    readonly property color numiMuted: "#6b6d76"
    readonly property color numiYellow: "#ffd35a"
    readonly property color numiBlue: "#6fc4e8"
    readonly property color numiGreen: "#8fd14f"
    readonly property color numiRed: "#ff5f57"
    readonly property color controlHover: "#30333b"
    readonly property color controlPressed: "#3a3d45"
    readonly property color numiPanel: "#2d303a"
    readonly property color numiBorder: "#3a3d47"
    readonly property color numiNotice: "#2f3a48"

    Settings {
        id: windowSettings
        category: "Window"
        property int savedWidth: 456
        property int savedHeight: 368
        property int savedX: -1
        property int savedY: -1
        property bool alwaysOnTop: true
        property int fontSize: 16
        property int resultWidth: 124
        property int decimalPlaces: 3
        property bool showResultsSeparator: true
        property bool escHidesWindow: true
    }

    function restoreSavedPosition() {
        if (root.documentModel && root.documentModel.isWayland) {
            return
        }
        if (windowSettings.savedX >= 0) {
            root.x = windowSettings.savedX
        }
        if (windowSettings.savedY >= 0) {
            root.y = windowSettings.savedY
        }
    }

    function hideWindow() {
        if (root.documentModel) root.documentModel.saveSession()
        restorePositionTimer.stop()
        positionSaveEnabled = false
        root.hide()
    }

    function armPositionSave() {
        if (visible) {
            positionSaveEnabled = true
        }
    }

    Timer {
        id: restorePositionTimer
        interval: 75
        repeat: false
        onTriggered: root.restoreSavedPosition()
    }

    Component.onCompleted: {
        if (root.documentModel) {
            root.documentModel.decimalPlaces = decimalPlaces
        }
        restoreSavedPosition()
    }

    // Re-apply skip-taskbar and keep-above whenever the window becomes visible
    // (X11 EWMH states are reset on each unmap/remap).
    onVisibleChanged: {
        if (visible) {
            positionSaveEnabled = false
            restoreSavedPosition()
            restorePositionTimer.restart()
            if (root.documentModel) {
                Qt.callLater(() => root.documentModel.setKeepAbove(root.alwaysOnTop))
            }
            Qt.callLater(() => documentPage.focusEditor())
        } else {
            restorePositionTimer.stop()
            positionSaveEnabled = false
        }
    }

    // Only remember the size of a normal (not maximized) window, otherwise a
    // maximized session would come back as a huge "normal" window.
    onWidthChanged: if (visibility === Window.Windowed) windowSettings.savedWidth = width
    onHeightChanged: if (visibility === Window.Windowed) windowSettings.savedHeight = height
    onXChanged: {
        if (root.documentModel && root.documentModel.isWayland) return
        if (positionSaveEnabled && visible) windowSettings.savedX = x
    }
    onYChanged: {
        if (root.documentModel && root.documentModel.isWayland) return
        if (positionSaveEnabled && visible) windowSettings.savedY = y
    }

    onClosing: (close) => {
        close.accepted = false
        hideWindow()
    }

    background: Rectangle {
        color: "transparent"
    }

    Rectangle {
        id: windowSurface

        anchors.fill: parent
        radius: 7
        color: root.numiWindow
        border.color: "#1a1b20"
        border.width: 1

        layer.enabled: true

        Rectangle {
            id: titleBar

            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            height: 45
            radius: windowSurface.radius
            color: root.numiWindow

            MouseArea {
                anchors.fill: parent
                onDoubleClicked: root.visibility = root.visibility === Window.Maximized ? Window.Windowed : Window.Maximized
                onPressed: {
                    root.armPositionSave()
                    root.startSystemMove()
                }
            }

            Controls.ToolButton {
                id: historyButton
                objectName: "historyButton"

                anchors.left: parent.left
                anchors.leftMargin: 16
                anchors.verticalCenter: parent.verticalCenter
                width: 30
                height: 30
                padding: 0
                // The ↺ glyph, not a theme icon: under the org.kde.desktop style a
                // ToolButton with its own background paints no icon (empty in 0.1.92).
                text: "↺"
                font.pixelSize: 20
                hoverEnabled: true
                Accessible.name: qsTr("History")
                Controls.ToolTip.visible: hovered
                Controls.ToolTip.delay: 600
                Controls.ToolTip.text: qsTr("History (Ctrl+H)")

                onClicked: root.toggleHistory()

                contentItem: Text {
                    text: historyButton.text
                    color: root.numiMuted
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    font: historyButton.font
                }

                background: Rectangle {
                    radius: 5
                    color: historyButton.down ? root.controlPressed : historyButton.hovered ? root.controlHover : "transparent"
                }
            }

            Controls.Label {
                anchors.centerIn: parent
                text: "Numi-KDE"
                color: root.numiTitle
                font.pixelSize: 14
                font.weight: Font.DemiBold
            }

            Rectangle {
                id: networkStatusIndicator
                anchors.left: parent.left
                anchors.leftMargin: 56
                anchors.verticalCenter: parent.verticalCenter
                width: 8
                height: 8
                radius: 4
                readonly property int status: root.documentModel ? root.documentModel.networkStatus : 0
                color: {
                    switch (status) {
                        case 1: return root.numiYellow  // Fetching
                        case 2: return root.numiGreen   // Success
                        case 3: return root.numiRed     // Error
                        case 4: return "#f5a623"        // Partial (one source failed)
                        default: return "transparent"   // Idle
                    }
                }
                opacity: color === "transparent" ? 0 : 0.8
                
                Accessible.role: Accessible.Indicator
                Accessible.name: qsTr("Exchange rates")
                Accessible.description: Controls.ToolTip.text
                Accessible.ignored: status === 0
                Controls.ToolTip.visible: statusMouse.containsMouse && status !== 0
                Controls.ToolTip.text: {
                    switch (status) {
                        case 1: return qsTr("Updating rates...")
                        case 2: return qsTr("Rates up to date")
                        case 3: return qsTr("Rate update failed")
                        case 4: return qsTr("Partial rates — one source unavailable")
                        default: return ""
                    }
                }

                MouseArea {
                    id: statusMouse
                    anchors.fill: parent
                    hoverEnabled: true
                }

                Behavior on color { ColorAnimation { duration: 200 } }
                Behavior on opacity { NumberAnimation { duration: 200 } }
            }

            Row {
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                spacing: 4

                WindowButton {
                    objectName: "minimizeButton"
                    text: "–"
                    tip: qsTr("Minimize")
                    Accessible.description: qsTr("Hide the window")
                    color: root.numiMuted
                    hoverColor: root.controlHover
                    pressedColor: root.controlPressed
                    onClicked: root.hideWindow()
                }

                WindowButton {
                    objectName: "maximizeButton"
                    text: "□"
                    tip: root.visibility === Window.Maximized ? qsTr("Restore") : qsTr("Maximize")
                    color: root.numiMuted
                    hoverColor: root.controlHover
                    pressedColor: root.controlPressed
                    onClicked: root.visibility = root.visibility === Window.Maximized ? Window.Windowed : Window.Maximized
                }

                WindowButton {
                    objectName: "closeButton"
                    text: "×"
                    tip: qsTr("Close")
                    Accessible.description: qsTr("Hide the window; Numi-KDE keeps running in the tray")
                    color: root.numiMuted
                    hoverColor: "#5c2a2d"
                    pressedColor: "#743236"
                    onClicked: root.hideWindow()
                }
            }
        }

        DocumentPage {
            id: documentPage
            anchors.top: titleBar.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            documentModel: root.documentModel
            appWindow: root
            showResultsSeparator: root.showResultsSeparator
            onSettingsRequested: settingsDrawer.open()
        }

        ResizeHandle {
            edge: Qt.TopEdge
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            height: 7
            cursorShape: Qt.SizeVerCursor
        }

        ResizeHandle {
            edge: Qt.BottomEdge
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            height: 7
            cursorShape: Qt.SizeVerCursor
        }

        ResizeHandle {
            edge: Qt.LeftEdge
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            width: 7
            cursorShape: Qt.SizeHorCursor
        }

        ResizeHandle {
            edge: Qt.RightEdge
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.right: parent.right
            width: 7
            cursorShape: Qt.SizeHorCursor
        }

        ResizeHandle {
            edge: Qt.TopEdge | Qt.LeftEdge
            anchors.top: parent.top
            anchors.left: parent.left
            width: 14
            height: 14
            cursorShape: Qt.SizeFDiagCursor
        }

        ResizeHandle {
            edge: Qt.TopEdge | Qt.RightEdge
            anchors.top: parent.top
            anchors.right: parent.right
            width: 14
            height: 14
            cursorShape: Qt.SizeBDiagCursor
        }

        ResizeHandle {
            edge: Qt.BottomEdge | Qt.LeftEdge
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            width: 14
            height: 14
            cursorShape: Qt.SizeBDiagCursor
        }

        ResizeHandle {
            edge: Qt.BottomEdge | Qt.RightEdge
            anchors.bottom: parent.bottom
            anchors.right: parent.right
            width: 14
            height: 14
            cursorShape: Qt.SizeFDiagCursor
        }

        component WindowButton: Controls.Button {
            id: windowButton

            property color color: "#6b6d76"
            property color hoverColor: "#30333b"
            property color pressedColor: "#3a3d45"
            // Spoken name and tooltip; the glyph itself means nothing to Orca.
            property string tip

            width: 34
            height: 30
            padding: 0
            hoverEnabled: true
            Accessible.name: tip
            Controls.ToolTip.visible: hovered
            Controls.ToolTip.delay: 600
            Controls.ToolTip.text: tip

            contentItem: Text {
                text: windowButton.text
                color: windowButton.color
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                font.pixelSize: 18
                font.weight: Font.DemiBold
            }

            background: Rectangle {
                radius: 5
                color: windowButton.down ? windowButton.pressedColor : windowButton.hovered ? windowButton.hoverColor : "transparent"
            }
        }

        component ResizeHandle: MouseArea {
            id: resizeHandle

            required property int edge

            hoverEnabled: true
            acceptedButtons: Qt.LeftButton
            z: 10
            onPressed: {
                root.armPositionSave()
                root.startSystemResize(resizeHandle.edge)
            }
        }
    }

    SettingsWindow {
        id: settingsDrawer
        appWindow: root
        documentModel: root.documentModel
        shortcutManager: root.shortcutManager
        updateChecker: root.updateChecker
    }

    function toggleHistory() {
        if (historyDrawer.opened) {
            historyDrawer.close()
            return
        }
        if (root.documentModel) root.documentModel.saveSession()
        historyDrawer.open()
    }

    Shortcut {
        sequence: "Ctrl+H"
        context: Qt.WindowShortcut
        // While the modal drawer is open, window shortcuts outside it are blocked;
        // the drawer's own Ctrl+H closes it.
        enabled: !historyDrawer.opened
        onActivated: root.toggleHistory()
    }

    // "Opened document from … · Go back": switching documents is undoable.
    HistoryNotice {
        id: openedNotice
        z: 50
        anchors.top: parent.top
        anchors.topMargin: 48
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(parent.width - 32, 420)
    }

    Connections {
        target: root.documentModel
        function onDocumentOpened(id, previousId) {
            const model = root.documentModel
            const h = model.history
            const back = previousId
            openedNotice.show(qsTr("Opened “%1” from %2").arg(h.titleOf(id)).arg(h.dateText(h.modifiedOf(id))),
                              qsTr("Go back"),
                              () => back !== "" ? model.openDocument(back) : model.newDocument())
        }
    }

    Controls.Drawer {
        id: historyDrawer
        objectName: "historyDrawer"
        width: Math.min(300, root.width - 40)
        height: root.height
        edge: Qt.LeftEdge
        z: 100
        modal: true
        // No edge swipe (dragMargin 0): the drawer opens only by the button or Ctrl+H.
        // It stays interactive, because a non-interactive Drawer ignores presses
        // outside it and a click on the workspace would not close it (0.1.92).
        interactive: true
        dragMargin: 0
        background: Rectangle {
            color: root.numiPanel
            border.color: root.numiBorder
            border.width: 1
        }

        onOpened: historyPane.activate()
        onClosed: documentPage.focusEditor()

        Shortcut {
            sequence: "Ctrl+H"
            context: Qt.WindowShortcut
            enabled: historyDrawer.opened
            onActivated: historyDrawer.close()
        }

        HistoryPane {
            id: historyPane
            anchors.fill: parent
            anchors.margins: 10
            documentModel: root.documentModel
            onDocumentOpened: historyDrawer.close()
        }
    }

}
