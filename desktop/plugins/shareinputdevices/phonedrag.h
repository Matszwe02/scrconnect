/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QStringList>
#include <QTimer>

class Device;

/**
 * Something dragged from this computer onto the phone with Phone Leap, the button still held. The screen mirroring plugin sends
 * it to the phone, which puts a window under its pointer that starts a drag of its own on the next press: that press is made
 * here once the phone is ready, and the user's release then drops on the app under the pointer.
 */
class PhoneDrag : public QObject
{
    Q_OBJECT
public:
    PhoneDrag(const Device *device, QObject *parent);

    /** [files], or else [text], was dragged through the edge. */
    void take(const QStringList &files, const QString &text);
    /** The phone injects through the shell now: it can be sent. */
    void phoneReady();
    /** The user's left button. True when it must not go on to the phone as it is. */
    bool button(bool pressed);
    /** The pointer is back on this computer. */
    void leave();

Q_SIGNALS:
    /** Press or release the left button on the phone. */
    void press(bool pressed);

private Q_SLOTS:
    void onDragState(const QString &sessionId, const QString &state, bool accepted);

private:
    enum class State {
        None,
        Waiting, // for the phone to take the pointer
        Preparing, // sent to the phone
        Pressed, // the phone drags it
        Dropped, // released there: whether an app took it is on its way
    };

    void release();
    /** The phone cannot take it into an app: files reach it as received files. */
    void share();
    void reset();

    const Device *m_device;
    State m_state = State::None;
    QStringList m_files;
    QString m_text;
    bool m_released = false; // the user let go before the phone was ready
    QElapsedTimer m_pressedFor;
    QTimer m_timeout;
    int m_serial = 0;
};
