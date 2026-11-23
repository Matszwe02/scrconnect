/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "mirrordrag.h"

#include "../draglimits.h"
#include "../scrcpyprotocol.h"

#include <KLocalizedString>

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QMimeData>
#include <QMimeDatabase>
#include <QStandardPaths>
#include <QUrl>
#include <QUuid>

using namespace Qt::StringLiterals;

namespace
{
// Android only takes a drop once the drag has run for a moment and the app under it has answered: a release right after the
// press (the pointer was released while the phone was still preparing) would be lost
constexpr int kDwellMs = 500;
constexpr int kMoveIntervalMs = 100;
constexpr int kReleaseDelayMs = 250; // the phone cancels its drag before the touch is released
constexpr int kResultMs = 5000; // how long to wait to hear whether an app took the drop
constexpr qint64 kTransferPerMs = 1000; // bytes the phone is allowed to need per millisecond to get a dragged file

// A file in the temp folder for the daemon to read while it sends; it goes after a while
QString tempFile(const QString &suffix)
{
    const QString path = QStandardPaths::writableLocation(QStandardPaths::TempLocation) + u"/kdeconnect-mirror-"_s + QUuid::createUuid().toString(QUuid::Id128) + u"."_s + suffix;
    QTimer::singleShot(10 * 60 * 1000, qApp, [path] {
        QFile::remove(path);
    });
    return path;
}
}

MirrorDrag::MirrorDrag(ScreenMirrorDeviceDbusInterface &plugin, const QString &deviceId, QObject *parent)
    : QObject(parent)
    , m_plugin(plugin)
    , m_deviceId(deviceId)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &MirrorDrag::giveUp); // the phone never said: an older version, or not reachable
}

void MirrorDrag::enter(const QMimeData *mime, QPointF position, const QString &sessionId, bool ready)
{
    reset();
    m_position = position;
    m_sessionId = sessionId;
    m_files.clear();
    for (const QUrl &url : mime->urls()) {
        if (url.isLocalFile()) {
            m_files << url.toLocalFile();
        }
    }
    if (!ready) {
        return;
    }
    if (!m_files.isEmpty()) {
        const QString &file = m_files.first(); // the first of several
        transfer(u"file"_s, file, QMimeDatabase().mimeTypeForFile(file).name(), QFileInfo(file).size());
    } else if (mime->hasImage()) {
        const QImage image = qvariant_cast<QImage>(mime->imageData());
        const QString path = tempFile(u"png"_s);
        if (!image.isNull() && image.save(path, "PNG")) {
            m_files = {path};
            transfer(u"file"_s, path, u"image/png"_s, QFileInfo(path).size());
        }
    } else if (mime->hasText()) {
        transfer(u"text"_s, mime->text().left(DragLimits::MaxText), {}, 0);
    }
}

void MirrorDrag::move(QPointF position)
{
    m_position = position;
    if (m_state == State::Active) {
        Q_EMIT touch(Scrcpy::Android::ActionMove, position);
    }
}

void MirrorDrag::leave()
{
    if (m_state == State::Dropped) {
        return; // released: the result is on its way
    }
    const bool active = m_state == State::Active;
    if (m_state != State::None) {
        m_plugin.cancelDrag(m_sessionId);
    }
    reset();
    if (active) {
        // The phone cancels its drag first; the release then ends the touch, which would otherwise stay pressed
        QTimer::singleShot(kReleaseDelayMs, this, [this, position = m_position, serial = m_serial] {
            if (serial == m_serial) { // not when a new drag has started meanwhile
                Q_EMIT touch(Scrcpy::Android::ActionUp, position);
            }
        });
    }
}

void MirrorDrag::drop(QPointF position)
{
    m_position = position;
    if (m_state == State::Active) {
        finishDrop();
    } else if (m_state == State::Preparing) {
        m_dropPending = true; // the phone's "ready" completes it
    } else {
        share(); // the phone cannot take it into an app
    }
}

// Hands the payload to the phone through the daemon: false when it cannot be sent
bool MirrorDrag::transfer(const QString &kind, const QString &data, const QString &type, qint64 size)
{
    if (!m_plugin.beginDrag(m_sessionId, kind, data, type).value()) {
        return false;
    }
    m_state = State::Preparing;
    m_timer.start(int(qMin<qint64>(5000 + size / kTransferPerMs, 90000)));
    return true;
}

void MirrorDrag::finishDrop()
{
    m_state = State::Dropped;
    const QPointF position = m_position;
    const int remaining = int(kDwellMs - m_clock.elapsed());
    auto release = [this, position, serial = m_serial] {
        if (serial == m_serial) { // not when the drag is over or another has begun
            Q_EMIT touch(Scrcpy::Android::ActionMove, position);
            Q_EMIT touch(Scrcpy::Android::ActionUp, position);
            m_timer.start(kResultMs);
        }
    };
    if (remaining <= 0) {
        release();
        return;
    }
    // Keep the drag moving meanwhile, a pixel or two, so that the app under it gets its drag events
    m_timer.start(remaining + kResultMs);
    for (int t = 0, i = 0; t < remaining; t += kMoveIntervalMs, ++i) {
        QTimer::singleShot(t, this, [this, position, i, serial = m_serial] {
            if (serial == m_serial) {
                Q_EMIT touch(Scrcpy::Android::ActionMove, position + QPointF(i % 2 ? 2 : 0, 0));
            }
        });
    }
    QTimer::singleShot(remaining, this, release);
}

void MirrorDrag::reset()
{
    ++m_serial;
    m_timer.stop();
    m_state = State::None;
    m_dropPending = false;
}

// The phone cannot take what is dragged. If it was released already, that is when it is told
void MirrorDrag::giveUp()
{
    const bool released = m_dropPending;
    reset();
    if (released) {
        share();
    }
}

// What was released on a window that cannot hand it to an app: files reach the phone as received files, text is lost
void MirrorDrag::share()
{
    if (m_files.isEmpty()) {
        Q_EMIT message(i18n("The phone cannot take this here."), 5000);
        return;
    }
    QStringList urls;
    for (const QString &path : std::as_const(m_files)) {
        urls << QUrl::fromLocalFile(path).toString();
    }
    ShareDbusInterface(m_deviceId).shareUrls(urls);
}

void MirrorDrag::onState(const QString &state, bool accepted)
{
    if (state == "ready"_L1 && m_state == State::Preparing) {
        m_state = State::Active;
        m_timer.stop();
        Q_EMIT touch(Scrcpy::Android::ActionDown, m_position); // lands on the phone's transparent window, which starts the drag
        m_clock.start();
        if (std::exchange(m_dropPending, false)) {
            finishDrop();
        }
    } else if (state == "failed"_L1 && m_state == State::Preparing) {
        giveUp();
    } else if (state == "ended"_L1 && m_state == State::Active) {
        // The phone's drag ended by itself (cancelled there): the touch that started it must be let go
        reset();
        Q_EMIT touch(Scrcpy::Android::ActionUp, m_position);
    } else if (state == "ended"_L1 && m_state == State::Dropped) {
        const bool text = m_files.isEmpty();
        reset();
        if (accepted) {
            Q_EMIT message(i18n("Dropped on the phone."), 2000);
        } else if (text) {
            Q_EMIT message(i18n("Nothing on the phone took the text."), 5000);
        } else {
            share();
            Q_EMIT message(i18n("Nothing on the phone took the drop: sent to the phone as a file instead."), 5000);
        }
    }
}

#include "moc_mirrordrag.cpp"
