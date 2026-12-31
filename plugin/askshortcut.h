/*
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QObject>
#include <QtQml/qqmlregistration.h>

class QAction;

/*
 * A system-wide shortcut, and the text selected in whatever window is in
 * front (the primary selection) — Plasma windows without the focus can only
 * read it through KSystemClipboard. Nothing is registered while `sequence`
 * is empty.
 */
class AskShortcut : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(QString sequence READ sequence WRITE setSequence NOTIFY changed)
    // Unique id of the action, and the name System Settings shows for it.
    Q_PROPERTY(QString actionId READ actionId WRITE setActionId NOTIFY changed)
    Q_PROPERTY(QString text READ text WRITE setText NOTIFY changed)

public:
    explicit AskShortcut(QObject *parent = nullptr);

    QString sequence() const { return m_sequence; }
    void setSequence(const QString &sequence);
    QString actionId() const { return m_actionId; }
    void setActionId(const QString &id);
    QString text() const { return m_text; }
    void setText(const QString &text);

    Q_INVOKABLE QString selectedText() const;

Q_SIGNALS:
    void changed();
    void activated();

private:
    void schedule();
    void apply();

    QString m_sequence;
    QString m_actionId;
    QString m_text;
    QAction *m_action = nullptr;
    bool m_pending = false;
};
