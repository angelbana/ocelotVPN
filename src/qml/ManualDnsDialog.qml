import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

Popup {
    id: root
    required property var backend
    readonly property var model: backend.manualDns
    property bool copied: false

    anchors.centerIn: Overlay.overlay
    width: Math.min(Math.round(530 * Theme.scale), parent ? parent.width - 24 : Math.round(530 * Theme.scale))
    height: Math.min(Math.round(520 * Theme.scale), parent ? parent.height - 24 : Math.round(520 * Theme.scale))
    padding: Theme.padding
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    onOpened: {
        editor.text = model.saved;
        copied = false;
        editor.forceActiveFocus();
    }
    onClosed: model.reset()
    Connections {
        target: root.model
        function onChanged() {
            if (!root.model.ready && root.opened)
                root.close();
        }
    }

    Overlay.modal: Rectangle { color: Theme.scrim }
    background: Rectangle {
        radius: Theme.radiusLarge
        color: Theme.raised
        border.width: 1
        border.color: Theme.line
    }

    contentItem: ColumnLayout {
        spacing: 9

        component Note: Text {
            Layout.fillWidth: true
            color: Theme.muted
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fontSmall
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
        }

        Note {
            text: qsTr("Manual addresses")
            color: Theme.ink
            font.pixelSize: Theme.fontLarge
            font.weight: Font.DemiBold
        }
        Note {
            text: qsTr("One domain and IPv4 per line, up to 16. Paste a list or edit it here. Remove a line and save to delete it.")
        }
        Note {
            text: root.backend.dnsCacheEnabled
                ? qsTr("These overrides apply only while this VPN is connected.")
                : qsTr("The cache is off. Enable it in Settings to apply saved addresses.")
            color: root.backend.dnsCacheEnabled ? Theme.muted : Theme.danger
        }

        ScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 40
            Layout.preferredHeight: 125 * Theme.scale
            clip: true
            ScrollBar.vertical: AppScrollBar {}
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

            TextArea {
                id: editor
                placeholderText: "portal.corp.example 10.0.0.10\nvm.corp.example 10.0.0.10"
                Accessible.name: qsTr("Domain and IPv4 address")
                textFormat: TextEdit.PlainText
                selectByMouse: true
                wrapMode: TextArea.WrapAnywhere
                color: Theme.ink
                placeholderTextColor: Theme.faint
                font.family: Theme.monoFamily
                font.pixelSize: Theme.fontSmall
                onTextChanged: {
                    root.copied = false;
                    root.model.reset();
                }
                background: Rectangle {
                    radius: Theme.radius
                    color: Theme.surface
                    border.width: editor.activeFocus ? 2 : 1
                    border.color: editor.activeFocus ? Theme.accent : Theme.lineStrong
                }
            }
        }

        Note {
            text: qsTr("Verify checks the VPN route and the HTTPS certificate for each name without DNS. Share only with trusted colleagues.")
        }
        Flow {
            Layout.fillWidth: true
            spacing: 6
            AppButton {
                text: root.model.checking ? qsTr("Checking…") : qsTr("Verify")
                compact: true
                enabled: !root.model.checking && editor.text.trim() !== ""
                onClicked: {
                    root.copied = false;
                    root.model.check(editor.text);
                }
            }
            AppButton {
                text: root.copied ? qsTr("Copied") : qsTr("Copy verified")
                compact: true
                enabled: root.model.verified !== ""
                onClicked: {
                    root.backend.copyToClipboard(root.model.verified);
                    root.copied = true;
                }
            }
        }

        ScrollView {
            id: results
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 25
            Layout.preferredHeight: 80 * Theme.scale
            contentWidth: availableWidth
            clip: true
            ScrollBar.vertical: AppScrollBar {}
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            Text {
                width: results.availableWidth
                text: root.model.result
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: Theme.ink
                font.family: Theme.fontFamily
                font.pixelSize: Theme.fontSmall
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            AppButton {
                text: qsTr("Close")
                compact: true
                kind: "flat"
                onClicked: root.close()
            }
            AppButton {
                text: editor.text.trim() === "" ? qsTr("Remove all") : qsTr("Save")
                kind: editor.text.trim() === "" ? "danger" : "primary"
                compact: true
                enabled: !root.model.checking && editor.text !== root.model.saved
                onClicked: {
                    if (root.model.save(editor.text))
                        editor.focus = false;
                }
            }
        }
    }
}
