import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts

// Inline message with one action ("Undo", "Go back") that hides itself after
// a few seconds — the Kirigami InlineMessage pattern, drawn with plain QQC2 so
// it matches the window's own dark palette.
Rectangle {
    id: notice

    property string text: ""
    property string actionText: ""
    property var _action: null
    property int timeout: 8000

    function pal(name, fallback) {
        const w = Window.window
        return (w && w[name] !== undefined) ? w[name] : fallback
    }

    function show(message, actionLabel, action) {
        notice.text = message
        notice.actionText = actionLabel || ""
        notice._action = action || null
        notice.visible = true
        hideTimer.restart()
    }

    function dismiss() {
        hideTimer.stop()
        notice.visible = false
        notice._action = null
    }

    visible: false
    implicitHeight: row.implicitHeight + 12
    radius: 5
    color: pal("numiNotice", "#2f3a48")
    border.color: pal("numiBlue", "#6fc4e8")
    border.width: 1

    Accessible.role: Accessible.AlertMessage
    Accessible.name: notice.text

    Timer {
        id: hideTimer
        interval: notice.timeout
        onTriggered: notice.dismiss()
    }

    HoverHandler {
        // Keep the message while the pointer is on it.
        onHoveredChanged: hovered ? hideTimer.stop() : hideTimer.restart()
    }

    RowLayout {
        id: row
        anchors.fill: parent
        anchors.leftMargin: 10
        anchors.rightMargin: 4
        spacing: 4

        Controls.Label {
            Layout.fillWidth: true
            text: notice.text
            color: notice.pal("numiText", "#f0f0f3")
            wrapMode: Text.WordWrap
            maximumLineCount: 2
            elide: Text.ElideRight
            font.pixelSize: 12
        }

        Controls.ToolButton {
            id: actionButton
            visible: notice.actionText !== ""
            text: notice.actionText
            font.pixelSize: 12
            Accessible.name: notice.actionText
            onClicked: {
                const action = notice._action
                notice.dismiss()
                if (action) action()
            }
            contentItem: Text {
                text: actionButton.text
                font: actionButton.font
                color: notice.pal("numiBlue", "#6fc4e8")
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
        }

        Controls.ToolButton {
            icon.name: "dialog-close"
            icon.color: notice.pal("numiMuted", "#6b6d76")
            text: qsTr("Dismiss")
            Accessible.name: text
            display: Controls.AbstractButton.IconOnly
            Controls.ToolTip.visible: hovered
            Controls.ToolTip.text: text
            Controls.ToolTip.delay: 600
            onClicked: notice.dismiss()
        }
    }
}
