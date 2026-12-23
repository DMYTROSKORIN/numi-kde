pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts

Item {
    id: page

    // DocumentModel and the main window (palette, font size, result width),
    // passed explicitly by Main.qml.
    required property var documentModel
    required property var appWindow
    signal settingsRequested()

    property string sourceText: ""
    property bool showResultsSeparator: true
    property bool _showHelp: false
    readonly property int editorMinimumWidth: 230
    readonly property int baseResultMinimumWidth: 96
    readonly property int resultMaximumWidth: 720
    readonly property int pageHorizontalMargins: 74
    readonly property int contentSpacing: 16
    readonly property int separatorWidth: showResultsSeparator ? 8 : 0
    readonly property int measuredResultWidth: Math.ceil(Math.max(resultMetrics.implicitWidth, totalMeasure.implicitWidth) + 10)
    readonly property int minimumResultWidth: Math.max(baseResultMinimumWidth, measuredResultWidth)
    readonly property int effectiveResultWidth: Math.max(minimumResultWidth, Math.min(resultMaximumWidth, appWindow ? appWindow.resultWidth : 124))

    Component.onCompleted: documentModel.source = sourceText

    onMinimumResultWidthChanged: enforceWindowMinimum()
    onShowResultsSeparatorChanged: enforceWindowMinimum()

    function focusEditor() {
        editor.textEdit.forceActiveFocus()
    }

    function enforceWindowMinimum() {
        const win = page.appWindow
        if (!win) return
        let needed = page.pageHorizontalMargins
                   + page.editorMinimumWidth
                   + page.contentSpacing
                   + page.separatorWidth
                   + page.minimumResultWidth
        win.minimumWidth = Math.max(420, needed)
        if (win.width < win.minimumWidth) {
            win.width = win.minimumWidth
        }
    }

    function totalLabelText() {
        const model = page.documentModel
        if (!model || !model.hasTotal) return ""
        let places = model.decimalPlaces
        let amount = model.total.toLocaleString(Qt.locale(), 'f', places)
        let unit = model.totalUnit
        // Currencies lead like the result rows ("EUR 136"), units follow ("5.3 km").
        if (unit === "") return "Total: " + amount
        if (/^[A-Z]{3,5}$/.test(unit)) return "Total: " + unit + " " + amount
        return "Total: " + amount + " " + unit
    }

    Column {
        id: resultMetrics
        x: -10000
        y: -10000
        opacity: 0
        enabled: false

        Repeater {
            model: page.documentModel
            delegate: Text {
                required property bool ok
                required property string result
                text: ok ? result : "Error"
                font.family: "Menlo, Monaco, Consolas, monospace"
                font.pixelSize: page.appWindow ? page.appWindow.fontSize : 16
            }
        }

        Text {
            id: totalMeasure
            text: page.totalLabelText()
            font.family: "Menlo, Monaco, Consolas, monospace"
            font.pixelSize: page.appWindow ? page.appWindow.fontSize - 2 : 14
        }
    }

    Shortcut {
        sequence: "Ctrl+N"
        context: Qt.ApplicationShortcut
        onActivated: {
            page.documentModel.newDocument()   // saves the open document first
            page.sourceText = ""
        }
    }

    Connections {
        target: page.documentModel

        function onSourceChanged() {
            if (page.sourceText !== page.documentModel.source) {
                page.sourceText = page.documentModel.source
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: 38
        anchors.rightMargin: 36
        anchors.topMargin: 8
        anchors.bottomMargin: 8
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 16

            EditorPane {
                id: editor

                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.preferredWidth: 258
                Layout.minimumWidth: page.editorMinimumWidth
                documentModel: page.documentModel
                appWindow: page.appWindow
                paletteWindow: page.appWindow.numiWindow
                textColor: page.appWindow.numiText
                accentYellow: page.appWindow.numiYellow
                accentBlue: page.appWindow.numiBlue
                mutedColor: page.appWindow.numiMuted
                highlightModel: page.documentModel
                placeholderText: ""
                monoSize: page.appWindow ? page.appWindow.fontSize : 16
                text: page.sourceText
                onTextChanged: {
                    page.sourceText = text
                    page.documentModel.source = text
                }

                Rectangle {
                    anchors.fill: parent
                    z: 30
                    visible: page._showHelp
                    color: page.appWindow ? page.appWindow.numiWindow : "#22242a"

                    Controls.ScrollView {
                        anchors.fill: parent
                        anchors.margins: 8
                        Controls.ScrollBar.horizontal.policy: Controls.ScrollBar.AlwaysOff
                        clip: true

                        Column {
                            width: parent.width
                            spacing: 7

                            Repeater {
                                model: [
                                    { label: "Math",      text: "2 + 2    3^2    sqrt(16)    sin(pi/2)    abs(-5)" },
                                    { label: "Variables", text: "price = 1200    tax = price * 0.2    price + tax" },
                                    { label: "Units",     text: "10 m to ft    1 hour in min    50 kg to lbs    100 C to F    0 C to K" },
                                    { label: "Area",      text: "10 m^2 to ft^2    5 ha to acre    1 km^2 to m^2" },
                                    { label: "Data",      text: "1 GB to MB    5 GiB to MiB    100 Mb to Gb" },
                                    { label: "Speed",     text: "60 km/h to mph    30 m/s to km/h" },
                                    { label: "Money",     text: "500 EUR - 100 USD    1 BTC to UAH    400 USD to ETH" },
                                    { label: "Temp",      text: "100 C to F    212 F to C    100 C to K    373 K to C" },
                                    { label: "Dates",     text: "today + 2 weeks    now + 2 days    tomorrow + 5 days    today - 01.01.2000    01.01.2000 + 25 years" },
                                    { label: "Time",      text: "time    now    time + 60 min    time - 2 h" },
                                    { label: "Percent",   text: "20% of 500    10% from 200    500 + 20%" },
                                    { label: "Keys",      text: "Tab — autocomplete    Ctrl+N — new document    Ctrl+H — history    Click result — copy" }
                                ]

                                delegate: Row {
                                    id: helpRow
                                    required property var modelData
                                    width: parent.width
                                    spacing: 12

                                    Text {
                                        width: Math.max(80, editor.monoSize * 5.5)
                                        text: helpRow.modelData.label
                                        color: page.appWindow ? page.appWindow.numiBlue : "#6fc4e8"
                                        font.family: editor.monoFont
                                        font.pixelSize: editor.monoSize - 1
                                        font.weight: Font.DemiBold
                                    }

                                    Text {
                                        width: parent.width - x
                                        text: page.documentModel ? page.documentModel.highlightExample(helpRow.modelData.text)
                                                                 : helpRow.modelData.text
                                        textFormat: Text.RichText
                                        color: page.appWindow ? page.appWindow.numiText : "#f0f0f3"
                                        wrapMode: Text.WordWrap
                                        lineHeight: 1.1
                                        font.family: editor.monoFont
                                        font.pixelSize: editor.monoSize - 1
                                    }
                                }
                            }
                        }
                    }
                }
            }

            Item {
                id: splitterContainer
                Layout.preferredWidth: page.showResultsSeparator ? 8 : 0
                Layout.fillHeight: true
                visible: page.showResultsSeparator

                Rectangle {
                    id: separatorLine
                    x: Math.floor((parent.width - width) / 2)
                    anchors.verticalCenter: parent.verticalCenter
                    width: 1
                    height: parent.height - 24
                    color: splitterMouse.pressed ? page.appWindow.numiBlue : (splitterMouse.containsMouse ? "#343742" : "#2a2c34")
                    opacity: 1.0
                    antialiasing: false
                }

                MouseArea {
                    id: splitterMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.SizeHorCursor

                    property real startPageX: 0
                    property real startWidth: 0

                    onPressed: (mouse) => {
                        startPageX = splitterContainer.mapToItem(page, mouse.x, mouse.y).x
                        startWidth = page.effectiveResultWidth
                    }

                    onPositionChanged: (mouse) => {
                        if (pressed) {
                            let currentPageX = splitterContainer.mapToItem(page, mouse.x, mouse.y).x
                            let delta = currentPageX - startPageX
                            let newWidth = Math.max(page.minimumResultWidth,
                                                    Math.min(page.resultMaximumWidth,
                                                             Math.round(startWidth - delta)))
                            if (page.appWindow.resultWidth !== newWidth) {
                                page.appWindow.resultWidth = newWidth
                            }
                        }
                    }
                }
            }

            ResultsPane {
                id: resultsPane
                Layout.preferredWidth: page.effectiveResultWidth
                Layout.fillWidth: false
                Layout.minimumWidth: page.minimumResultWidth
                Layout.maximumWidth: Math.max(page.minimumResultWidth, page.resultMaximumWidth)
                Layout.fillHeight: true
                resultColor: page.appWindow.numiGreen
                mutedColor: page.appWindow.numiMuted
                lineH: editor.lineH
                monoSize: page.appWindow ? page.appWindow.fontSize : 16
                lines: page.documentModel
                syncFlickable: editor.flickable
                onCopyRequested: (row) => page.documentModel.copyResult(row)
            }
        }

        // Total row — shown only for compatible numeric result rows.
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: 26
            visible: page.documentModel ? page.documentModel.hasTotal : false

            Rectangle {
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                height: 1
                color: "#2a2c34"
            }

            Text {
                id: totalText
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                width: resultsPane.width
                text: page.totalLabelText()
                color: totalMouse.containsMouse ? (page.appWindow ? page.appWindow.numiYellow : "#ffd35a")
                                                : (page.appWindow ? page.appWindow.numiMuted : "#6b6d76")
                font.family: "Menlo, Monaco, Consolas, monospace"
                font.pixelSize: page.appWindow ? page.appWindow.fontSize - 2 : 14
                horizontalAlignment: Text.AlignRight
                elide: Text.ElideRight

                Accessible.role: Accessible.Button
                Accessible.name: text
                Accessible.description: qsTr("Click to copy the total")
                Accessible.onPressAction: totalText.copyTotal()

                function copyTotal() {
                    const model = page.documentModel
                    if (model) {
                        let places = model.decimalPlaces
                        model.copyText(model.total.toLocaleString(Qt.locale(), 'f', places))
                    }
                }

                MouseArea {
                    id: totalMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: totalText.copyTotal()
                }
            }
        }
    }

    Controls.Button {
        id: settingsButton
        objectName: "settingsButton"

        anchors.left: parent.left
        anchors.leftMargin: 10
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 7
        width: 30
        height: 30
        padding: 0
        text: "⚙"
        hoverEnabled: true
        Accessible.name: qsTr("Settings")
        Controls.ToolTip.visible: hovered
        Controls.ToolTip.delay: 600
        Controls.ToolTip.text: qsTr("Settings")

        onClicked: page.settingsRequested()

        contentItem: Text {
            text: settingsButton.text
            color: page.appWindow.numiMuted
            opacity: 0.75
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            font.pixelSize: 20
        }

        background: Rectangle {
            radius: 5
            color: settingsButton.down ? page.appWindow.controlPressed : settingsButton.hovered ? page.appWindow.controlHover : "transparent"
        }
    }

    Controls.Button {
        id: helpButton
        objectName: "helpButton"

        anchors.left: settingsButton.right
        anchors.leftMargin: 4
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 9
        width: 26
        height: 26
        padding: 0
        text: "?"
        hoverEnabled: true
        Accessible.name: qsTr("Help")
        Accessible.description: page._showHelp ? qsTr("Hide the examples") : qsTr("Show examples of what you can type")
        Controls.ToolTip.visible: hovered
        Controls.ToolTip.delay: 600
        Controls.ToolTip.text: qsTr("Help")

        onClicked: page._showHelp = !page._showHelp

        contentItem: Text {
            text: helpButton.text
            color: page._showHelp ? (page.appWindow ? page.appWindow.numiBlue : "#6fc4e8")
                                  : (page.appWindow ? page.appWindow.numiMuted : "#6b6d76")
            opacity: 0.85
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            font.pixelSize: 15
            font.weight: Font.DemiBold
        }

        background: Rectangle {
            radius: 5
            color: helpButton.down ? page.appWindow.controlPressed : helpButton.hovered ? page.appWindow.controlHover : "transparent"
        }
    }
}
