/*
 *  SPDX-FileCopyrightText: 2024 Denys Madureira <denysmb@zoho.com>
 *  SPDX-FileCopyrightText: 2025 Bruno Gonçalves <bigbruno@gmail.com>
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick
import QtQuick.Layouts

import org.kde.plasma.core as PlasmaCore
import org.kde.kirigami as Kirigami

import "sites.js" as Sites

MouseArea {
    id: compactRoot

    // Icon mode constants (must match ConfigAppearance.qml ComboBox order)
    readonly property int iconModeFavicon: 0
    readonly property int iconModeAdaptive: 1
    readonly property int iconModeDark: 2
    readonly property int iconModeLight: 3
    readonly property int iconModeOutlined: 4
    readonly property int iconModeFilled: 5
    readonly property int iconModeColorful: 6
    readonly property int iconModeCustom: 7

    property var models: []
    property var webview: null
    property bool unread: false
    property bool popupOpen: false

    signal toggleRequested(bool open)

    readonly property bool isVertical: plasmoid.formFactor === PlasmaCore.Types.Vertical
    readonly property string contrast: {
        const c = Kirigami.Theme.backgroundColor;
        return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b > 0.5 ? "dark" : "light";
    }
    // the site in front: of the current tab, else the start page
    readonly property var site: Sites.siteFor(webview ? webview.url : "", models) || Sites.siteFor(plasmoid.configuration.url, models)

    readonly property string iconSource: {
        const mode = plasmoid.configuration.iconMode;
        const generic = "assets/logo-" + contrast + ".svg";
        switch (mode) {
        case iconModeCustom:
            return plasmoid.configuration.customIcon || "help-about";
        case iconModeFavicon:
            return plasmoid.configuration.favIcon || generic;
        case iconModeDark:
            return "assets/logo-dark.svg";
        case iconModeLight:
            return "assets/logo-light.svg";
        case iconModeOutlined:
            return Sites.iconFile(site, "outlined", contrast) || generic;
        case iconModeFilled:
            return Sites.iconFile(site, "filled", contrast) || generic;
        case iconModeColorful:
            return Sites.iconFile(site, "colorful", contrast) || generic;
        default:
            return generic;
        }
    }

    Layout.minimumWidth: isVertical ? 0 : Kirigami.Units.iconSizes.medium
    Layout.minimumHeight: isVertical ? Kirigami.Units.iconSizes.medium : 0
    implicitWidth: Kirigami.Units.iconSizes.medium
    implicitHeight: Kirigami.Units.iconSizes.medium

    hoverEnabled: true
    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: plasmoid.title
    Accessible.description: unread ? i18n("Your answer is ready") : ""
    Accessible.onPressAction: toggleRequested(!popupOpen)
    Keys.onReturnPressed: toggleRequested(!popupOpen)
    Keys.onSpacePressed: toggleRequested(!popupOpen)

    // Pressing may already close the popup (it loses the focus): the click
    // must not open it again.
    property bool wasOpen: false
    onPressed: wasOpen = popupOpen
    onClicked: toggleRequested(!wasOpen)

    Kirigami.Icon {
        anchors.fill: parent
        active: compactRoot.containsMouse
        source: compactRoot.iconSource.includes("/") ? Qt.resolvedUrl(compactRoot.iconSource) : compactRoot.iconSource
    }

    // an answer is waiting
    Rectangle {
        visible: compactRoot.unread
        width: Math.max(6, Math.round(Math.min(parent.width, parent.height) * 0.28))
        height: width
        radius: width / 2
        anchors.right: parent.right
        anchors.top: parent.top
        color: Kirigami.Theme.highlightColor
        border.width: 1
        border.color: Kirigami.Theme.backgroundColor
    }

    // Dragging a file over the icon opens the popup, to drop it in the chat.
    DropArea {
        anchors.fill: parent
        onContainsDragChanged: if (containsDrag) openTimer.start(); else openTimer.stop()
        Timer {
            id: openTimer
            interval: 400
            onTriggered: compactRoot.toggleRequested(true)
        }
    }
}
