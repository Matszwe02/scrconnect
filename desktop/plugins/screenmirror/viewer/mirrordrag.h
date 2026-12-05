/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QElapsedTimer>
#include <QMap>
#include <QPointF>
#include <QTimer>

#include "dbusinterfaces.h"

class QMimeData;

// Carries what Share input devices dragged out of the phone as a windowless local drag
int carryDrag(const QStringList &files, const QString &textFile);

// Drags text or files from the computer onto a phone app; files no app takes are shared the usual way
class MirrorDrag : public QObject
{
    Q_OBJECT
public:
    MirrorDrag(ScreenMirrorDeviceDbusInterface &plugin, const QString &deviceId, QObject *parent);

    void enter(const QMimeData *mime, QPointF position, const QString &sessionId, bool ready);
    void move(QPointF position);
    void leave();
    void drop(QPointF position);
    void onState(const QString &state, bool accepted);

Q_SIGNALS:
    void touch(quint8 action, QPointF position);
    void message(const QString &text, int milliseconds);

private:
    enum class State { None, Preparing, Active, Dropped };

    void transfer(const QString &kind, const QString &data, const QString &type, qint64 size);
    void giveUp();
    void finishDrop();
    void reset();
    void share();

    ScreenMirrorDeviceDbusInterface &m_plugin;
    QString m_deviceId;
    QString m_sessionId;
    State m_state = State::None;
    QPointF m_position;
    bool m_dropPending = false;
    QStringList m_files;
    QTimer m_timer;
    int m_serial = 0; // ignores delayed releases of an earlier drag
    QElapsedTimer m_clock;
};

// Drags text or files out of a phone app when the pointer leaves the window with the button held
class MirrorDragOut : public QObject
{
    Q_OBJECT
public:
    MirrorDragOut(ScreenMirrorDeviceDbusInterface &plugin, QObject *window);

    void move(const QString &sessionId, QPointF position, bool outside);
    // True when the caller must not release the touch
    bool release(QPointF position);
    bool active() const
    {
        return m_state == State::Receiving;
    }
    void reset();

Q_SIGNALS:
    void touch(quint8 action, QPointF position);
    void touchTaken();
    void message(const QString &text, int milliseconds);

private:
    enum class State { None, Asking, Receiving };

    void onState(const QString &sessionId, const QString &state);
    void onItem(const QString &sessionId, int index, int count, const QString &kind, const QString &data);
    void deliver();
    void keep();

    ScreenMirrorDeviceDbusInterface &m_plugin;
    QString m_sessionId;
    State m_state = State::None;
    QPointF m_position;
    bool m_asked = false;
    bool m_released = false;
    int m_serial = 0;
    QString m_text;
    QMap<int, QString> m_files;
    QTimer m_timer;
};
