// Copyright (c) 2014-2024, The Monero Project
//
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without modification, are
// permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice, this list of
//    conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice, this list
//    of conditions and the following disclaimer in the documentation and/or other
//    materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its contributors may be
//    used to endorse or promote products derived from this software without specific
//    prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY
// EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
// THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
// STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
// THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import "." as MoneroComponents

FocusScope {
    id: root
    visible: false
    focus: visible

    function focusPassword() {
        if (root.visible && root.enabled)
            passwordInput1.input.forceActiveFocus(Qt.OtherFocusReason);
    }

    // At startup the dialog may open before the native window becomes active.
    // Reapply focus after activation, but preserve navigation inside the dialog.
    Connections {
        target: appWindow
        function onActiveChanged() {
            if (appWindow.active && root.visible && !root.activeFocus)
                Qt.callLater(root.focusPassword);
        }
    }

    property alias password: passwordInput1.text
    property alias acceptButton: okButton
    property string walletName
    property var okButtonText
    property string okButtonIcon
    property string errorText
    property bool passwordDialogMode
    property bool passphraseDialogMode
    property bool newPasswordDialogMode
    property bool backgroundSyncing

    // same signals as Dialog has
    signal accepted()
    signal acceptedNewPassword()
    signal acceptedPassphrase()
    signal rejected()
    signal rejectedNewPassword()
    signal rejectedPassphrase()
    signal closeCallback()

    function _openInit(walletName, errorText) {
        capsLockTextLabel.visible = oshelper.isCapsLock();
        passwordInput1.reset();
        passwordInput2.reset();
        root.walletName = walletName ? walletName : ""
        errorTextLabel.text = errorText ? errorText : "";
        leftPanel.enabled = false
        middlePanel.enabled = false
        wizard.enabled = false
        titleBar.state = "essentials"
        root.visible = true;
        appWindow.hideBalanceForced = true;
        appWindow.updateBalance();
        Qt.callLater(root.focusPassword)
    }

    function open(walletName, errorText, okButtonText, okButtonIcon, backgroundSyncOn) {
        passwordDialogMode = true;
        passphraseDialogMode = false;
        newPasswordDialogMode = false;
        backgroundSyncing = backgroundSyncOn || false;
        root.okButtonText = okButtonText;
        root.okButtonIcon = okButtonIcon ? okButtonIcon : "";
        _openInit(walletName, errorText);
    }

    function openPassphraseDialog() {
        passwordDialogMode = false;
        passphraseDialogMode = true;
        newPasswordDialogMode = false;
        backgroundSyncing = false;
        _openInit("", "");
    }

    function openNewPasswordDialog() {
        passwordDialogMode = false;
        passphraseDialogMode = false;
        newPasswordDialogMode = true;
        backgroundSyncing = false;
        _openInit("", "");
    }

    function showError(errorText) {
        open(root.walletName, errorText);
    }

    function close() {
        leftPanel.enabled = true
        middlePanel.enabled = true
        wizard.enabled = !wizard.deviceWalletCreationInProgress
        if (rootItem.state == "wizard") {
            titleBar.state = "essentials"
        } else {
            titleBar.state = "default"
        }

        root.visible = false;
        appWindow.hideBalanceForced = false;
        appWindow.updateBalance();
        closeCallback();
    }

    function onOk() {
        if (!passwordDialogMode && passwordInput1.text !== passwordInput2.text) {
            return;
        }
        root.close()
        if (passwordDialogMode) {
            root.accepted()
        } else if (newPasswordDialogMode) {
            root.acceptedNewPassword()
        } else if (passphraseDialogMode) {
            root.acceptedPassphrase()
        }
    }

    function onCancel() {
        root.close()
        if (passwordDialogMode) {
            root.rejected()
        } else if (newPasswordDialogMode) {
            root.rejectedNewPassword()
        } else if (passphraseDialogMode) {
            root.rejectedPassphrase()
        }
    }

    readonly property bool dark: MoneroComponents.Style.blackTheme

    // centered card over the tinted, blurred window
    MoneroComponents.ModalTint { }

    MoneroComponents.ModalCard {
        id: card
        kind: "key"
        maxWidth: 700
        imageSize: 150
        title: (newPasswordDialogMode ? qsTr("New password")
                : passphraseDialogMode ? qsTr("Device passphrase")
                : qsTr("Wallet password")) + translationManager.emptyString

        ColumnLayout {
            id: column
            Layout.fillWidth: true
            spacing: 8

            Label {
                textFormat: Text.PlainText
                text: {
                    if (newPasswordDialogMode) {
                        return qsTr("Please enter new wallet password") + translationManager.emptyString;
                    } else {
                        var device = passwordDialogMode ? qsTr("wallet password") : qsTr("wallet device passphrase");
                        return (root.walletName.length > 0 ? qsTr("Please enter %1 for: ").arg(device) + root.walletName : qsTr("Please enter %1").arg(device)) + translationManager.emptyString;
                    }
                }
                Layout.fillWidth: true
                wrapMode: Text.Wrap

                font.pixelSize: 15
                font.family: MoneroComponents.Style.fontRegular.name

                color: MoneroComponents.Style.defaultFontColor
            }

            Label {
                text: qsTr("Warning: passphrase entry on host is a security risk as it can be captured by malware. It is advised to prefer device-based passphrase entry.") + translationManager.emptyString
                visible: passphraseDialogMode
                Layout.fillWidth: true
                wrapMode: Text.Wrap

                font.pixelSize: 14
                font.family: MoneroComponents.Style.fontLight.name

                color: MoneroComponents.Style.warningColor
            }

            Label {
                id: errorTextLabel
                visible: root.errorText || text !== ""
                color: MoneroComponents.Style.errorColor
                font.pixelSize: 16
                font.family: MoneroComponents.Style.fontLight.name
                Layout.fillWidth: true
                wrapMode: Text.Wrap
            }

            Label {
                id: capsLockTextLabel
                visible: false
                color: MoneroComponents.Style.errorColor
                font.pixelSize: 16
                font.family: MoneroComponents.Style.fontLight.name
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: qsTr("CAPS LOCK IS ON.") + translationManager.emptyString;
            }

            MoneroComponents.LineEdit {
                id: passwordInput1
                password: true
                input.focus: true
                Layout.topMargin: 6
                Layout.fillWidth: true
                KeyNavigation.tab: {
                    if (passwordDialogMode) {
                        return okButton
                    } else {
                        return passwordInput2
                    }
                }
                onTextChanged: capsLockTextLabel.visible = oshelper.isCapsLock();

                Keys.enabled: root.visible
                Keys.onEnterPressed: root.onOk()
                Keys.onReturnPressed: root.onOk()
                Keys.onEscapePressed: root.onCancel()
            }
            // Show password strength bar
            MoneroComponents.PasswordStrengthBar {
                id: passwordStrengthBar
                Layout.fillWidth: true
                password: passwordInput1.text
                visible: newPasswordDialogMode && passwordStrengthBar.passwordStrengthAvailable
            }

            // padding
            Rectangle {
                visible: !passwordDialogMode
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignHCenter
                height: 10
                opacity: 0
                color: "black"
            }

            Label {
                visible: !passwordDialogMode
                text: newPasswordDialogMode ? qsTr("Please confirm new password") : qsTr("Please confirm wallet device passphrase") + translationManager.emptyString
                Layout.fillWidth: true

                font.pixelSize: 16
                font.family: MoneroComponents.Style.fontLight.name

                color: MoneroComponents.Style.defaultFontColor
            }

            MoneroComponents.LineEdit {
                id: passwordInput2
                passwordLinked: passwordInput1
                visible: !passwordDialogMode
                Layout.topMargin: 6
                Layout.fillWidth: true
                KeyNavigation.tab: okButton
                onTextChanged: capsLockTextLabel.visible = oshelper.isCapsLock();

                Keys.enabled: root.visible
                Keys.onEnterPressed: root.onOk()
                Keys.onReturnPressed: root.onOk()
                Keys.onEscapePressed: root.onCancel()
            }

            // padding
            Rectangle {
                visible: !passwordDialogMode
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignHCenter
                height: 10
                opacity: 0
                color: "black"
            }

            // Cancel (grey) / OK (green)
            RowLayout {
                id: buttons
                spacing: 14
                Layout.topMargin: 10
                Layout.fillWidth: true

                Item { Layout.fillWidth: true }

                MoneroComponents.StandardButton {
                    id: cancelButton
                    small: true
                    accent: root.dark ? "#8C8C8C" : "#6B6B6B"
                    textColor: root.dark ? "#D0D0D0" : "#4A4A4A"
                    text: qsTr("Cancel") + translationManager.emptyString
                    KeyNavigation.tab: passwordInput1
                    onClicked: onCancel()
                }

                MoneroComponents.StandardButton {
                    id: okButton
                    accent: root.dark ? "#5FD08F" : "#1E8E4E"
                    fontAwesomeIcon: true
                    rightIcon: okButtonIcon
                    small: true
                    text: okButtonText ? okButtonText : qsTr("Ok") + translationManager.emptyString
                    KeyNavigation.tab: cancelButton
                    enabled: (passwordDialogMode == true) ? true : passwordInput1.text === passwordInput2.text
                    onClicked: onOk()
                }
            }

            Label {
                visible: backgroundSyncing
                text: qsTr("Syncing in the background...") + translationManager.emptyString;
                Layout.fillWidth: true

                font.pixelSize: 14
                font.family: MoneroComponents.Style.fontLight.name
                font.italic: true

                color: MoneroComponents.Style.defaultFontColor
            }
        }
    }
}
