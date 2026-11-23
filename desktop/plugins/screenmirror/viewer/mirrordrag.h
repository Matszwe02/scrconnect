/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QElapsedTimer>
#include <QPointF>
#include <QTimer>

#include "dbusinterfaces.h"

class QMimeData;
class QUrl;

/**
 * Dragging text or files from the computer onto an app of the phone: the phone puts a transparent window over the display and
 * answers "ready"; the touch injected then is a drag of the phone's own, and the app under the pointer gets the drop. Where no
 * app takes a file, it is shared with the phone the usual way.
 */
class MirrorDrag : public QObject
{
    Q_OBJECT
public:
    MirrorDrag(ScreenMirrorDeviceDbusInterface &plugin, const QString &deviceId, QObject *parent);

    /** [ready]: the session shows a picture, so the phone can be touched. */
    void enter(const QMimeData *mime, QPointF position, const QString &sessionId, bool ready);
    void move(QPointF position);
    void leave();
    void drop(QPointF position);
    void onState(const QString &state, bool accepted);

Q_SIGNALS:
    void touch(quint8 action, QPointF position);
    void message(const QString &text, int milliseconds);

private:
    enum class State {
        None,
        Preparing, // the phone is getting the payload and its window ready
        Active, // the phone's drag runs: the pointer's moves are touches
        Dropped, // released; waiting to hear whether an app took it
    };

    bool transfer(const QString &kind, const QString &data, const QString &type, qint64 size);
    void giveUp();
    void finishDrop();
    void reset();
    void share();

    ScreenMirrorDeviceDbusInterface &m_plugin;
    QString m_deviceId;
    QString m_sessionId;
    State m_state = State::None;
    QPointF m_position;
    bool m_dropPending = false; // released while the phone was still preparing
    QStringList m_files; // what is dragged, to share the old way when no app takes the drop
    QTimer m_timer;
    int m_serial = 0; // changes with every drag, so that a delayed release of an earlier one is ignored
    QElapsedTimer m_clock; // since the touch that starts the phone's drag
};
