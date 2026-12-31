/*
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick
import QtQuick.Layouts

import org.kde.plasma.components as PlasmaComponents3
import org.kde.kirigami as Kirigami

// What a page asks the user, one question at a time: its own confirm() and
// prompt() dialogs, and permissions. Each request is
//   {id, host, message, acceptText, rejectText, prompt, text, answer(ok, text)}
Item {
    id: panel

    property var queue: []
    readonly property var current: queue.length ? queue[0] : null

    signal closed

    visible: current !== null

    function ask(request) {
        queue = queue.concat([request]);
    }
    function withdraw(id) {
        queue = queue.filter(r => r.id !== id);
    }
    function clear() {
        queue = [];
    }
    function finish(ok) {
        const request = current;
        if (!request)
            return;
        queue = queue.slice(1);
        request.answer(ok, field.text);
        if (!current)
            closed();
    }

    onCurrentChanged: {
        if (!current)
            return;
        field.text = current.text || "";
        if (current.prompt) {
            field.forceActiveFocus();
            field.selectAll();
        } else {
            rejectButton.forceActiveFocus();
        }
    }

    // the page waits: no clicks through
    Rectangle {
        anchors.fill: parent
        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.45)
        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            onWheel: wheel => wheel.accepted = true
        }
    }

    GlassPanel {
        anchors.centerIn: parent
        width: Math.min(parent.width - Kirigami.Units.gridUnit * 2, Kirigami.Units.gridUnit * 22)
        height: content.implicitHeight + Kirigami.Units.largeSpacing * 3
        color: Kirigami.Theme.backgroundColor

        Keys.onEscapePressed: panel.finish(false)

        ColumnLayout {
            id: content
            anchors {
                left: parent.left
                right: parent.right
                verticalCenter: parent.verticalCenter
                margins: Kirigami.Units.largeSpacing * 1.5
            }
            spacing: Kirigami.Units.largeSpacing

            PlasmaComponents3.Label {
                Layout.fillWidth: true
                text: panel.current ? panel.current.host : ""
                textFormat: Text.PlainText
                font: Kirigami.Theme.smallFont
                opacity: 0.7
                elide: Text.ElideMiddle
            }
            PlasmaComponents3.Label {
                Layout.fillWidth: true
                text: panel.current ? panel.current.message : ""
                textFormat: Text.PlainText // the page wrote it
                wrapMode: Text.Wrap
                maximumLineCount: 12
                elide: Text.ElideRight
            }
            PlasmaComponents3.TextField {
                id: field
                Layout.fillWidth: true
                visible: panel.current !== null && !!panel.current.prompt
                onAccepted: panel.finish(true)
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: Kirigami.Units.smallSpacing
                PlasmaComponents3.Button {
                    id: rejectButton
                    text: panel.current ? panel.current.rejectText : ""
                    onClicked: panel.finish(false)
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                }
                PlasmaComponents3.Button {
                    text: panel.current ? panel.current.acceptText : ""
                    onClicked: panel.finish(true)
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                }
            }
        }
    }
}
