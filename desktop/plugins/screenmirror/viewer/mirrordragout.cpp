/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "mirrordragout.h"

#include "../scrcpyprotocol.h"
#include "dragcarry.h"

#include <KLocalizedString>

#include <QClipboard>
#include <QDir>
#include <QDrag>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QMimeData>
#include <QStandardPaths>
#include <QUrl>
#include <QWidget>

using namespace Qt::StringLiterals;

namespace
{
constexpr int kReleaseDelayMs = 100; // the phone's drag has to see the last move before the release
constexpr int kCancelDelayMs = 250; // the phone's catcher has to be gone before the release
constexpr int kAnswerMs = 5000;
constexpr int kTransferMs = 90000;
}

MirrorDragOut::MirrorDragOut(ScreenMirrorDeviceDbusInterface &plugin, QWidget *window)
    : QObject(window)
    , m_plugin(plugin)
    , m_window(window)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (m_state == State::Receiving) {
            Q_EMIT message(i18n("The phone did not send what was dragged."), 5000);
        }
        reset();
    });
    connect(&m_plugin, &ScreenMirrorDeviceDbusInterface::dragOutItem, this, &MirrorDragOut::onItem);
}

void MirrorDragOut::move(const QString &sessionId, QPointF position, bool outside)
{
    m_position = position;
    if (!outside) {
        // Back before the phone answered: its drag goes on as if the pointer had never left
        if (m_state == State::Asking) {
            m_plugin.cancelDrag(m_sessionId);
            m_state = State::None;
            m_timer.stop();
        }
        m_asked = false;
    } else if (m_state == State::None && !m_asked && !sessionId.isEmpty()) {
        m_asked = true;
        m_sessionId = sessionId;
        if (m_plugin.beginDragOut(sessionId).value()) {
            m_state = State::Asking;
            m_timer.start(kAnswerMs);
        }
    }
}

bool MirrorDragOut::release(QPointF position)
{
    if (m_state == State::Receiving) {
        m_released = true;
        return true;
    }
    if (m_state == State::Asking) {
        m_plugin.cancelDrag(m_sessionId);
        reset();
        releaseLater(position);
        return true;
    }
    m_asked = false;
    return false;
}

void MirrorDragOut::releaseLater(QPointF position)
{
    QTimer::singleShot(kCancelDelayMs, this, [this, position, serial = m_serial] {
        if (serial == m_serial) {
            Q_EMIT touch(Scrcpy::Android::ActionUp, position);
        }
    });
}

void MirrorDragOut::reset()
{
    ++m_serial;
    m_timer.stop();
    m_state = State::None;
    m_asked = false;
    m_released = false;
    m_count = 0;
    m_text.clear();
    m_files.clear();
}

void MirrorDragOut::onState(const QString &sessionId, const QString &state)
{
    if (sessionId != m_sessionId) {
        return;
    }
    if (state == "out_ready"_L1 && m_state == State::Asking) {
        m_state = State::Receiving;
        m_timer.start(kTransferMs);
        Q_EMIT touchTaken();
        // A move for the phone's drag to find the catcher, then the drop
        Q_EMIT touch(Scrcpy::Android::ActionMove, m_position + QPointF(2, 2));
        QTimer::singleShot(kReleaseDelayMs, this, [this, position = m_position] {
            Q_EMIT touch(Scrcpy::Android::ActionUp, position);
        });
        Q_EMIT message(i18n("Getting it from the phone, keep holding…"), 3000);
    } else if (state == "out_none"_L1 && m_state == State::Asking) {
        m_state = State::None; // an ordinary swipe; m_asked stays until the pointer is back
        m_timer.stop();
    } else if (state == "out_failed"_L1 && m_state != State::None) {
        const bool receiving = m_state == State::Receiving;
        reset();
        if (receiving) {
            Q_EMIT message(i18n("This could not be taken from the phone's app."), 5000);
        }
    }
}

void MirrorDragOut::onItem(const QString &sessionId, int index, int count, const QString &kind, const QString &data)
{
    if (sessionId != m_sessionId || m_state != State::Receiving) {
        return;
    }
    m_count = count;
    if (kind == "text"_L1) {
        m_text = data;
    } else {
        m_files.insert(index, data);
    }
    if (!m_text.isEmpty() || m_files.size() >= m_count) {
        m_timer.stop();
        // Not from within the D-Bus signal: the drag runs an event loop of its own
        QTimer::singleShot(0, this, [this, serial = m_serial] {
            if (serial == m_serial) {
                deliver();
            }
        });
    }
}

void MirrorDragOut::deliver()
{
    if (m_released) {
        keep();
        return;
    }
    auto *mime = new QMimeData;
    if (m_files.isEmpty()) {
        mime->setText(m_text);
    } else {
        QList<QUrl> urls;
        for (const QString &path : std::as_const(m_files)) {
            urls << QUrl::fromLocalFile(path);
        }
        mime->setUrls(urls);
    }
    reset();
    auto *drag = new QDrag(m_window); // deleted by Qt after the drag
    drag->setMimeData(mime);
    labelDrag(drag);
    drag->exec(Qt::CopyAction);
}

// Released before the content arrived: there is no knowing where it was meant to go
void MirrorDragOut::keep()
{
    if (m_files.isEmpty()) {
        QGuiApplication::clipboard()->setText(m_text);
        Q_EMIT message(i18n("Released too early: the text is in the clipboard."), 5000);
    } else {
        const QDir downloads(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
        int saved = 0;
        for (const QString &path : std::as_const(m_files)) {
            const QFileInfo file(path);
            QString target = downloads.filePath(file.fileName());
            for (int i = 1; QFile::exists(target); ++i) {
                target = downloads.filePath(u"%1 (%2)"_s.arg(file.completeBaseName()).arg(i) + (file.suffix().isEmpty() ? QString() : u"."_s + file.suffix()));
            }
            saved += QFile::copy(path, target);
        }
        Q_EMIT message(saved == m_files.size() ? i18n("Released too early: saved to Downloads.") : i18n("Released too early, and saving to Downloads failed."), 5000);
    }
    reset();
}

#include "moc_mirrordragout.cpp"
