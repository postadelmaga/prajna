/*
 *  SPDX-FileCopyrightText: 2024 Denys Madureira <denysmb@zoho.com>
 *  SPDX-FileCopyrightText: 2025 Bruno Gonçalves <bigbruno@gmail.com>
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick
import QtQml.Models
import QtQuick.Layouts

import org.kde.plasma.components as PlasmaComponents3
import org.kde.kirigami as Kirigami

import "sites.js" as Sites

// The one bar of the popup: the open chats as tabs, + to go to another
// site, and the few window controls.
RowLayout {
    id: bar

    property var models: []              // every known site
    property var webviewRoot: null       // WebView.qml, null until loaded
    readonly property var webview: webviewRoot ? webviewRoot.webview : null
    readonly property bool addressVisible: addressField.visible
    // Something of the bar is in use: it must not auto-hide.
    readonly property bool inUse: siteMenu.visible || moreMenu.visible || addressVisible

    signal closeRequested

    // The sites offered by the + button: enabled ones and all custom ones.
    readonly property var listedSites: models.filter(m => !m.prop || plasmoid.configuration[m.prop])

    property int addressTab: -1 // the tab in front when the field was opened

    spacing: Kirigami.Units.smallSpacing / 2

    // The address field replaces the tabs while open: empty for a new tab,
    // or with the page's own address to change it.
    function showAddress(editCurrent) {
        addressTab = webview ? webview.currentTab : -1;
        addressField.newTab = !editCurrent;
        addressField.text = editCurrent && webview ? webview.url.toString() : "";
        addressField.visible = true;
        focusTimer.restart();
    }
    function hideAddress() {
        focusTimer.stop();
        addressField.visible = false;
        if (webview)
            webview.forceActiveFocus();
    }

    // A menu gives the focus back to what had it when it closes, after the
    // item was triggered (and its fade-out): take it once that is over.
    Timer {
        id: focusTimer
        interval: 50
        repeat: true
        onTriggered: {
            if (siteMenu.visible)
                return;
            stop();
            addressField.forceActiveFocus();
            addressField.selectAll();
        }
    }

    // Another tab came to the front (Ctrl+T, a site picked in the menu...).
    Connections {
        target: bar.webview
        function onTabsChanged() {
            if (bar.addressVisible && bar.webview.currentTab !== bar.addressTab)
                bar.hideAddress();
        }
    }

    component BarButton: PlasmaComponents3.ToolButton {
        property string tip
        display: PlasmaComponents3.AbstractButton.IconOnly
        text: tip
        PlasmaComponents3.ToolTip.text: tip
        PlasmaComponents3.ToolTip.delay: Kirigami.Units.toolTipDelay
        PlasmaComponents3.ToolTip.visible: hovered && tip !== ""
    }

    BarButton {
        icon.name: "go-previous"
        tip: i18n("Back")
        // back and forward take room only when there is somewhere to go
        visible: !plasmoid.configuration.hideNavigationButtons && bar.webview !== null && bar.webview.canGoBack
        onClicked: bar.webview.goBack()
    }
    BarButton {
        icon.name: "go-next"
        tip: i18n("Forward")
        visible: !plasmoid.configuration.hideNavigationButtons && bar.webview !== null && bar.webview.canGoForward
        onClicked: bar.webview.goForward()
    }

    TabStrip {
        Layout.fillWidth: true
        Layout.fillHeight: true
        implicitHeight: Kirigami.Units.gridUnit + Kirigami.Units.smallSpacing * 3
        visible: !bar.addressVisible
        webviewItem: bar.webview
        models: bar.models
    }

    PlasmaComponents3.TextField {
        id: addressField

        property bool newTab: true

        visible: false
        Layout.fillWidth: true
        placeholderText: i18n("Address, e.g. chat.mistral.ai")
        inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoPredictiveText
        onAccepted: {
            const url = Sites.sanitizeUrl(text);
            if (url && newTab)
                bar.webviewRoot.newTab(url);
            else if (url)
                bar.webview.load(url);
            bar.hideAddress();
        }
        Keys.onEscapePressed: bar.hideAddress()
        // Clicking anywhere else gives up; switching to another window (to
        // copy an address, say) doesn't.
        onActiveFocusChanged: {
            if (!activeFocus && visible && Window.active && !focusTimer.running)
                bar.hideAddress();
        }
    }

    BarButton {
        id: addButton
        icon.name: "list-add"
        tip: i18n("Go to another chat")
        enabled: bar.webview !== null
        checked: siteMenu.visible
        onClicked: {
            if (bar.addressVisible)
                bar.hideAddress();
            siteMenu.popup(addButton, 0, addButton.height);
        }

        PlasmaComponents3.Menu {
            id: siteMenu

            Instantiator {
                model: bar.listedSites
                delegate: PlasmaComponents3.MenuItem {
                    id: siteItem
                    required property var modelData
                    text: modelData.text
                    onTriggered: bar.webviewRoot.openSite(modelData.url)
                    contentItem: RowLayout {
                        spacing: Kirigami.Units.smallSpacing * 2
                        SiteIcon { site: siteItem.modelData }
                        PlasmaComponents3.Label {
                            Layout.fillWidth: true
                            text: siteItem.text
                            textFormat: Text.PlainText
                            // already open: this goes to its tab
                            font.bold: bar.webviewRoot !== null && bar.webviewRoot.tabOfSite(siteItem.modelData.url) >= 0
                        }
                    }
                }
                onObjectAdded: (index, object) => siteMenu.insertItem(index, object)
                onObjectRemoved: (index, object) => siteMenu.removeItem(object)
            }
            PlasmaComponents3.MenuSeparator {}
            PlasmaComponents3.MenuItem {
                icon.name: "tab-new"
                text: i18n("New Tab with the Start Page")
                onTriggered: bar.webviewRoot.newTab()
            }
            PlasmaComponents3.MenuItem {
                icon.name: "globe"
                text: i18n("Another Address…")
                visible: !plasmoid.configuration.hideCustomURL
                height: visible ? implicitHeight : 0
                onTriggered: bar.showAddress(false)
            }
        }
    }

    // Keeps the popup open when it loses the focus
    BarButton {
        icon.name: "window-pin"
        checkable: true
        checked: plasmoid.configuration.pin
        onToggled: plasmoid.configuration.pin = checked
        tip: checked ? i18n("Stays open when you click elsewhere") : i18n("Closes when you click elsewhere")
    }

    BarButton {
        id: moreButton
        icon.name: "overflow-menu"
        tip: i18n("More actions")
        checked: moreMenu.visible
        enabled: bar.webviewRoot !== null
        onClicked: moreMenu.popup(moreButton, 0, moreButton.height)

        PlasmaComponents3.Menu {
            id: moreMenu

            PlasmaComponents3.MenuItem {
                icon.name: "go-home"
                text: i18n("Go to Start Page")
                onTriggered: bar.webviewRoot.goBackToHomePage()
            }
            PlasmaComponents3.MenuItem {
                icon.name: "bookmark-new"
                text: i18n("Make This the Start Page")
                enabled: bar.webview !== null && /^https?:/.test(bar.webview.url.toString()) && plasmoid.configuration.url !== bar.webview.url.toString()
                onTriggered: bar.webviewRoot.makeStartPage()
            }
            PlasmaComponents3.MenuItem {
                icon.name: "view-refresh"
                text: i18n("Reload")
                onTriggered: bar.webviewRoot.reloadPage()
            }
            PlasmaComponents3.MenuItem {
                icon.name: "search"
                text: i18n("Find in Page…")
                onTriggered: bar.webviewRoot.findBarVisible = true
            }
            PlasmaComponents3.MenuItem {
                icon.name: "internet-web-browser"
                text: i18n("Open in the Web Browser")
                onTriggered: Qt.openUrlExternally(bar.webview.url)
            }
            PlasmaComponents3.MenuSeparator {}
            RowLayout {
                spacing: 0
                PlasmaComponents3.Label {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    text: i18n("Zoom")
                }
                BarButton {
                    icon.name: "zoom-out"
                    tip: i18n("Smaller")
                    onClicked: bar.webviewRoot.zoomBy(-1)
                }
                PlasmaComponents3.ToolButton {
                    text: i18n("%1%", plasmoid.configuration.zoomPercent)
                    PlasmaComponents3.ToolTip.text: i18n("Normal size")
                    PlasmaComponents3.ToolTip.visible: hovered
                    onClicked: plasmoid.configuration.zoomPercent = 100
                }
                BarButton {
                    icon.name: "zoom-in"
                    tip: i18n("Larger")
                    onClicked: bar.webviewRoot.zoomBy(1)
                }
            }
            PlasmaComponents3.MenuSeparator {}
            PlasmaComponents3.MenuItem {
                icon.name: "folder-download"
                text: i18n("Open Download Folder")
                onTriggered: Qt.openUrlExternally("file://" + bar.webviewRoot.downloadDirectory)
            }
            PlasmaComponents3.MenuItem {
                icon.name: "view-visible"
                text: i18n("Auto-hide This Bar")
                checkable: true
                checked: plasmoid.configuration.autoHideHeader
                onToggled: plasmoid.configuration.autoHideHeader = checked
            }
        }
    }

    BarButton {
        icon.name: "window-close"
        tip: i18n("Close and free the memory")
        visible: !plasmoid.configuration.hideCloseButton
        onClicked: bar.closeRequested()
    }
}
