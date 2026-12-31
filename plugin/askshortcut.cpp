/*
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "askshortcut.h"

#include <KGlobalAccel>
#include <KSystemClipboard>
#include <QAction>
#include <QKeySequence>
#include <QTimer>

AskShortcut::AskShortcut(QObject *parent)
    : QObject(parent)
{
}

void AskShortcut::setSequence(const QString &sequence)
{
    if (m_sequence == sequence)
        return;
    m_sequence = sequence;
    schedule();
}

void AskShortcut::setActionId(const QString &id)
{
    if (m_actionId == id)
        return;
    m_actionId = id;
    schedule();
}

void AskShortcut::setText(const QString &text)
{
    if (m_text == text)
        return;
    m_text = text;
    schedule();
}

QString AskShortcut::selectedText() const
{
    return KSystemClipboard::instance()->text(QClipboard::Selection);
}

// Once per event loop turn: QML sets the properties one at a time.
void AskShortcut::schedule()
{
    Q_EMIT changed();
    if (m_pending)
        return;
    m_pending = true;
    QTimer::singleShot(0, this, [this] {
        m_pending = false;
        apply();
    });
}

void AskShortcut::apply()
{
    const QKeySequence keys(m_sequence, QKeySequence::PortableText);
    if (m_action && (keys.isEmpty() || m_action->objectName() != m_actionId)) {
        KGlobalAccel::self()->removeAllShortcuts(m_action);
        delete m_action;
        m_action = nullptr;
    }
    if (keys.isEmpty() || m_actionId.isEmpty())
        return;
    if (!m_action) {
        m_action = new QAction(this);
        m_action->setObjectName(m_actionId);
        connect(m_action, &QAction::triggered, this, &AskShortcut::activated);
    }
    m_action->setText(m_text);
    // NoAutoloading: the widget's own setting decides, not a stale one
    KGlobalAccel::self()->setShortcut(m_action, {keys}, KGlobalAccel::NoAutoloading);
}
