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

// First run: which AIs do you use? The first one picked becomes the start
// page; all of them go in the list of the + button.
Item {
    id: welcome

    property var picked: [] // ids, in the order they were clicked

    signal done(var sites)

    ColumnLayout {
        anchors.centerIn: parent
        width: Math.min(parent.width - Kirigami.Units.gridUnit * 2, Kirigami.Units.gridUnit * 26)
        spacing: Kirigami.Units.largeSpacing

        Kirigami.Heading {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            text: i18n("Which AI do you use?")
            wrapMode: Text.Wrap
        }
        PlasmaComponents3.Label {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            text: i18n("The first one you pick opens at the start. You can change this in the settings.")
            wrapMode: Text.Wrap
            opacity: 0.75
        }

        GridLayout {
            Layout.fillWidth: true
            columns: 3
            uniformCellWidths: true
            columnSpacing: Kirigami.Units.smallSpacing
            rowSpacing: Kirigami.Units.smallSpacing

            Repeater {
                model: Sites.predefined

                PlasmaComponents3.AbstractButton {
                    id: card

                    required property var modelData
                    readonly property int rank: welcome.picked.indexOf(modelData.id)

                    Layout.fillWidth: true
                    implicitHeight: Kirigami.Units.gridUnit * 3.5
                    hoverEnabled: true
                    text: modelData.text
                    Accessible.role: Accessible.CheckBox
                    Accessible.checked: rank >= 0
                    onClicked: welcome.picked = rank >= 0 ? welcome.picked.filter(id => id !== modelData.id) : welcome.picked.concat([modelData.id])
                    Keys.onReturnPressed: clicked()

                    background: Rectangle {
                        radius: Kirigami.Units.cornerRadius
                        color: card.rank >= 0 ? Qt.alpha(Kirigami.Theme.highlightColor, 0.3)
                             : Qt.alpha(Kirigami.Theme.textColor, card.hovered ? 0.12 : 0.06)
                        border.width: card.rank >= 0 || card.activeFocus ? 1 : 0
                        border.color: Kirigami.Theme.highlightColor
                    }
                    contentItem: ColumnLayout {
                        spacing: Kirigami.Units.smallSpacing
                        SiteIcon {
                            Layout.alignment: Qt.AlignHCenter
                            implicitWidth: Kirigami.Units.iconSizes.smallMedium
                            implicitHeight: implicitWidth
                            site: card.modelData
                        }
                        PlasmaComponents3.Label {
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignHCenter
                            text: card.text
                            elide: Text.ElideRight
                            font: Kirigami.Theme.smallFont
                        }
                    }
                }
            }
        }

        PlasmaComponents3.Button {
            Layout.alignment: Qt.AlignHCenter
            text: i18n("Start")
            icon.name: "go-next"
            enabled: welcome.picked.length > 0
            onClicked: welcome.done(welcome.picked.map(id => Sites.predefined.find(s => s.id === id)))
        }
    }
}
