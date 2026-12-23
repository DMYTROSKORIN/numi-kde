import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import org.kde.kquickcontrols as KQuickControls

Item {
    id: root

    // Screen readers (Orca): every control carries an accessible name; the
    // spin boxes and fields get the text of the label next to them.
    Accessible.role: Accessible.Pane
    Accessible.name: qsTr("Numi-KDE settings")

    property var appWindow: null
    // C++ objects passed explicitly (null in the accessibility test).
    required property var documentModel
    required property var shortcutManager
    required property var updateChecker

    // Propagate layout's natural size so SettingsWindow can size itself to content
    implicitWidth:  col.implicitWidth
    implicitHeight: col.implicitHeight

    ColumnLayout {
        id: col
        anchors.fill: parent
        spacing: 4

        // ── Toggles ──────────────────────────────────────────────────
        Controls.CheckBox {
            text: qsTr("Always on top")
            checked: root.appWindow ? root.appWindow.alwaysOnTop : true
            onToggled: if (root.appWindow) root.appWindow.alwaysOnTop = checked
        }
        Controls.CheckBox {
            text: qsTr("Launch at login")
            checked: root.documentModel ? root.documentModel.autostart : false
            onToggled: if (root.documentModel) root.documentModel.autostart = checked
        }
        Controls.CheckBox {
            text: qsTr("Show result separator")
            checked: root.appWindow ? root.appWindow.showResultsSeparator : true
            onToggled: if (root.appWindow) root.appWindow.showResultsSeparator = checked
        }

        Controls.CheckBox {
            text: qsTr("Esc hides the window")
            checked: root.appWindow ? root.appWindow.escHidesWindow : true
            onToggled: if (root.appWindow) root.appWindow.escHidesWindow = checked
        }

        Controls.CheckBox {
            text: qsTr("Install updates automatically")
            checked: root.updateChecker ? root.updateChecker.autoInstallUpdates : true
            onToggled: if (root.updateChecker) root.updateChecker.setAutoInstallUpdates(checked)
        }

        Controls.MenuSeparator { Layout.fillWidth: true }

        // ── Numeric settings ─────────────────────────────────────────
        RowLayout {
            Layout.fillWidth: true
            Controls.Label { id: fontSizeLabel; text: qsTr("Font size"); Layout.fillWidth: true }
            Controls.SpinBox {
                Accessible.name: fontSizeLabel.text
                from: 11; to: 24
                value: root.appWindow ? root.appWindow.fontSize : 16
                onValueModified: if (root.appWindow) root.appWindow.fontSize = value
            }
        }
        RowLayout {
            Layout.fillWidth: true
            Controls.Label { id: resultWidthLabel; text: qsTr("Result width"); Layout.fillWidth: true }
            Controls.SpinBox {
                Accessible.name: resultWidthLabel.text
                Accessible.description: qsTr("Width of the result column in pixels")
                from: 80; to: 720
                stepSize: 4
                value: root.appWindow ? root.appWindow.resultWidth : 124
                onValueModified: if (root.appWindow) root.appWindow.resultWidth = value
            }
        }
        RowLayout {
            Layout.fillWidth: true
            Controls.Label { id: decimalsLabel; text: qsTr("Decimal places"); Layout.fillWidth: true }
            Controls.SpinBox {
                Accessible.name: decimalsLabel.text
                from: 0; to: 10
                value: root.appWindow ? root.appWindow.decimalPlaces : 3
                onValueModified: if (root.appWindow) root.appWindow.decimalPlaces = value
            }
        }

        Controls.MenuSeparator { Layout.fillWidth: true }

        // ── Default currency ─────────────────────────────────────────
        RowLayout {
            Layout.fillWidth: true
            Controls.Label { id: currencyLabel; text: qsTr("Default currency"); Layout.fillWidth: true }
            Controls.TextField {
                Accessible.name: currencyLabel.text
                Accessible.description: qsTr("Three-letter currency code used when currencies are mixed, for example USD")
                implicitWidth: 72
                text: root.documentModel ? root.documentModel.defaultCurrency : "USD"
                maximumLength: 5
                validator: RegularExpressionValidator { regularExpression: /[A-Za-z]{0,5}/ }
                placeholderText: "USD"
                onEditingFinished: {
                    if (root.documentModel)
                        root.documentModel.defaultCurrency = text.toUpperCase()
                    text = root.documentModel ? root.documentModel.defaultCurrency : "USD"
                }
            }
        }

        Controls.MenuSeparator { Layout.fillWidth: true }

        // ── Global hotkey ─────────────────────────────────────────────
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 6

            Controls.Label { id: hotkeyLabel; text: qsTr("Global hotkey") }

            // Standard KDE recorder: accepts any sequence and asks about
            // conflicts with other global shortcuts before applying.
            KQuickControls.KeySequenceItem {
                id: hotkeyItem
                Layout.fillWidth: true
                showClearButton: false
                Accessible.name: hotkeyLabel.text
                Accessible.description: qsTr("Shortcut that shows or hides Numi-KDE from anywhere; also editable in System Settings, Shortcuts")
                keySequence: root.shortcutManager ? root.shortcutManager.sequence : "Ctrl+Alt+1"
                onKeySequenceModified: {
                    if (root.shortcutManager)
                        root.shortcutManager.applyKeySequence(keySequence)
                }
            }

            Controls.Label {
                Layout.fillWidth: true
                visible: root.shortcutManager && root.shortcutManager.status.length > 0
                text: root.shortcutManager ? root.shortcutManager.status : ""
                // Announced when it appears ("Shortcut saved", "Shortcut is already used").
                Accessible.role: Accessible.AlertMessage
                Accessible.name: text
                color: text === "Shortcut saved" ? "#4CAF50" : "#f44336"
                font.bold: true
            }
        }

        Controls.MenuSeparator { Layout.fillWidth: true }

        Controls.Label {
            Layout.fillWidth: true
            Layout.bottomMargin: 4
            text: "Numi-KDE v" + (root.documentModel ? root.documentModel.version : "unknown")
            opacity: 0.6
            font.italic: true
            horizontalAlignment: Text.AlignHCenter

            readonly property string projectUrl: "https://github.com/DMYTROSKORIN/numi-kde"
            Accessible.role: Accessible.Link
            Accessible.name: text
            Accessible.description: qsTr("Opens the project page in the browser")
            Accessible.onPressAction: Qt.openUrlExternally(projectUrl)

            HoverHandler { id: aboutHover; cursorShape: Qt.PointingHandCursor }
            TapHandler {
                onTapped: Qt.openUrlExternally(parent.projectUrl)
            }
        }
    }
}
