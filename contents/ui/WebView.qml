/*
 *  SPDX-FileCopyrightText: 2024 Denys Madureira <denysmb@zoho.com>
 *  SPDX-FileCopyrightText: 2025 Bruno Gonçalves <bigbruno@gmail.com>
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtCore
import QtQuick
import QtQuick.Dialogs
import QtQuick.Layouts

import org.kde.plasma.components as PlasmaComponents3
import org.kde.plasma.plasmoid
import org.kde.kirigami as Kirigami
import org.kde.notification

import "../lib/prajna"

import "sites.js" as Sites

// The web area. Rendering happens in a separate WPE WebKit process
// (prajna-engine); WebSurface only shows its frames and forwards input.
Item {
    id: webViewRoot

    property alias webview: webview
    property bool findBarVisible: false
    property var models: []
    property bool popupOpen: false
    // Height of the auto-hiding bar while it covers the top of the page.
    property real floatingBarHeight: 0
    // Text to put in the page's text box (see askTimer).
    property string pendingAsk: ""
    // True while a native dialog is up: the popup must not auto-close.
    readonly property bool dialogOpen: fileDialog.visible
    property bool downloading: false

    signal addressRequested
    signal answerArrived
    signal openRequested
    signal askTaken

    readonly property string effectiveProfileName: plasmoid.configuration.webEngineProfileName && plasmoid.configuration.webEngineProfileName.length ? plasmoid.configuration.webEngineProfileName : "default"
    readonly property string downloadDirectory: {
        const p = plasmoid.configuration.downloadPath ? plasmoid.configuration.downloadPath.toString() : "";
        return p.length ? p.replace(/^file:\/\//, '') : StandardPaths.writableLocation(StandardPaths.DownloadLocation).toString().replace(/^file:\/\//, '');
    }

    // Starts the engine (again), unless the user still has to pick a site.
    // The first time on the saved session or the start page; changing the
    // start page later doesn't touch what is open.
    property bool started: false
    function start() {
        // (3.1 and older had no welcome page: lastFavIcon tells they ran)
        if (!plasmoid.configuration.welcomeDone && plasmoid.configuration.lastFavIcon)
            plasmoid.configuration.welcomeDone = true;
        if (!plasmoid.configuration.welcomeDone)
            return;
        if (!started) {
            started = true;
            if (plasmoid.configuration.reopenTabs) {
                // 3.1 saved every tab but the first
                const old = plasmoid.configuration.openTabs;
                webview.restoreTabs = plasmoid.configuration.sessionTabs.length ? plasmoid.configuration.sessionTabs
                    : old.length ? [plasmoid.configuration.url].concat(old) : [];
                webview.restoreCurrent = plasmoid.configuration.sessionCurrent;
            }
            webview.url = plasmoid.configuration.url;
        }
        webview.active = true;
    }

    function goBackToHomePage() {
        webview.load(plasmoid.configuration.url);
    }

    function makeStartPage() {
        plasmoid.configuration.url = webview.url.toString();
    }

    // The tab of a site: the current one if it fits, else the first; or -1.
    function tabOfSite(url) {
        const host = Sites.hostOf(url);
        const fits = t => !t.popup && Sites.hostOf(t.url) === host;
        const tabs = webview.tabs;
        return webview.currentTab >= 0 && fits(tabs[webview.currentTab]) ? webview.currentTab : tabs.findIndex(fits);
    }

    // Go to a site without losing what is open: its tab, or a new one.
    function openSite(url) {
        const i = tabOfSite(url);
        if (i >= 0)
            webview.switchTab(i);
        else
            webview.newTab(url);
        webview.forceActiveFocus();
    }

    // A new tab with the start page (or `url`).
    function newTab(url) {
        webview.newTab(url || plasmoid.configuration.url);
        webview.forceActiveFocus();
    }

    function reloadPage() {
        webview.reload();
    }

    readonly property var zoomSteps: [50, 67, 75, 80, 90, 100, 110, 125, 150, 175, 200, 250]
    function zoomBy(step) {
        const z = plasmoid.configuration.zoomPercent;
        const next = step > 0 ? zoomSteps.find(s => s > z) : zoomSteps.findLast(s => s < z);
        if (next)
            plasmoid.configuration.zoomPercent = next;
    }

    function notice(text) {
        noticeText.text = text;
        noticeTimer.restart();
    }

    function isDarkTheme() {
        const color = Kirigami.Theme.backgroundColor;
        return (0.2126 * color.r + 0.7152 * color.g + 0.0722 * color.b) < 0.5;
    }

    function showNotification(title, message, icon = "dialog-information") {
        webNotification.title = title || i18n("Prajna");
        webNotification.text = message;
        webNotification.iconName = icon;
        webNotification.sendEvent();
    }

    // The settings say what sites may ask for at all; within that, each site
    // is allowed by the user, once.
    function permissionInfo(kind) {
        const c = plasmoid.configuration;
        switch (kind) {
        case WebSurface.PermissionNotifications:
            return { enabled: c.notificationsEnabled, kinds: ["notifications"], message: i18n("Show notifications?") };
        case WebSurface.PermissionGeolocation:
            return { enabled: c.geolocationEnabled, kinds: ["location"], message: i18n("Know your location?") };
        case WebSurface.PermissionMicrophone:
            return { enabled: c.microphoneEnabled, kinds: ["microphone"], message: i18n("Use the microphone?") };
        case WebSurface.PermissionCamera:
            return { enabled: c.webcamEnabled, kinds: ["camera"], message: i18n("Use the camera?") };
        case WebSurface.PermissionMicrophoneAndCamera:
            return { enabled: c.microphoneEnabled && c.webcamEnabled, kinds: ["microphone", "camera"], message: i18n("Use the microphone and the camera?") };
        case WebSurface.PermissionScreen:
            return { enabled: c.screenShareEnabled, kinds: ["screen"], message: i18n("See your screen?") };
        default:
            return { enabled: false, kinds: [], message: "" };
        }
    }

    function handlePermission(requestId, kind, url) {
        const info = permissionInfo(kind);
        const origin = Sites.originOf(url);
        if (!info.enabled || !origin) {
            webview.replyPermission(requestId, false);
            return;
        }
        const saved = info.kinds.map(k => Sites.savedPermission(plasmoid.configuration.sitePermissions, origin, k));
        if (saved.includes(false) || !saved.includes(undefined)) {
            webview.replyPermission(requestId, !saved.includes(false));
            return;
        }
        requests.ask({
            id: requestId,
            host: Sites.hostOf(origin),
            message: info.message,
            acceptText: i18n("Allow"),
            rejectText: i18n("Block"),
            answer: ok => {
                let list = plasmoid.configuration.sitePermissions;
                for (const k of info.kinds)
                    list = Sites.withPermission(list, origin, k, ok);
                plasmoid.configuration.sitePermissions = list;
                webview.replyPermission(requestId, ok);
            }
        });
    }

    // MIME types from <input accept> → FileDialog name filters.
    function nameFiltersFor(mimeTypes) {
        const patterns = {
            "image/*": "*.png *.jpg *.jpeg *.gif *.webp *.bmp *.svg *.heic *.avif",
            "image/png": "*.png", "image/jpeg": "*.jpg *.jpeg", "image/gif": "*.gif", "image/webp": "*.webp",
            "application/pdf": "*.pdf",
            "text/*": "*.txt *.md *.csv *.json *.xml *.html *.log",
            "text/plain": "*.txt *.log", "text/markdown": "*.md", "text/csv": "*.csv",
            "audio/*": "*.mp3 *.wav *.ogg *.flac *.m4a *.opus",
            "video/*": "*.mp4 *.webm *.mkv *.mov"
        };
        let globs = [];
        for (const m of mimeTypes) {
            if (patterns[m])
                globs.push(patterns[m]);
            else if (m.startsWith("."))
                globs.push("*" + m);
        }
        let filters = [];
        if (globs.length)
            filters.push(i18n("Supported files (%1)", globs.join(" ")));
        filters.push(i18n("All files (*)"));
        return filters;
    }

    // Only for the "Website icon" of the panel. (og:image is a banner, not
    // an icon: never used.)
    function updateFavicon() {
        if (plasmoid.configuration.iconMode !== 0)
            return;
        webview.runJavaScript(`
            (() => {
                const icons = [...document.querySelectorAll('link[rel~="icon"], link[rel="apple-touch-icon"]')]
                    .filter(l => l.href)
                    .map(l => ({ href: l.href, size: parseInt(l.getAttribute('sizes')) || (l.rel.includes('apple') ? 180 : 32) }))
                    .sort((a, b) => b.size - a.size);
                return icons.length ? icons[0].href : location.origin + '/favicon.ico';
            })()
        `, result => {
            if (result && /^https?:/.test(result) && plasmoid.configuration.favIcon !== result)
                plasmoid.configuration.favIcon = result;
        });
    }

    Connections {
        target: plasmoid.configuration
        function onValueChanged(key, value) {
            if (key === "iconMode")
                webViewRoot.updateFavicon();
        }
    }

    // Puts `pendingAsk` in the chat's text box once the page has one: the
    // focused field, else the last visible one (where composers are).
    Timer {
        id: askTimer
        property int tries: 0
        interval: 700
        repeat: true
        running: webViewRoot.pendingAsk !== "" && webview.running && !webview.loading
        onRunningChanged: if (running) tries = 0
        onTriggered: {
            const last = ++tries > 15;
            webview.runJavaScript(`
                (() => {
                    const all = [...document.querySelectorAll('textarea, [contenteditable=""], [contenteditable=true], [contenteditable=plaintext-only]')]
                        .filter(e => e.getClientRects().length && !e.disabled && !e.readOnly);
                    const e = all.includes(document.activeElement) ? document.activeElement : all.pop();
                    if (!e) return 'no';
                    e.focus();
                    return 'yes';
                })()
            `, result => {
                const text = webViewRoot.pendingAsk;
                if (!text || (result !== "yes" && !last))
                    return;
                webViewRoot.pendingAsk = "";
                webViewRoot.askTaken();
                if (result === "yes") {
                    webview.forceActiveFocus();
                    webview.insertText(text + "\n");
                } else {
                    webview.copyToClipboard(text);
                    webViewRoot.notice(i18n("The text is on the clipboard: paste it in the chat."));
                }
            });
        }
    }

    // Saving the session: which tabs, which one in front.
    function saveSession() {
        if (!webview.running || webview.tabs.length === 0)
            return;
        const urls = webview.tabUrls;
        if (!urls.length)
            return;
        if (JSON.stringify(urls) !== JSON.stringify(plasmoid.configuration.sessionTabs))
            plasmoid.configuration.sessionTabs = urls;
        if (webview.currentTabUrl !== plasmoid.configuration.sessionCurrent)
            plasmoid.configuration.sessionCurrent = webview.currentTabUrl;
    }

    Layout.fillWidth: true
    Layout.fillHeight: true

    Notification {
        id: webNotification
        componentName: "prajna"
        eventId: "notification"
        title: i18n("Prajna")
        iconName: "dialog-information"
        defaultAction: NotificationAction {
            label: i18n("Open")
            onActivated: webViewRoot.openRequested()
        }
    }

    // The page lets these through (WebSurface::isHostShortcut).
    Shortcut {
        sequences: [StandardKey.Find]
        onActivated: {
            webViewRoot.findBarVisible = true;
            findBar.focusAndSelect();
        }
    }
    Shortcut {
        sequences: [StandardKey.Refresh, "Ctrl+R"]
        onActivated: webViewRoot.reloadPage()
    }
    Shortcut {
        sequence: "Ctrl+Shift+R"
        onActivated: webview.reloadAndBypassCache()
    }
    Shortcut {
        sequence: "Alt+Left"
        onActivated: webview.goBack()
    }
    Shortcut {
        sequence: "Alt+Right"
        onActivated: webview.goForward()
    }
    Shortcut {
        sequence: "Ctrl+L"
        onActivated: webViewRoot.addressRequested()
    }
    Shortcut {
        sequences: [StandardKey.ZoomIn, "Ctrl+="]
        onActivated: webViewRoot.zoomBy(1)
    }
    Shortcut {
        sequences: [StandardKey.ZoomOut]
        onActivated: webViewRoot.zoomBy(-1)
    }
    Shortcut {
        sequence: "Ctrl+0"
        onActivated: plasmoid.configuration.zoomPercent = 100
    }

    // Tabs
    Instantiator {
        model: 9
        delegate: Shortcut {
            required property int index
            sequence: "Ctrl+" + (index + 1)
            enabled: webview.tabs.length > 1
            // like browsers: 9 is the last one
            onActivated: webview.switchTab(index === 8 ? webview.tabs.length - 1 : index)
        }
    }
    Shortcut {
        sequences: [StandardKey.AddTab]
        onActivated: webViewRoot.newTab()
    }
    Shortcut {
        sequences: [StandardKey.Close]
        enabled: webview.tabs.length > 1
        onActivated: webview.closeTab(webview.currentTab)
    }
    Shortcut {
        sequences: [StandardKey.NextChild, "Ctrl+PgDown"]
        enabled: webview.tabs.length > 1
        onActivated: webview.cycleTab(1)
    }
    Shortcut {
        sequences: [StandardKey.PreviousChild, "Ctrl+PgUp"]
        enabled: webview.tabs.length > 1
        onActivated: webview.cycleTab(-1)
    }

    ContextMenu {
        id: contextMenu
        webviewItem: webview
        onReloadRequested: webViewRoot.reloadPage()
        onNewTabRequested: url => webViewRoot.newTab(url)
    }

    FileDialog {
        id: fileDialog

        property int requestId: -1

        title: i18n("Choose a file to upload")
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        onAccepted: {
            webview.replyFileChooser(requestId, fileMode === FileDialog.OpenFiles ? selectedFiles : [selectedFile]);
            requestId = -1;
        }
        onRejected: {
            webview.replyFileChooser(requestId, []);
            requestId = -1;
        }
    }

    ListModel {
        id: downloadsModel

        function indexOfId(id) {
            for (let i = 0; i < count; i++)
                if (get(i).downloadId === id)
                    return i;
            return -1;
        }
    }

    WebSurface {
        id: webview

        anchors.fill: parent

        active: false // see start()
        visible: active // not the last frame of a stopped engine
        zoomPercent: plasmoid.configuration.zoomPercent
        profileDirectory: StandardPaths.writableLocation(StandardPaths.GenericDataLocation).toString().replace(/^file:\/\//, '') + "/prajna/" + webViewRoot.effectiveProfileName
        memoryLimitMb: plasmoid.configuration.memoryLimitMb
        maxFps: plasmoid.configuration.maxFps
        gpuRendering: plasmoid.configuration.gpuRendering
        transparentBackground: plasmoid.configuration.transparentBackground
        javascriptJit: !plasmoid.configuration.lowMemoryJavascript
        userAgent: plasmoid.configuration.userAgent || "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.4 Safari/605.1.15"
        downloadDirectory: webViewRoot.downloadDirectory
        darkMode: webViewRoot.isDarkTheme()
        javascriptCanOpenWindows: plasmoid.configuration.javascriptCanOpenWindows
        javascriptCanAccessClipboard: plasmoid.configuration.javascriptCanAccessClipboard
        playbackRequiresUserGesture: plasmoid.configuration.playbackRequiresUserGesture
        spatialNavigation: plasmoid.configuration.spatialNavigationEnabled
        popupsInPlace: true
        linksInTabs: plasmoid.configuration.linksInTabs
        onTabsChanged: saveTabsTimer.restart()
        onZoomStepRequested: step => webViewRoot.zoomBy(step)

        // These are engine start options: apply them right away.
        onGpuRenderingChanged: if (running) restartEngine()
        onJavascriptJitChanged: if (running) restartEngine()
        onMemoryLimitMbChanged: if (running) restartEngine()

        property bool wasLoading: false
        onLoadStateChanged: {
            if (wasLoading && !loading)
                webViewRoot.updateFavicon();
            wasLoading = loading;
        }

        onOpenExternalRequested: url => Qt.openUrlExternally(url)

        onNotificationReceived: (title, body) => {
            if (plasmoid.configuration.notificationsEnabled)
                webViewRoot.showNotification(title, body);
        }

        onPermissionRequested: (requestId, kind, origin) => {
            webViewRoot.handlePermission(requestId, kind, origin);
        }

        onScriptDialogRequested: (requestId, kind, message, defaultText, page) => {
            requests.ask({
                id: requestId,
                host: Sites.hostOf(page),
                message: message,
                acceptText: i18n("OK"),
                rejectText: i18n("Cancel"),
                prompt: kind === WebSurface.DialogPrompt,
                text: defaultText,
                answer: (ok, text) => replyScriptDialog(requestId, ok, text)
            });
        }
        onRequestWithdrawn: requestId => requests.withdraw(requestId)
        // questions of an engine that is gone can't be answered
        onRunningChanged: requests.clear()

        onAnswerReady: tabIndex => {
            if (webViewRoot.popupOpen)
                return;
            webViewRoot.answerArrived();
            if (plasmoid.configuration.notifyAnswer)
                webViewRoot.showNotification(i18n("Your answer is ready"), tabs[tabIndex].title || Sites.hostOf(tabs[tabIndex].url));
        }

        onDropFinished: result => {
            if (result === WebSurface.DropRefused)
                webViewRoot.notice(i18n("This page doesn't take files here."));
            else if (result === WebSurface.DropTooBig)
                webViewRoot.notice(i18n("Too big to drop (64 MB at most): use the page's upload button."));
            else if (result === WebSurface.DropUnreadable)
                webViewRoot.notice(i18n("Only files can be dropped, not folders."));
        }

        onFileChooserRequested: (requestId, multiple, mimeTypes) => {
            if (fileDialog.requestId >= 0)
                replyFileChooser(fileDialog.requestId, []);
            fileDialog.requestId = requestId;
            fileDialog.fileMode = multiple ? FileDialog.OpenFiles : FileDialog.OpenFile;
            fileDialog.nameFilters = webViewRoot.nameFiltersFor(mimeTypes);
            fileDialog.open();
        }

        onContextMenuRequested: (x, y, flags, link, mediaUrl) => {
            contextMenu.flags = flags;
            contextMenu.link = link;
            contextMenu.mediaUrl = mediaUrl;
            contextMenu.open(x, y);
        }

        onDownloadUpdated: (id, state, received, total, path) => {
            const fileName = path.substring(path.lastIndexOf("/") + 1);
            const row = {
                "downloadId": id,
                "dlState": state,
                "receivedBytes": received,
                "totalBytes": total,
                "progress": total > 0 ? received / total : 0,
                "fullPath": path,
                "fileName": fileName
            };
            const i = downloadsModel.indexOfId(id);
            if (i < 0)
                downloadsModel.append(row);
            else
                downloadsModel.set(i, row);
            let active = false;
            for (let k = 0; k < downloadsModel.count; k++)
                active = active || [WebSurface.DownloadStarted, WebSurface.DownloadProgress].includes(downloadsModel.get(k).dlState);
            webViewRoot.downloading = active;
            if (state === WebSurface.DownloadFinished)
                webViewRoot.showNotification(i18n("Download completed"), fileName, "download");
            else if (state === WebSurface.DownloadFailed)
                webViewRoot.showNotification(i18n("Download failed"), fileName, "dialog-error");
        }

        onFindResult: matches => findBar.matches = matches

        onEngineCrashed: console.warn("Prajna: web engine restarted after a crash")
    }

    Timer {
        id: saveTabsTimer
        interval: 1000
        onTriggered: webViewRoot.saveSession()
    }

    // First run: pick your sites.
    Loader {
        anchors.fill: parent
        z: 3
        active: !plasmoid.configuration.welcomeDone && !plasmoid.configuration.lastFavIcon
        sourceComponent: Welcome {
            onDone: sites => {
                const ids = sites.map(s => s.id);
                for (const s of Sites.predefined)
                    plasmoid.configuration[s.prop] = ids.includes(s.id);
                plasmoid.configuration.url = sites[0].url;
                plasmoid.configuration.welcomeDone = true;
                Qt.callLater(webViewRoot.start);
            }
        }
    }

    // Shown while the engine is not up yet (first start, or after an idle unload).
    PlasmaComponents3.BusyIndicator {
        anchors.centerIn: parent
        running: visible
        visible: webview.active && !webview.running && webview.lastError === ""
    }

    // Closed with × while pinned, or stopped: one click brings it back.
    Kirigami.PlaceholderMessage {
        anchors.centerIn: parent
        width: parent.width - Kirigami.Units.gridUnit * 4
        visible: webViewRoot.started && !webview.active && webview.lastError === ""
        icon.name: "media-playback-pause"
        text: i18n("The chat is paused")
        helpfulAction: Kirigami.Action {
            icon.name: "media-playback-start"
            text: i18n("Resume")
            onTriggered: webViewRoot.start()
        }
    }

    Kirigami.PlaceholderMessage {
        anchors.centerIn: parent
        width: parent.width - Kirigami.Units.gridUnit * 4
        visible: webview.lastError !== ""
        icon.name: "dialog-error"
        text: i18n("The web engine could not start")
        explanation: webview.lastError
        helpfulAction: Kirigami.Action {
            icon.name: "view-refresh"
            text: i18n("Retry")
            onTriggered: webview.restartEngine()
        }
    }

    // Thin accent line while loading.
    Rectangle {
        id: loadingProgressBar

        z: 10
        visible: webview.loading && webview.loadProgress < 100
        height: 2
        radius: 1
        color: Kirigami.Theme.highlightColor
        anchors {
            top: webview.top
            topMargin: webViewRoot.floatingBarHeight
            left: parent.left
        }
        width: parent.width * Math.max(0.05, webview.loadProgress / 100)

        Behavior on width {
            NumberAnimation {
                duration: Kirigami.Units.shortDuration
            }
        }
    }

    GlassPanel {
        id: statusBubble

        property int padding: Kirigami.Units.smallSpacing * 2

        visible: webview.hoveredLink !== ""
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        anchors.margins: Kirigami.Units.smallSpacing
        width: Math.min(statusText.implicitWidth + padding * 2, parent.width - Kirigami.Units.smallSpacing * 2)
        height: statusText.implicitHeight + padding
        z: 6

        PlasmaComponents3.Label {
            id: statusText
            anchors.centerIn: parent
            width: parent.width - parent.padding * 2
            elide: Text.ElideMiddle
            font: Kirigami.Theme.smallFont
            text: webview.hoveredLink
        }
    }

    // where a dragged file or text would go
    GlassPanel {
        anchors.fill: parent
        anchors.margins: Kirigami.Units.largeSpacing
        z: 8
        visible: webview.dropActive
        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.6)
        border.width: 2
        border.color: Kirigami.Theme.highlightColor
        PlasmaComponents3.Label {
            anchors.centerIn: parent
            text: i18n("Drop here to add it to the chat")
        }
    }

    GlassPanel {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: Kirigami.Units.gridUnit
        width: Math.min(noticeText.implicitWidth + Kirigami.Units.gridUnit * 2, parent.width - Kirigami.Units.gridUnit * 2)
        height: noticeText.height + Kirigami.Units.largeSpacing * 2
        z: 9
        visible: noticeTimer.running
        PlasmaComponents3.Label {
            id: noticeText
            anchors.centerIn: parent
            width: parent.width - Kirigami.Units.gridUnit
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
        }
        Timer {
            id: noticeTimer
            interval: 6000
        }
    }

    RequestPanel {
        id: requests
        anchors.fill: parent
        z: 12
        onClosed: webview.forceActiveFocus()
    }

    DownloadBar {
        z: 7
        downloadsModel: downloadsModel
        webviewItem: webview
    }

    FindBar {
        id: findBar
        findBarVisible: webViewRoot.findBarVisible
        webviewItem: webview
        topOffset: webViewRoot.floatingBarHeight

        onCloseRequested: webViewRoot.findBarVisible = false
        onFindBarVisibleChanged: {
            if (findBarVisible) {
                findBar.focusAndSelect();
            } else {
                findBar.clearSearch();
                webview.forceActiveFocus();
            }
        }
    }
}
