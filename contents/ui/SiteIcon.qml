/*
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick

import org.kde.kirigami as Kirigami

import "sites.js" as Sites

// A chat service's icon; its initial on a disc when we have no artwork.
Item {
    id: icon

    property var site: null       // entry of sites.js, or a custom site
    property string fallbackText: site ? site.text : ""
    readonly property string file: Sites.iconFile(site, "colorful", "")

    implicitWidth: Kirigami.Units.iconSizes.small
    implicitHeight: Kirigami.Units.iconSizes.small

    Kirigami.Icon {
        anchors.fill: parent
        visible: icon.file !== ""
        source: icon.file !== "" ? Qt.resolvedUrl(icon.file) : ""
    }

    Rectangle {
        anchors.fill: parent
        visible: icon.file === ""
        radius: width / 2
        color: Qt.alpha(Kirigami.Theme.textColor, 0.18)

        Text {
            anchors.centerIn: parent
            text: icon.fallbackText.charAt(0).toUpperCase() || "?"
            color: Kirigami.Theme.textColor
            font.pixelSize: Math.round(icon.height * 0.65)
            font.bold: true
        }
    }
}
