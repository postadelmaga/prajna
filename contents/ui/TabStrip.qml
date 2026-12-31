/*
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick
import QtQuick.Layouts

import org.kde.plasma.components as PlasmaComponents3
import org.kde.kirigami as Kirigami

import "sites.js" as Sites

// The open chats, one tab each. Click to switch, middle-click or × to close.
ListView {
    id: list

    property var webviewItem
    property var models: []
    readonly property var tabs: webviewItem ? webviewItem.tabs : []
    readonly property int current: webviewItem ? webviewItem.currentTab : -1

    orientation: ListView.Horizontal
    spacing: Kirigami.Units.smallSpacing / 2
    clip: true
    boundsBehavior: Flickable.StopAtBounds
    currentIndex: current
    highlightFollowsCurrentItem: false
    onCurrentIndexChanged: positionViewAtIndex(currentIndex, ListView.Contain)

    // Equal widths that shrink with more tabs, within limits.
    readonly property real tabWidth: Math.max(Kirigami.Units.gridUnit * 4,
        Math.min(Kirigami.Units.gridUnit * 11, (width - spacing * (count - 1)) / Math.max(1, count)))

    // `tabs` is a new array at every title change (sites rename the page
    // while they answer): update the rows in place, so the delegates — and a
    // click in progress on one — survive.
    model: ListModel {
        id: rows
    }
    onTabsChanged: sync()
    Component.onCompleted: sync()

    function sync() {
        const wanted = tabs.map(t => ({
            "tabId": t.id,
            "title": t.title,
            "url": t.url.toString(),
            "popup": t.popup,
            "answering": t.answering
        }));
        let same = wanted.length === rows.count;
        for (let i = 0; same && i < wanted.length; i++)
            same = rows.get(i).tabId === wanted[i].tabId;
        if (same) {
            wanted.forEach((w, i) => rows.set(i, w));
            return;
        }
        rows.clear();
        wanted.forEach(w => rows.append(w));
        Qt.callLater(() => list.positionViewAtIndex(list.current, ListView.Contain));
    }

    // the wheel walks through the tabs
    WheelHandler {
        acceptedDevices: PointerDevice.Mouse
        orientation: Qt.Vertical
        onWheel: event => {
            if (list.count > 1)
                list.webviewItem.cycleTab(event.angleDelta.y < 0 ? 1 : -1);
        }
    }

    delegate: PlasmaComponents3.AbstractButton {
        id: tab

        required property int index
        required property string title
        required property string url
        required property bool popup
        required property bool answering
        readonly property bool isCurrent: index === list.current
        readonly property var site: Sites.siteFor(url, list.models)
        readonly property string label: title || (site ? site.text : Sites.hostOf(url)) || i18n("New Tab")

        width: list.tabWidth
        height: list.height
        hoverEnabled: true
        text: label
        Accessible.role: Accessible.PageTab
        Accessible.name: label

        PlasmaComponents3.ToolTip.text: title ? title + "\n" + Sites.hostOf(url) : Sites.hostOf(url)
        PlasmaComponents3.ToolTip.delay: Kirigami.Units.toolTipDelay
        PlasmaComponents3.ToolTip.visible: hovered && !closeButton.hovered

        onClicked: list.webviewItem.switchTab(index)

        // middle click closes
        TapHandler {
            acceptedButtons: Qt.MiddleButton
            onTapped: list.webviewItem.closeTab(tab.index)
        }

        background: Rectangle {
            readonly property bool marked: tab.isCurrent && list.count > 1
            radius: Kirigami.Units.cornerRadius
            color: marked ? Qt.alpha(Kirigami.Theme.textColor, 0.13)
                 : tab.hovered && list.count > 1 ? Qt.alpha(Kirigami.Theme.textColor, 0.06) : "transparent"
            border.width: marked ? 1 : 0
            border.color: Qt.alpha(Kirigami.Theme.textColor, 0.10)

            Behavior on color {
                ColorAnimation { duration: Kirigami.Units.shortDuration }
            }
        }

        contentItem: RowLayout {
            spacing: Kirigami.Units.smallSpacing

            SiteIcon {
                Layout.leftMargin: Kirigami.Units.smallSpacing
                site: tab.site
                fallbackText: Sites.hostOf(tab.url)
                visible: !tab.popup

                // an answer is arriving
                Rectangle {
                    visible: tab.answering
                    width: Math.round(parent.width * 0.45)
                    height: width
                    radius: width / 2
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    color: Kirigami.Theme.highlightColor
                    border.width: 1
                    border.color: Kirigami.Theme.backgroundColor
                }
            }
            Kirigami.Icon {
                visible: tab.popup
                source: "window-new"
                Layout.leftMargin: Kirigami.Units.smallSpacing
                Layout.preferredWidth: Kirigami.Units.iconSizes.small
                Layout.preferredHeight: Kirigami.Units.iconSizes.small
            }
            PlasmaComponents3.Label {
                Layout.fillWidth: true
                text: tab.label
                elide: Text.ElideRight
                textFormat: Text.PlainText
                font: Kirigami.Theme.smallFont
                opacity: tab.isCurrent ? 1 : 0.75
            }
            PlasmaComponents3.ToolButton {
                id: closeButton
                visible: list.count > 1
                Layout.preferredWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 2
                Layout.preferredHeight: Layout.preferredWidth
                icon.name: "window-close-symbolic"
                icon.width: Kirigami.Units.iconSizes.small
                icon.height: Kirigami.Units.iconSizes.small
                display: PlasmaComponents3.AbstractButton.IconOnly
                text: i18n("Close Tab")
                // always reachable on the current tab, on hover elsewhere
                opacity: tab.isCurrent || tab.hovered ? 1 : 0
                enabled: opacity > 0
                onClicked: list.webviewItem.closeTab(tab.index)
            }
        }
    }
}
