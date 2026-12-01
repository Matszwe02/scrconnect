/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "phonedrag.h"

#include "plugin_shareinputdevices_debug.h"

#include <QMimeDatabase>
#include <QUrl>

#include <core/device.h>
#include <core/kdeconnectplugin.h>

using namespace Qt::StringLiterals;

namespace
{
// The id the screen mirroring plugins know a drag without a mirror window by
const QString kSessionId = u"leap"_s;
// Android only takes a drop once the drag has run for a moment
constexpr int kDwellMs = 500;
constexpr int kTakeOverMs = 5000; // the phone takes the pointer at once, or not at all; meanwhile clicks are held back
constexpr int kPrepareMs = 90000; // a large file over a slow network
constexpr int kResultMs = 5000;
}

PhoneDrag::PhoneDrag(const Device *device, QObject *parent)
    : QObject(parent)
    , m_device(device)
{
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this] {
        if (m_state == State::Waiting || m_state == State::Preparing) {
            share();
            leave();
        }
        reset();
    });
}

void PhoneDrag::take(const QStringList &files, const QString &text)
{
    reset();
    m_files = files;
    m_text = text;
    m_state = State::Waiting;
    m_timeout.start(kTakeOverMs);
}

void PhoneDrag::phoneReady()
{
    if (m_state != State::Waiting) {
        return;
    }
    KdeConnectPlugin *mirror = m_device->plugin(u"kdeconnect_screenmirror"_s);
    bool sent = false;
    if (mirror) {
        connect(mirror, SIGNAL(dragStateChanged(QString, QString, bool)), this, SLOT(onDragState(QString, QString, bool)), Qt::UniqueConnection);
        const bool file = !m_files.isEmpty();
        const QString data = file ? m_files.constFirst() : m_text; // the first of several
        QMetaObject::invokeMethod(mirror,
                                  "beginDrag",
                                  Q_RETURN_ARG(bool, sent),
                                  Q_ARG(QString, kSessionId),
                                  Q_ARG(QString, file ? u"file"_s : u"text"_s),
                                  Q_ARG(QString, data),
                                  Q_ARG(QString, file ? QMimeDatabase().mimeTypeForFile(data).name() : QString()));
    }
    if (!sent) {
        qCWarning(KDECONNECT_PLUGIN_SHAREINPUTDEVICES) << "Cannot send what is dragged: it needs screen mirroring, and a readable file of a limited size";
        share();
        reset();
        return;
    }
    m_state = State::Preparing;
    m_timeout.start(kPrepareMs);
}

bool PhoneDrag::button(bool pressed)
{
    if (m_state == State::Waiting || m_state == State::Preparing) {
        m_released = m_released || !pressed;
        return true;
    }
    if (m_state == State::Pressed && !pressed) {
        QTimer::singleShot(qMax<qint64>(0, kDwellMs - m_pressedFor.elapsed()), this, [this, serial = m_serial] {
            if (serial == m_serial) {
                release();
            }
        });
        return true;
    }
    return false;
}

void PhoneDrag::leave()
{
    if (m_state == State::Preparing) {
        if (KdeConnectPlugin *mirror = m_device->plugin(u"kdeconnect_screenmirror"_s)) {
            QMetaObject::invokeMethod(mirror, "cancelDrag", Q_ARG(QString, kSessionId));
        }
    }
    // Once pressed, the phone's drag goes on by itself, and after a release its result is still to come
    if (m_state == State::Waiting || m_state == State::Preparing) {
        reset();
    }
}

void PhoneDrag::release()
{
    m_state = State::Dropped;
    m_timeout.start(kResultMs);
    Q_EMIT press(false);
}

void PhoneDrag::onDragState(const QString &sessionId, const QString &state, bool accepted)
{
    if (sessionId != kSessionId) {
        return;
    }
    if (state == "ready"_L1 && m_state == State::Preparing) {
        m_state = State::Pressed;
        m_timeout.stop();
        m_pressedFor.start();
        Q_EMIT press(true);
        if (m_released) {
            button(false);
        }
    } else if (state == "failed"_L1 && m_state == State::Preparing) {
        share();
        reset();
    } else if (state == "ended"_L1 && (m_state == State::Pressed || m_state == State::Dropped)) {
        if (m_state == State::Pressed) {
            Q_EMIT press(false); // the phone's drag ended by itself: the button must not stay pressed there
        } else if (!accepted) {
            share();
        }
        reset();
    }
}

void PhoneDrag::share()
{
    KdeConnectPlugin *sharePlugin = m_device->plugin(u"kdeconnect_share"_s);
    if (!sharePlugin) {
        return;
    }
    for (const QString &path : std::as_const(m_files)) {
        QMetaObject::invokeMethod(sharePlugin, "shareUrl", Q_ARG(QString, QUrl::fromLocalFile(path).toString()));
    }
}

void PhoneDrag::reset()
{
    ++m_serial;
    m_timeout.stop();
    m_state = State::None;
    m_released = false;
    m_files.clear();
    m_text.clear();
}

#include "moc_phonedrag.cpp"
