/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "mirrordrag.h"

#include "../scrcpyprotocol.h"

#include <KLocalizedString>
#include <KUrlMimeData>

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QDrag>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QImage>
#include <QMimeData>
#include <QMimeDatabase>
#include <QPainter>
#include <QPalette>
#include <QStandardPaths>
#include <QUrl>
#include <QUuid>

using namespace Qt::StringLiterals;
using namespace Scrcpy::Android;

namespace
{
// Android drops a release that comes right after the press
constexpr int kDwellMs = 500;
constexpr int kReleaseDelayMs = 250;
constexpr int kResultMs = 5000;

QList<QUrl> fileUrls(const auto &paths)
{
    QList<QUrl> urls;
    for (const QString &path : paths) {
        urls << QUrl::fromLocalFile(path);
    }
    return urls;
}

QDrag *labelledDrag(QObject *source, QMimeData *mime)
{
    const QList<QUrl> urls = mime->urls();
    QString iconName = u"text-x-generic"_s;
    QString label = mime->text().simplified().left(80);
    if (!urls.isEmpty()) {
        const QString path = urls.constFirst().toLocalFile();
        iconName = QMimeDatabase().mimeTypeForFile(path).iconName();
        label = urls.size() == 1 ? QFileInfo(path).fileName() : i18np("%1 file", "%1 files", urls.size());
    }
    const QFontMetrics metrics(QApplication::font());
    label = metrics.elidedText(label, Qt::ElideMiddle, 220);
    QPixmap pixmap(32 + metrics.horizontalAdvance(label) + 20, 40);
    pixmap.fill(QApplication::palette().color(QPalette::ToolTipBase));
    QPainter painter(&pixmap);
    painter.drawPixmap(4, 4, QIcon::fromTheme(iconName, QIcon::fromTheme(u"text-x-generic"_s)).pixmap(32, 32));
    painter.setPen(QApplication::palette().color(QPalette::ToolTipText));
    painter.drawText(QRect(42, 0, pixmap.width() - 46, pixmap.height()), Qt::AlignVCenter | Qt::AlignLeft, label);
    painter.end();

    auto *drag = new QDrag(source);
    drag->setMimeData(mime);
    drag->setPixmap(pixmap);
    drag->setHotSpot(QPoint(-8, -8));
    return drag;
}
}

int carryDrag(const QStringList &files, const QString &textFile)
{
    QFile file(textFile);
    if (textFile.isEmpty() ? files.isEmpty() : !file.open(QIODevice::ReadOnly)) {
        return 1;
    }
    auto *mime = new QMimeData;
    if (file.isOpen()) {
        mime->setText(QString::fromUtf8(file.readAll()));
        file.remove();
    } else {
        mime->setUrls(fileUrls(files));
    }
    QApplication::setQuitOnLastWindowClosed(false);
    QObject source;
    if (labelledDrag(&source, mime)->exec(Qt::CopyAction) == Qt::IgnoreAction) {
        return 0;
    }
    QTimer::singleShot(60000, qApp, &QCoreApplication::quit);
    return qApp->exec();
}

MirrorDrag::MirrorDrag(ScreenMirrorDeviceDbusInterface &plugin, const QString &deviceId, QObject *parent)
    : QObject(parent)
    , m_plugin(plugin)
    , m_deviceId(deviceId)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &MirrorDrag::giveUp);
}

