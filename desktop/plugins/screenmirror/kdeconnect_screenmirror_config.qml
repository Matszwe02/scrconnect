/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.kdeconnect

Kirigami.ScrollablePage {
    property string device

    KdeConnectPluginConfig {
        id: config
        deviceId: device
        pluginName: "kdeconnect_screenmirror"
    }

    Kirigami.FormLayout {
        QQC2.Label {
            Kirigami.FormData.label: i18nd("kdeconnect-plugins", "Sound:")
            Layout.maximumWidth: Kirigami.Units.gridUnit * 25
            wrapMode: Text.WordWrap
            text: i18nd("kdeconnect-plugins", "App windows play only their own app's sound (Android 13+); the whole screen plays everything.")
        }
        QQC2.CheckBox {
            text: i18nd("kdeconnect-plugins", "Play it on this computer instead of the phone")
            checked: config.getBool("audio", true)
            onToggled: config.set("audio", checked)
        }

        Kirigami.Separator {
            Kirigami.FormData.isSection: true
            Kirigami.FormData.label: i18nd("kdeconnect-plugins", "In a mirror window")
        }
        GridLayout {
            Kirigami.FormData.label: i18nd("kdeconnect-plugins", "Shortcuts:")
            columns: 2
            columnSpacing: Kirigami.Units.largeSpacing
            Repeater {
                model: [
                    i18nd("kdeconnect-plugins", "Middle click"), i18nd("kdeconnect-plugins", "Home"),
                    "Alt+B · Alt+H · Alt+S", i18nd("kdeconnect-plugins", "Back · Home · Recent apps"),
                    "Alt+N · Alt+Shift+N", i18nd("kdeconnect-plugins", "Open · close the notifications"),
                    "Ctrl+O · Ctrl+Shift+O", i18nd("kdeconnect-plugins", "Phone screen off · on"),
                    "Ctrl+V · Ctrl+Shift+V", i18nd("kdeconnect-plugins", "Paste this computer's clipboard · in a terminal"),
                    "Alt+P", i18nd("kdeconnect-plugins", "Move an app window back to the phone"),
                    i18nd("kdeconnect-plugins", "Ctrl+right click"), i18nd("kdeconnect-plugins", "Menu: phone screen off, move an app window back")
                ]
                delegate: QQC2.Label {
                    text: modelData
                    font.bold: index % 2 === 0
                }
            }
        }
        QQC2.Label {
            Kirigami.FormData.label: i18nd("kdeconnect-plugins", "App hand-off:")
            Layout.maximumWidth: Kirigami.Units.gridUnit * 25
            wrapMode: Text.WordWrap
            text: i18nd("kdeconnect-plugins", "With Share input devices, drag an app out of the phone's screen to open it in a window here; drag the window past the edge to give it back (Alt+P on Wayland desktops other than Plasma).")
        }
    }
}
