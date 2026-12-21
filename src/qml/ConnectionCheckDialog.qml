import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

Popup {
    id: root

    required property var backend
    property bool copied: false
    property bool invalid: false
    property bool showDetails: false

    function run() {
        root.copied = false;
        root.showDetails = false;
        root.invalid = !root.backend.checkConnection(site.text);
    }

    function showCheck() {
        site.text = root.backend.defaultCheckSite();
        root.open();
        root.run();
    }

    anchors.centerIn: Overlay.overlay
    width: Math.min(Math.round(490 * Theme.scale), parent ? parent.width - 24 : Math.round(490 * Theme.scale))
    height: Math.min(Math.round(540 * Theme.scale), parent ? parent.height - 24 : Math.round(540 * Theme.scale))
    padding: Theme.padding
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    onClosed: root.backend.cancelConnectionCheck()

    Overlay.modal: Rectangle { color: Theme.scrim }

    background: Rectangle {
        radius: Theme.radiusLarge
        color: Theme.raised
        border.width: 1
        border.color: Theme.line
    }

    contentItem: ColumnLayout {
        spacing: 10

        Text {
            Layout.fillWidth: true
            text: qsTr("Connection check")
            color: Theme.ink
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fontLarge
            font.weight: Font.DemiBold
            wrapMode: Text.WordWrap
        }

        RowLayout {
            Layout.fillWidth: true

            AppField {
                id: site
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                placeholderText: qsTr("Site to check (optional)")
                Accessible.name: placeholderText
                readOnly: root.backend.checkingConnection
                onTextEdited: {
                    root.backend.cancelConnectionCheck();
                    root.invalid = false;
                    root.copied = false;
                }
                onAccepted: if (!root.backend.checkingConnection) root.run()
            }

            AppButton {
                compact: true
                text: qsTr("Check")
                enabled: !root.backend.checkingConnection
                onClicked: root.run()
            }
        }

        Text {
            Layout.fillWidth: true
            visible: root.invalid
            text: qsTr("Check the gateway and the site address.")
            color: Theme.danger
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fontCaption
            wrapMode: Text.WordWrap
        }

        ScrollView {
            id: results
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 0
            Layout.preferredHeight: report.implicitHeight
            contentWidth: availableWidth
            clip: true
            ScrollBar.vertical: AppScrollBar {}
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

            Text {
                id: report
                width: results.availableWidth
                text: root.invalid ? "" : (root.showDetails ? root.backend.connectionDetails + "\n\n" : "")
                    + root.backend.connectionReport
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: Theme.ink
                font.family: Theme.fontFamily
                font.pixelSize: Theme.fontNormal
                lineHeight: 1.2
            }
        }

        Text {
            Layout.fillWidth: true
            text: qsTr("Details contain private addresses. The copied report omits them.")
            color: Theme.muted
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fontCaption
            wrapMode: Text.WordWrap
        }

        Flow {
            Layout.fillWidth: true
            spacing: 8
            layoutDirection: Qt.RightToLeft

            AppButton {
                text: qsTr("Close")
                compact: true
                onClicked: root.close()
            }

            AppButton {
                compact: true
                text: root.showDetails ? qsTr("Hide IPs") : qsTr("Show IPs")
                enabled: !root.invalid && root.backend.connectionDetails !== ""
                onClicked: {
                    root.showDetails = !root.showDetails;
                    results.contentItem.contentY = 0;
                }
            }

            AppButton {
                kind: "flat"
                compact: true
                text: root.copied ? qsTr("Copied") : qsTr("Copy report")
                enabled: !root.invalid && !root.backend.checkingConnection && root.backend.connectionReport !== ""
                onClicked: {
                    root.backend.copyToClipboard(root.backend.connectionReport);
                    root.copied = true;
                }
            }
        }
    }
}