void MirrorDrag::enter(const QMimeData *mime, QPointF position, const QString &sessionId, bool ready)
{
    reset();
    m_position = position;
    m_sessionId = sessionId;
    m_files.clear();
    // Not mime->urls(): on Wayland, Qt 6.12 can return the file transfer portal's key instead of the files
    const QList<QUrl> urls = KUrlMimeData::urlsFromMimeData(mime);
    for (const QUrl &url : urls) {
        if (url.isLocalFile()) {
            m_files << url.toLocalFile();
        }
    }
    if (!ready) {
        return;
    }
    if (!m_files.isEmpty()) {
        const QString &file = m_files.first();
        transfer(u"file"_s, file, QMimeDatabase().mimeTypeForFile(file).name(), QFileInfo(file).size());
    } else if (mime->hasImage()) {
        const QString path = QStandardPaths::writableLocation(QStandardPaths::TempLocation) + u"/kdeconnect-mirror-"_s + QUuid::createUuid().toString(QUuid::Id128) + u".png"_s;
        QTimer::singleShot(10 * 60 * 1000, qApp, [path] {
            QFile::remove(path);
        });
        if (const QImage image = qvariant_cast<QImage>(mime->imageData()); !image.isNull() && image.save(path, "PNG")) {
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
        Q_EMIT touch(ActionMove, position);
    }
}

void MirrorDrag::leave()
{
    if (m_state == State::Dropped) {
        return;
    }
    const bool active = m_state == State::Active;
    if (m_state != State::None) {
        m_plugin.cancelDrag(m_sessionId);
    }
    reset();
    if (active) {
        QTimer::singleShot(kReleaseDelayMs, this, [this, position = m_position, serial = m_serial] {
            if (serial == m_serial) {
                Q_EMIT touch(ActionUp, position);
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
        m_dropPending = true;
    } else {
        share();
    }
}

void MirrorDrag::transfer(const QString &kind, const QString &data, const QString &type, qint64 size)
{
    if (m_plugin.beginDrag(m_sessionId, kind, data, type).value()) {
        m_state = State::Preparing;
        m_timer.start(int(qMin<qint64>(5000 + size / 1000, 90000))); // a second per MB
    }
}

void MirrorDrag::finishDrop()
{
    m_state = State::Dropped;
    const QPointF position = m_position;
    const int remaining = int(kDwellMs - m_clock.elapsed());
    auto release = [this, position, serial = m_serial] {
        if (serial == m_serial) {
            Q_EMIT touch(ActionMove, position);
            Q_EMIT touch(ActionUp, position);
            m_timer.start(kResultMs);
        }
    };
    if (remaining <= 0) {
        release();
        return;
    }
    // Jiggle the touch so the app under it keeps getting drag events
    m_timer.start(remaining + kResultMs);
    for (int t = 0, i = 0; t < remaining; t += 100, ++i) {
        QTimer::singleShot(t, this, [this, position, i, serial = m_serial] {
            if (serial == m_serial) {
                Q_EMIT touch(ActionMove, position + QPointF(i % 2 ? 2 : 0, 0));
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

void MirrorDrag::giveUp()
{
    const bool released = m_dropPending;
    reset();
    if (released) {
        share();
    }
}

void MirrorDrag::share()
{
    if (m_files.isEmpty()) {
        Q_EMIT message(i18n("The phone cannot take this here."), 5000);
        return;
    }
    ShareDbusInterface(m_deviceId).shareUrls(QUrl::toStringList(fileUrls(m_files)));
}

void MirrorDrag::onState(const QString &state, bool accepted)
{
    if (state == "ready"_L1 && m_state == State::Preparing) {
        m_state = State::Active;
        m_timer.stop();
        Q_EMIT touch(ActionDown, m_position);
        m_clock.start();
        if (std::exchange(m_dropPending, false)) {
            finishDrop();
        }
    } else if (state == "failed"_L1 && m_state == State::Preparing) {
        giveUp();
    } else if (state == "ended"_L1 && m_state == State::Active) {
        reset();
        Q_EMIT touch(ActionUp, m_position);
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

MirrorDragOut::MirrorDragOut(ScreenMirrorDeviceDbusInterface &plugin, QObject *window)
    : QObject(window)
    , m_plugin(plugin)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (m_state == State::Receiving) {
            Q_EMIT message(i18n("The phone did not send what was dragged."), 5000);
        }
        reset();
    });
    connect(&m_plugin, &ScreenMirrorDeviceDbusInterface::dragStateChanged, this, &MirrorDragOut::onState);
    connect(&m_plugin, &ScreenMirrorDeviceDbusInterface::dragOutItem, this, &MirrorDragOut::onItem);
}

void MirrorDragOut::move(const QString &sessionId, QPointF position, bool outside)
{
    m_position = position;
    if (!outside) {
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
            m_timer.start(kResultMs);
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
        QTimer::singleShot(kReleaseDelayMs, this, [this, position, serial = m_serial] {
            if (serial == m_serial) {
                Q_EMIT touch(ActionUp, position);
            }
        });
        return true;
    }
    m_asked = false;
    return false;
}

void MirrorDragOut::reset()
{
    ++m_serial;
    m_timer.stop();
    m_state = State::None;
    m_asked = false;
    m_released = false;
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
        m_timer.start(90000);
        Q_EMIT touchTaken();
        Q_EMIT touch(ActionMove, m_position + QPointF(2, 2));
        QTimer::singleShot(100, this, [this, position = m_position] {
            Q_EMIT touch(ActionUp, position);
        });
        Q_EMIT message(i18n("Getting it from the phone, keep holding…"), 3000);
    } else if (state == "out_none"_L1 && m_state == State::Asking) {
        m_state = State::None;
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
    if (kind == "text"_L1) {
        m_text = data;
    } else {
        m_files.insert(index, data);
    }
    if (!m_text.isEmpty() || m_files.size() >= count) {
        m_timer.stop();
        // Not inside the D-Bus signal: QDrag runs its own event loop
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
        mime->setUrls(fileUrls(m_files));
    }
    reset();
    labelledDrag(parent(), mime)->exec(Qt::CopyAction);
}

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

#include "moc_mirrordrag.cpp"
