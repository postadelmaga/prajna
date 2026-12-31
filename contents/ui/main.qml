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
import org.kde.plasma.plasmoid
import org.kde.kirigami as Kirigami

import "../lib/prajna"
import "sites.js" as Sites

PlasmoidItem {
    id: root

    // Chat services: the built-in ones (sites.js) plus the user's custom
    // sites (no `prop`: always listed).
    readonly property var models: Sites.predefined.concat(Sites.parseCustom(plasmoid.configuration.customSites))

    // The web area (WebView.qml), once the popup has been created.
    readonly property var webviewRoot: fullRepresentationItem ? fullRepresentationItem.webviewRoot : null
    readonly property var webview: webviewRoot ? webviewRoot.webview : null

    // An answer arrived while the popup was closed: dot on the panel icon.
    property bool unread: false
    // Text to put in the chat's text box as soon as there is one.
    property string pendingAsk: ""

    // Load the chat with Plasma, without opening the popup.
    preloadFullRepresentation: plasmoid.configuration.loadOnStartup
    hideOnWindowDeactivate: !plasmoid.configuration.pin && !(webviewRoot && webviewRoot.dialogOpen)
    toolTipSubText: unread ? i18n("Your answer is ready") : ""

    onExpandedChanged: if (root.expanded) unread = false

    function askAboutSelection() {
        const text = askShortcut.selectedText().trim();
        root.expanded = true;
        if (text)
            pendingAsk = text;
    }

    AskShortcut {
        id: askShortcut
        actionId: "prajna-ask-" + plasmoid.id
        text: i18n("Prajna: ask about the selected text")
        sequence: plasmoid.configuration.askShortcut
        onActivated: root.askAboutSelection()
    }

    // Right-click menu of the widget icon: works even with the bar hidden.
    Plasmoid.contextualActions: [
        PlasmaCore.Action {
            text: i18n("Ask About the Selected Text")
            icon.name: "edit-select-text"
            onTriggered: root.askAboutSelection()
        },
        PlasmaCore.Action {
            text: i18n("Go to Start Page")
            icon.name: "go-home"
            onTriggered: {
                root.expanded = true;
                if (root.webviewRoot)
                    root.webviewRoot.goBackToHomePage();
            }
        },
        PlasmaCore.Action {
            text: i18n("Reload")
            icon.name: "view-refresh"
            enabled: root.webviewRoot !== null
            onTriggered: root.webviewRoot.reloadPage()
        },
        PlasmaCore.Action {
            text: i18n("Keep Open")
            icon.name: "window-pin"
            checkable: true
            checked: plasmoid.configuration.pin
            onTriggered: plasmoid.configuration.pin = checked
        }
    ]

    compactRepresentation: CompactRepresentation {
        models: root.models
        webview: root.webview
        unread: root.unread
        popupOpen: root.expanded
        onToggleRequested: open => root.expanded = open
    }

    // Popup: glass background (blur + tint + grain), the page, and the bar
    // next to it — or over it, sliding in, when it auto-hides: the page never
    // resizes for it.
    fullRepresentation: Item {
        id: popupRoot

        readonly property alias webviewRoot: webviewLoader.item
        readonly property var webview: webviewRoot ? webviewRoot.webview : null
        readonly property bool glassVisible: plasmoid.configuration.transparentBackground

        // The bar sits on the side of the panel's opposite edge.
        readonly property bool barAtBottom: plasmoid.location === PlasmaCore.Types.TopEdge
        readonly property bool barFloats: plasmoid.configuration.autoHideHeader || plasmoid.configuration.hideHeader
        // A sign-in window needs its tab (and ×) even if the bar is off.
        readonly property bool barShown: !barFloats || barRevealed || topBar.inUse || (webview !== null && webview.popupOpen)
        property bool barRevealed: false

        Layout.minimumWidth: Kirigami.Units.gridUnit * 20
        Layout.minimumHeight: Kirigami.Units.gridUnit * 28
        // Only the first size: Plasma remembers the one the user gives the
        // popup. (Saving it here too fed the rounded size back as the
        // preferred one: with fractional scaling the popup kept growing.)
        Layout.preferredWidth: Kirigami.Units.gridUnit * 28
        Layout.preferredHeight: Kirigami.Units.gridUnit * 39

        // Blur behind the popup on/off (Plasma's default is on). The option
        // belongs to the see-through page: with an opaque page Plasma's own
        // popup look applies.
        PopupBlur {
            blur: plasmoid.configuration.blurBehind || !plasmoid.configuration.transparentBackground
        }

        GlassBackground {
            anchors.fill: parent
            visible: popupRoot.glassVisible
            strength: plasmoid.configuration.tintStrength / 100
            grain: plasmoid.configuration.glassGrain
            headerHeight: popupRoot.barFloats ? 0 : barArea.height
            headerAtBottom: popupRoot.barAtBottom
        }

        Loader {
            id: webviewLoader

            anchors.fill: parent
            anchors.topMargin: popupRoot.barFloats || popupRoot.barAtBottom ? 0 : barArea.height
            anchors.bottomMargin: popupRoot.barFloats || !popupRoot.barAtBottom ? 0 : barArea.height

            // once loaded it stays: only the engine comes and goes
            active: root.expanded || item !== null || plasmoid.configuration.loadOnStartup
            asynchronous: true
            source: "WebView.qml"
            onStatusChanged: if (status === Loader.Error) console.error("Failed to load WebView.qml")
            onLoaded: {
                item.models = Qt.binding(() => root.models);
                item.popupOpen = Qt.binding(() => root.expanded);
                item.floatingBarHeight = Qt.binding(() => popupRoot.barFloats && popupRoot.barShown && !popupRoot.barAtBottom ? barArea.height : 0);
                item.start();
                if (root.expanded)
                    item.webview.forceActiveFocus();
            }
        }

        Connections {
            target: popupRoot.webviewRoot
            function onAddressRequested() {
                topBar.showAddress(true);
            }
            function onAnswerArrived() {
                root.unread = !root.expanded;
            }
            function onOpenRequested() {
                root.expanded = true;
            }
        }

        // "Ask about the selected text": handed over once the page is there
        Binding {
            target: popupRoot.webviewRoot
            when: popupRoot.webviewRoot !== null && root.pendingAsk !== ""
            property: "pendingAsk"
            value: root.pendingAsk
            restoreMode: Binding.RestoreNone
        }
        Connections {
            target: popupRoot.webviewRoot
            function onAskTaken() {
                root.pendingAsk = "";
            }
        }

        // The screen edge that brings the floating bar back.
        Item {
            id: edge
            visible: popupRoot.barFloats && !plasmoid.configuration.hideHeader
            height: Kirigami.Units.smallSpacing
            anchors {
                left: parent.left
                right: parent.right
                top: popupRoot.barAtBottom ? undefined : parent.top
                bottom: popupRoot.barAtBottom ? parent.bottom : undefined
            }
            z: 20
            HoverHandler {
                id: edgeHover
            }
        }

        Item {
            id: barArea

            readonly property real hiddenOffset: popupRoot.barAtBottom ? height : -height
            property real offset: popupRoot.barShown ? 0 : hiddenOffset

            z: 10
            width: parent.width
            height: topBar.implicitHeight + Kirigami.Units.smallSpacing
            y: (popupRoot.barAtBottom ? parent.height - height : 0) + offset
            visible: offset !== hiddenOffset

            Behavior on offset {
                enabled: popupRoot.barFloats
                NumberAnimation {
                    duration: Kirigami.Units.longDuration
                    easing.type: Easing.OutCubic
                }
            }

            HoverHandler {
                id: barHover
            }

            GlassPanel {
                anchors.fill: parent
                visible: popupRoot.barFloats
                color: Kirigami.Theme.backgroundColor
                // the page below must not get the clicks between the buttons
                MouseArea {
                    anchors.fill: parent
                    hoverEnabled: true
                    acceptedButtons: Qt.AllButtons
                    onWheel: wheel => wheel.accepted = true
                }
            }

            TopBar {
                id: topBar
                width: parent.width
                y: popupRoot.barAtBottom ? Kirigami.Units.smallSpacing : 0
                models: root.models
                webviewRoot: popupRoot.webviewRoot
                onCloseRequested: {
                    root.expanded = false;
                    if (popupRoot.webview)
                        popupRoot.webview.active = false;
                }
            }
        }

        // Revealed while the pointer is on the edge or on the bar itself,
        // and a moment longer.
        readonly property bool barHovered: edgeHover.hovered || barHover.hovered
        onBarHoveredChanged: {
            if (barHovered)
                barRevealed = true;
            hideTimer.stop();
            if (!barHovered)
                hideTimer.start();
        }
        Timer {
            id: hideTimer
            interval: 800
            onTriggered: popupRoot.barRevealed = false
        }

        // While the popup is closed the page is throttled (hidden), and after
        // `unloadAfterMinutes` the engine is shut down entirely; cookies and
        // storage live on disk and the tabs reopen. Not while that would lose
        // something: an answer, a draft, a call, a download. Then look again
        // every minute.
        Binding {
            target: popupRoot.webview
            property: "suspended"
            value: !root.expanded
            restoreMode: Binding.RestoreNone
        }
        Timer {
            id: idleUnloadTimer

            property bool waiting: false

            interval: waiting ? 60000 : Math.max(1, plasmoid.configuration.unloadAfterMinutes) * 60000
            repeat: true
            running: !root.expanded && popupRoot.webview !== null && popupRoot.webview.active
                && plasmoid.configuration.unloadAfterMinutes > 0 && !plasmoid.configuration.loadOnStartup
            onRunningChanged: if (!running) waiting = false
            onTriggered: {
                if (popupRoot.webview.busy || popupRoot.webviewRoot.downloading)
                    waiting = true;
                else
                    popupRoot.webview.active = false;
            }
        }

        Connections {
            target: root
            function onExpandedChanged() {
                popupRoot.barRevealed = false;
                if (!root.expanded || !popupRoot.webviewRoot)
                    return;
                popupRoot.webviewRoot.start();
                popupRoot.webview.forceActiveFocus();
            }
        }
    }
}
