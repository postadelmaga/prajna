/*
 *  SPDX-FileCopyrightText: 2024 Denys Madureira <denysmb@zoho.com>
 *  SPDX-FileCopyrightText: 2025 Bruno Gonçalves <bigbruno@gmail.com>
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick
import QtQuick.Layouts

import org.kde.plasma.components as PlasmaComponents3
import org.kde.kirigami as Kirigami

// Find in page: a floating panel at the top right, over the page.
GlassPanel {
    id: findBar

    property bool findBarVisible: false
    property var webviewItem
    property alias findText: findField.text
    property int matches: -1
    property real topOffset: 0

    signal closeRequested()

    visible: findBarVisible
    height: findBarRow.implicitHeight + Kirigami.Units.smallSpacing * 2
    width: Math.min(parent.width - Kirigami.Units.largeSpacing * 2, Kirigami.Units.gridUnit * 22)
    z: 5

    anchors {
        top: parent.top
        right: parent.right
        margins: Kirigami.Units.largeSpacing
        topMargin: Kirigami.Units.largeSpacing + topOffset
    }

    RowLayout {
        id: findBarRow

        anchors {
            left: parent.left
            right: parent.right
            top: parent.top
            margins: Kirigami.Units.smallSpacing
        }

        spacing: Kirigami.Units.smallSpacing

        PlasmaComponents3.TextField {
            id: findField

            Layout.fillWidth: true
            placeholderText: i18n("Find in page...")
            onTextChanged: {
                findBar.matches = -1;
                if (!webviewItem)
                    return;
                if (text)
                    webviewItem.findText(text);
                else
                    webviewItem.stopFinding();
            }
            Keys.onReturnPressed: event => findBar.next(event.modifiers & Qt.ShiftModifier)
            Keys.onEnterPressed: event => findBar.next(event.modifiers & Qt.ShiftModifier)
            Keys.onEscapePressed: findBar.closeRequested()
        }

        PlasmaComponents3.Label {
            visible: findField.text !== "" && findBar.matches >= 0
            text: findBar.matches === 0 ? i18n("No matches") : i18np("%1 match", "%1 matches", findBar.matches)
            opacity: 0.7
        }

        PlasmaComponents3.ToolButton {
            icon.name: "go-up"
            display: PlasmaComponents3.AbstractButton.IconOnly
            text: i18n("Find previous")
            onClicked: findBar.next(true)
            PlasmaComponents3.ToolTip.text: i18n("Find previous")
            PlasmaComponents3.ToolTip.visible: hovered
            enabled: findField.text !== ""
        }

        PlasmaComponents3.ToolButton {
            icon.name: "go-down"
            display: PlasmaComponents3.AbstractButton.IconOnly
            text: i18n("Find next")
            onClicked: findBar.next(false)
            PlasmaComponents3.ToolTip.text: i18n("Find next")
            PlasmaComponents3.ToolTip.visible: hovered
            enabled: findField.text !== ""
        }

        PlasmaComponents3.ToolButton {
            icon.name: "dialog-close"
            display: PlasmaComponents3.AbstractButton.IconOnly
            PlasmaComponents3.ToolTip.text: i18n("Close")
            PlasmaComponents3.ToolTip.visible: hovered
            onClicked: findBar.closeRequested()
        }
    }

    Shortcut {
        sequences: [StandardKey.FindNext]
        enabled: findBar.visible
        onActivated: findBar.next(false)
    }
    Shortcut {
        sequences: [StandardKey.FindPrevious]
        enabled: findBar.visible
        onActivated: findBar.next(true)
    }

    // The engine ends a search when another tab comes to the front: search
    // there too.
    readonly property int currentTab: webviewItem ? webviewItem.currentTab : -1
    onCurrentTabChanged: {
        matches = -1;
        if (visible && findField.text)
            webviewItem.findText(findField.text);
    }

    function next(backwards) {
        if (webviewItem && findField.text)
            webviewItem.findText(findField.text, !!backwards);
    }

    function focusAndSelect() {
        findField.forceActiveFocus();
        findField.selectAll();
    }

    function clearSearch() {
        findField.text = "";
        if (webviewItem)
            webviewItem.stopFinding();
    }
}
