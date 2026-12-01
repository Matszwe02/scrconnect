/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QMap>
#include <QPointF>
#include <QTimer>

#include "dbusinterfaces.h"

class QWidget;

/**
 * Dragging text or files from an app of the phone onto the computer. When the pointer leaves the mirror window with the button
 * held, the phone is asked to catch what is dragged there. If something is, the touch is released onto the phone's catcher,
 * the content comes over, and a drag of the computer's own starts under the still held button.
 */
class MirrorDragOut : public QObject
{
    Q_OBJECT
public:
    MirrorDragOut(ScreenMirrorDeviceDbusInterface &plugin, QWidget *window);

    /** The pointer moved with the touch held: [outside] when it has left the window. */
    void move(const QString &sessionId, QPointF position, bool outside);
    /** The button was released. True when the release is taken care of: the touch must not be released by the caller. */
    bool release(QPointF position);
    /** Whether the touch was given up for a drag out: the pointer's moves are no longer the phone's. */
    bool active() const
    {
        return m_state == State::Receiving;
    }
    void reset();
    void onState(const QString &sessionId, const QString &state);

Q_SIGNALS:
    void touch(quint8 action, QPointF position);
    /** The phone's touch is over, though the button may still be held. */
    void touchTaken();
    void message(const QString &text, int milliseconds);

private:
    enum class State {
        None,
        Asking, // is the phone dragging something?
        Receiving, // the touch is released; the content is on its way
    };

    void onItem(const QString &sessionId, int index, int count, const QString &kind, const QString &data);
    void deliver();
    void keep();
    void releaseLater(QPointF position);

    ScreenMirrorDeviceDbusInterface &m_plugin;
    QWidget *m_window;
    QString m_sessionId;
    State m_state = State::None;
    QPointF m_position;
    bool m_asked = false; // once for each time the pointer leaves
    bool m_released = false; // the button was let go while the content was on its way
    int m_serial = 0;
    int m_count = 0;
    QString m_text;
    QMap<int, QString> m_files;
    QTimer m_timer;
};
