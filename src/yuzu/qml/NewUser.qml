// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Layouts

Rectangle {
    id: root

    readonly property bool canAccept: newUser.canAccept

    implicitWidth: Math.max(420, content.implicitWidth + 24)
    implicitHeight: content.implicitHeight + 24
    color: theme.window
    focus: true

    Keys.onEscapePressed: dialog.reject()
    Keys.onReturnPressed: okButton.clicked()
    Keys.onEnterPressed: okButton.clicked()

    component VerifiedMark: Image {
        id: mark

        property bool good
        property string tip

        Layout.preferredWidth: 16
        Layout.preferredHeight: 16
        sourceSize.width: 16
        sourceSize.height: 16
        source: "image://themeicon/" + (good ? "checked" : "failed")

        HoverHandler {
            id: markHover
        }

        SettingsToolTip {
            host: root
            anchorItem: mark
            active: markHover.hovered
            text: mark.tip
        }
    }

    ColumnLayout {
        id: content

        anchors.fill: parent
        anchors.margins: 12
        spacing: 10

        RowLayout {
            visible: newUser.cloudAvailable && !newUser.editing
            Layout.fillWidth: true
            spacing: 6

            SettingsButton {
                objectName: "localModeButton"
                text: qsTr("Local profile")
                highlighted: !newUser.cloudMode
                onClicked: newUser.cloudMode = false
            }

            SettingsButton {
                objectName: "cloudModeButton"
                text: qsTr("Cloud shared profile")
                highlighted: newUser.cloudMode
                onClicked: newUser.cloudMode = true
            }

            Item {
                Layout.fillWidth: true
            }
        }

        ColumnLayout {
            visible: newUser.cloudMode
            Layout.fillWidth: true
            spacing: 6

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                Text {
                    Layout.fillWidth: true
                    text: newUser.cloudLocation.length > 0
                          ? newUser.cloudLocation
                          : qsTr("No cloud location chosen")
                    color: theme.text
                    font.pixelSize: theme.fontSize
                    elide: Text.ElideMiddle
                }

                SettingsButton {
                    objectName: "cloudLocationButton"
                    text: qsTr("Choose location…")
                    onClicked: newUser.configureCloudLocation()
                }
            }

            Text {
                objectName: "cloudStatusLabel"
                Layout.fillWidth: true
                visible: text.length > 0
                text: newUser.cloudStatus
                color: theme.text
                font.pixelSize: theme.fontSize - 1
                font.italic: true
                wrapMode: Text.WordWrap
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: 4
            columnSpacing: 8
            rowSpacing: 6

            Text {
                text: qsTr("Username")
                color: theme.text
                font.pixelSize: theme.fontSize
            }

            SettingsTextField {
                id: usernameField
                objectName: "usernameField"
                Layout.fillWidth: true
                Layout.columnSpan: 2
                text: newUser.username
                readOnly: newUser.usernameLocked
                maximumLength: 20
                focus: true
                onTextEdited: newUser.username = text
            }

            VerifiedMark {
                objectName: "usernameVerified"
                visible: !newUser.cloudMode
                good: newUser.usernameValid
                tip: newUser.usernameToolTip
            }

            Text {
                text: qsTr("UUID")
                color: theme.text
                font.pixelSize: theme.fontSize
            }

            SettingsTextField {
                objectName: "uuidField"
                Layout.fillWidth: true
                text: newUser.uuid
                readOnly: newUser.editing || newUser.cloudMode
                maximumLength: 32
                font.family: "monospace"
                validator: RegularExpressionValidator {
                    regularExpression: /[0-9a-fA-F]{0,32}/
                }
                onTextEdited: newUser.uuid = text
            }

            SettingsButton {
                objectName: "generateButton"
                text: qsTr("Generate")
                enabled: !newUser.editing && !newUser.cloudMode
                onClicked: newUser.generateUUID()
            }

            VerifiedMark {
                objectName: "uuidVerified"
                visible: !newUser.cloudMode
                good: newUser.uuidValid
                tip: newUser.uuidToolTip
            }

            Item {
                Layout.preferredWidth: 1
            }

            Text {
                objectName: "uuidHint"
                Layout.columnSpan: 3
                Layout.fillWidth: true
                text: newUser.uuidHint
                color: theme.text
                font.pixelSize: theme.fontSize - 1
                font.italic: true
                wrapMode: Text.WordWrap
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            Image {
                objectName: "avatarImage"
                Layout.preferredWidth: 64
                Layout.preferredHeight: 64
                cache: false
                source: newUser.imageSource
            }

            SettingsButton {
                objectName: "selectImageButton"
                text: qsTr("Set Image")
                enabled: newUser.imageControlsEnabled
                onClicked: newUser.selectImage()
            }

            SettingsButton {
                objectName: "setAvatarButton"
                text: qsTr("Change Avatar")
                enabled: newUser.imageControlsEnabled
                onClicked: newUser.setAvatar()
            }

            SettingsButton {
                objectName: "revertImageButton"
                implicitWidth: 30
                text: "\u2715"
                visible: !newUser.isDefaultAvatar && newUser.imageControlsEnabled
                onClicked: newUser.revertImage()
            }

            Item {
                Layout.fillWidth: true
            }
        }

        Item {
            Layout.fillHeight: true
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            Item {
                Layout.fillWidth: true
            }

            SettingsButton {
                id: okButton
                objectName: "okButton"
                text: qsTr("OK")
                highlighted: true
                enabled: root.canAccept
                onClicked: {
                    if (root.canAccept) {
                        dialog.accept();
                    }
                }
            }

            SettingsButton {
                objectName: "cancelButton"
                text: qsTr("Cancel")
                onClicked: dialog.reject()
            }
        }
    }
}
