/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "mirrorwindow.h"

#include "../draglimits.h"

#include <KLocalizedString>

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QDBusConnection>
#include <QDBusReply>
#include <QKeyEvent>
#include <QMenu>
#include <QFile>
#include <QFileInfo>
#include <QMimeData>
#include <QMimeDatabase>
#include <QNetworkRequest>
#include <QPainter>
#include <QRegularExpression>
#include <QScreen>
#include <QStandardPaths>
#include <QUuid>
#include <QWindow>

using namespace Qt::StringLiterals;

namespace
{
const QString kService = u"org.kde.kdeconnect"_s;
constexpr int kSnapGuard = 150; // pixels from the phone's edge within which a dragged window cannot tile
const QString kInterface = u"org.kde.kdeconnect.device.screenmirror"_s;
// Android only takes a drop once the drag has run for a moment and the app under it has answered: a release right after the
// press (the pointer was released while the phone was still preparing) would be lost
constexpr int kDragDwellMs = 500;
constexpr int kDragMoveIntervalMs = 100;
constexpr int kDropResultMs = 5000; // how long to wait to hear whether an app took the drop
constexpr qint64 kDragTransferPerMs = 1000; // bytes the phone is allowed to need per millisecond to get a dragged file

// Qt key -> Android keycode, for the keys that do not produce text
const QHash<int, int> kKeys = {
    {Qt::Key_Return, 66},
    {Qt::Key_Enter, 66},
    {Qt::Key_Backspace, 67},
    {Qt::Key_Delete, 112},
    {Qt::Key_Tab, 61},
    {Qt::Key_Escape, Scrcpy::Android::KeycodeBack},
    {Qt::Key_Up, 19},
    {Qt::Key_Down, 20},
    {Qt::Key_Left, 21},
    {Qt::Key_Right, 22},
    {Qt::Key_Home, 122},
    {Qt::Key_End, 123},
    {Qt::Key_PageUp, 92},
    {Qt::Key_PageDown, 93},
};

// A file in the temp folder for the daemon to read while it sends; it goes after a while
QString dragTempFile(const QString &suffix)
{
    const QString path = QStandardPaths::writableLocation(QStandardPaths::TempLocation) + u"/kdeconnect-mirror-"_s + QUuid::createUuid().toString(QUuid::Id128) + u"."_s + suffix;
    QTimer::singleShot(10 * 60 * 1000, qApp, [path] {
        QFile::remove(path);
    });
    return path;
}

/** The image of a drag out of a web page: the src of the first <img> of its HTML. Null for anything else. */
QUrl pageImageUrl(const QMimeData *mime)
{
    if (!mime->hasHtml()) {
        return {};
    }
    static const QRegularExpression image(u"<img\\b[^>]*?\\bsrc\\s*=\\s*[\"']([^\"']+)[\"']"_s, QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = image.match(mime->html());
    if (!match.hasMatch()) {
        return {};
    }
    QString source = match.captured(1);
    source.replace(u"&amp;"_s, u"&"_s);
    if (source.startsWith(u"//"_s)) {
        source.prepend(u"https:"_s);
    }
    const QUrl url(source);
    return url.scheme() == "http"_L1 || url.scheme() == "https"_L1 ? url : QUrl();
}

int androidMetaState(Qt::KeyboardModifiers modifiers)
{
    return (modifiers & Qt::ShiftModifier ? 0x1 : 0) | (modifiers & Qt::AltModifier ? 0x2 : 0) | (modifiers & Qt::ControlModifier ? 0x1000 : 0)
        | (modifiers & Qt::MetaModifier ? 0x10000 : 0);
}
}

MirrorWindow::MirrorWindow(const MirrorOptions &options)
    : m_options(options)
    , m_plugin(kService, u"/modules/kdeconnect/devices/%1/screenmirror"_s.arg(options.deviceId), kInterface)
    , m_daemonWatcher(kService, QDBusConnection::sessionBus(), QDBusServiceWatcher::WatchForOwnerChange)
{
    // These calls run on the GUI thread: an unresponsive daemon must not freeze the window for the default 25 s each
    m_plugin.setTimeout(3000);
    setWindowTitle(options.label.isEmpty() ? i18n("Phone") : options.label);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setAcceptDrops(true);
    setMinimumSize(200, 200);
    resize(appMode() ? QSize(1024, 720) : QSize(405, 900));

    connect(&m_socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError error) {
        if (error == QLocalSocket::ServerNotFoundError || error == QLocalSocket::ConnectionRefusedError) {
            endSession(i18n("The mirroring session has ended."));
        }
    });
    connect(&m_daemonWatcher, &QDBusServiceWatcher::serviceOwnerChanged, this, [this](const QString &, const QString &, const QString &newOwner) {
        if (newOwner.isEmpty()) {
            m_retryTimer.stop();
            m_sessionId.clear(); // the daemon took the session with it
            m_socket.abort();
            endSession(i18n("KDE Connect stopped. This window continues when it is back."));
        } else if (m_ended) {
            start();
        }
    });
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(3000);
    connect(&m_retryTimer, &QTimer::timeout, this, &MirrorWindow::start);
    m_resizeTimer.setSingleShot(true);
    m_resizeTimer.setInterval(150);
    connect(&m_resizeTimer, &QTimer::timeout, this, [this] {
        appMode() ? sendDisplaySize() : fitToPicture();
    });

    connect(&m_socket, &QLocalSocket::readyRead, this, &MirrorWindow::readVideo);
    connect(&m_socket, &QLocalSocket::disconnected, this, [this] {
        if (!m_sessionId.isEmpty()) {
            endSession(m_image.isNull() ? i18n("The phone stopped before showing anything.") : i18n("Mirroring ended."));
        }
    });
    m_hintTimer.setSingleShot(true);
    connect(&m_hintTimer, &QTimer::timeout, this, [this] {
        m_hint.clear();
        update();
    });
    m_dragTimer.setSingleShot(true);
    m_dragTimer.setInterval(500);
    connect(&m_dragTimer, &QTimer::timeout, this, [this] {
        m_dragArmed = false;
        lockSize(false);
    });
    m_dropTimer.setSingleShot(true);
    connect(&m_dropTimer, &QTimer::timeout, this, [this] {
        giveUpDrag(); // the phone never said: an older version, or not reachable
    });
    QDBusConnection::sessionBus().registerObject(u"/MirrorWindow"_s, this, QDBusConnection::ExportScriptableSlots);

    const QString path = m_plugin.path();
    QDBusConnection::sessionBus().connect(kService, path, kInterface, u"statusChanged"_s, this, SLOT(onStatus(QString, QString, QString)));
    QDBusConnection::sessionBus().connect(kService, path, kInterface, u"dragStateChanged"_s, this, SLOT(onDragState(QString, QString, bool)));
}

MirrorWindow::~MirrorWindow()
{
    stopSession();
}

void MirrorWindow::start()
{
    stopSession();
    m_ended = false; // after stopSession(), whose disconnect would set it
    m_parser = Scrcpy::VideoParser();
    m_decoder.close();
    m_image = QImage();
    m_frameSize = {};
    const QDBusReply<int> edge = m_plugin.call(u"phoneEdge"_s);
    m_phoneEdge = edge.isValid() ? edge.value() : 0;
    if (appMode() && QGuiApplication::platformName().startsWith("wayland"_L1) && !m_kwin) {
        m_kwin = std::make_unique<KWinScript>();
        if (KWinScript::isAvailable() && m_kwin->load(m_followPointer, m_phoneEdge, u"/MirrorWindow"_s, u"org.kde.kdeconnect.mirror.window"_s, u"returnToPhone"_s)) {
            m_followPointer = false;
        } else {
            m_hint = i18n("On this desktop, Alt+P sends the app back to the phone (or Ctrl+right click, Move to the phone).");
            m_hintTimer.start(8000);
        }
    }
    const QDBusReply<bool> screenOff = m_plugin.call(u"screenOffDefault"_s, appMode() ? u"app"_s : u"screen"_s);
    m_screenOff = screenOff.isValid() && screenOff.value();
    if (!m_options.attachSession.isEmpty()) {
        m_sessionId = std::exchange(m_options.attachSession, {});
        m_sentDisplaySize = {};
    } else {
        m_sentDisplaySize = appMode() ? displaySize() : QSize();
        const QDBusReply<QString> id = m_plugin.call(u"startSession"_s,
                                                    appMode() ? u"app"_s : u"screen"_s,
                                                    m_options.packageName,
                                                    QVariantMap{{u"width"_s, m_sentDisplaySize.width()},
                                                                {u"height"_s, m_sentDisplaySize.height()},
                                                                {u"codec"_s, VideoDecoder::preferredCodec()}});
        if (!id.isValid() || id.value().isEmpty()) {
            endSession(i18n("Could not start mirroring. Is the phone connected, with screen mirroring enabled?"));
            return;
        }
        m_sessionId = id.value();
    }
    setMessage(i18n("Starting on your phone…"));
    m_socket.connectToServer(u"kdeconnect-mirror-"_s + m_sessionId);
}

void MirrorWindow::stopSession()
{
    m_socket.abort();
    if (!m_sessionId.isEmpty()) {
        m_plugin.call(QDBus::NoBlock, u"stopSession"_s, std::exchange(m_sessionId, {}));
    }
}

void MirrorWindow::endSession(const QString &message)
{
    m_ended = true;
    m_touching = false;
    setMessage(message + u"\n\n"_s + i18n("Click here or press a key to try again."));
}

void MirrorWindow::onStatus(const QString &sessionId, const QString &state, const QString &message)
{
    if (sessionId != m_sessionId) {
        return;
    }
    if (state == "needs_setup"_L1) {
        setMessage(i18n("The phone needs the one-time ADB setup (SCR Connect on the phone, this computer, Screen mirroring):\n\n%1\n\n"
                        "This window continues by itself.",
                        message));
        m_sessionId.clear();
        m_retryTimer.start();
    } else if (state == "screen_off"_L1) {
        m_hintTimer.stop();
        m_hint = i18n("The phone's screen is off. Right-click here to turn it on.");
        update();
    } else if (state == "screen_on"_L1) {
        m_hint.clear();
        update();
    } else if (state == "error"_L1) {
        m_sessionId.clear();
        endSession(i18n("The phone reported an error:\n%1", message));
    }
}

void MirrorWindow::returnToPhone()
{
    if (!m_sessionId.isEmpty()) {
        m_plugin.call(QDBus::NoBlock, u"returnToPhone"_s, std::exchange(m_sessionId, {}));
    }
    close();
}

/**
 * An app window goes back to the phone when the pointer dragging it reaches the phone's screen edge, after having been
 * away from it during this drag. X11 only: on Plasma Wayland the KWin script does it.
 */
void MirrorWindow::moveEvent(QMoveEvent *event)
{
    QWidget::moveEvent(event);
    if (!appMode() || !m_phoneEdge || !isVisible() || QGuiApplication::platformName().startsWith("wayland"_L1)) {
        return;
    }
    m_dragTimer.start();
    const QPoint pointer = QCursor::pos();
    const QScreen *screen = QGuiApplication::screenAt(pointer);
    if (!screen) {
        return;
    }
    const QRect r = screen->geometry();
    const int distance = m_phoneEdge == Qt::LeftEdge ? pointer.x() - r.left()
        : m_phoneEdge == Qt::RightEdge               ? r.right() - pointer.x()
        : m_phoneEdge == Qt::TopEdge                 ? pointer.y() - r.top()
                                                     : r.bottom() - pointer.y();
    const QPoint outside = m_phoneEdge == Qt::LeftEdge ? QPoint(r.left() - 1, pointer.y())
        : m_phoneEdge == Qt::RightEdge                 ? QPoint(r.right() + 1, pointer.y())
        : m_phoneEdge == Qt::TopEdge                   ? QPoint(pointer.x(), r.top() - 1)
                                                       : QPoint(pointer.x(), r.bottom() + 1);
    if (QGuiApplication::screenAt(outside)) {
        lockSize(false);
        return;
    }
    // Window managers (Cinnamon) offer to tile a window dragged to the edge, and that preview would stay on screen after the
    // window went to the phone. Only resizable windows tile.
    lockSize(distance <= kSnapGuard);
    if (distance > 100) {
        m_dragArmed = true;
    } else if (m_dragArmed && distance <= 1) {
        returnToPhone();
    }
}

void MirrorWindow::lockSize(bool lock)
{
    if (lock == m_sizeLocked) {
        return;
    }
    m_sizeLocked = lock;
    if (lock) {
        m_unlockedMinimum = minimumSize();
        m_unlockedMaximum = maximumSize();
        setMinimumSize(size());
        setMaximumSize(size());
    } else {
        setMinimumSize(m_unlockedMinimum);
        setMaximumSize(m_unlockedMaximum);
    }
}

void MirrorWindow::readVideo()
{
    for (const Scrcpy::VideoEvent &event : m_parser.push(m_socket.readAll())) {
        switch (event.type) {
        case Scrcpy::VideoEvent::DeviceName:
            setWindowTitle(m_options.label.isEmpty() ? event.name : i18nc("window title: app - phone", "%1 – %2", m_options.label, event.name));
            break;
        case Scrcpy::VideoEvent::CodecId:
            if (!m_decoder.open(event.codec)) {
                setMessage(i18n("This computer cannot decode the phone's video."));
                m_socket.abort();
            }
            break;
        case Scrcpy::VideoEvent::Size:
            m_frameSize = event.size;
            m_decoder.flush();
            m_resizeTimer.start();
            break;
        case Scrcpy::VideoEvent::Frame:
            if (m_decoder.decode(event, m_image)) {
                m_message.clear();
                update();
            }
            break;
        }
    }
    if (!m_parser.error().isEmpty()) {
        setMessage(m_parser.error());
        m_socket.abort();
    }
}

void MirrorWindow::setMessage(const QString &text)
{
    m_message = text;
    update();
}

void MirrorWindow::send(const QByteArray &message)
{
    if (m_socket.state() == QLocalSocket::ConnectedState) {
        m_socket.write(message);
    }
}

void MirrorWindow::setScreenOff(bool off)
{
    m_screenOff = off;
    send(Scrcpy::setScreenPower(!off));
}

QRectF MirrorWindow::pictureRect() const
{
    if (m_frameSize.isEmpty()) {
        return {};
    }
    const QSizeF size = QSizeF(m_frameSize).scaled(this->size(), Qt::KeepAspectRatio);
    return QRectF(QPointF((width() - size.width()) / 2, (height() - size.height()) / 2), size);
}

QPoint MirrorWindow::framePosition(QPointF position) const
{
    const QRectF picture = pictureRect();
    const QPointF p = (position - picture.topLeft()) / picture.width() * m_frameSize.width();
    return QPoint(qBound(0, int(p.x()), m_frameSize.width() - 1), qBound(0, int(p.y()), m_frameSize.height() - 1));
}

void MirrorWindow::paintEvent(QPaintEvent *)
{
    if (std::exchange(m_followPointer, false)) {
        // Mapped now. Wayland refuses the move unless the window was pressed: nothing happens there.
        QMetaObject::invokeMethod(this, [this] {
            if (!QGuiApplication::platformName().startsWith("wayland"_L1)) {
                const QPoint pointer = QCursor::pos();
                move(pointer.x() - width() / 2, pointer.y() - 12);
            }
            windowHandle()->startSystemMove();
        }, Qt::QueuedConnection);
    }
    QPainter p(this);
    p.fillRect(rect(), Qt::black);
    if (!m_image.isNull()) {
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.drawImage(pictureRect(), m_image);
    }
    if (!m_hint.isEmpty()) {
        QRect box = p.fontMetrics().boundingRect(rect().adjusted(16, 0, -16, 0), Qt::AlignCenter | Qt::TextWordWrap, m_hint).adjusted(-10, -6, 10, 6);
        box.moveBottom(height() - 16);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 180));
        p.drawRoundedRect(box, 6, 6);
        p.setPen(Qt::white);
        p.drawText(box, Qt::AlignCenter | Qt::TextWordWrap, m_hint);
    }
    if (!m_message.isEmpty()) {
        p.setPen(Qt::white);
        p.drawText(rect().adjusted(24, 24, -24, -24), Qt::AlignCenter | Qt::TextWordWrap, m_message);
    }
}

void MirrorWindow::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    m_resizeTimer.start();
}

void MirrorWindow::fitToPicture()
{
    if (m_frameSize.isEmpty() || isMaximized() || isFullScreen()) {
        return;
    }
    QSize size = m_frameSize.scaled(width(), QWIDGETSIZE_MAX, Qt::KeepAspectRatio);
    if (screen() && size.height() > screen()->availableGeometry().height() * 0.92) {
        size = m_frameSize.scaled(QWIDGETSIZE_MAX, int(screen()->availableGeometry().height() * 0.92), Qt::KeepAspectRatio);
    }
    if (qAbs(size.width() - width()) > 1 || qAbs(size.height() - height()) > 1) {
        resize(size);
    }
}

QSize MirrorWindow::displaySize() const
{
    auto side = [this](int logical) {
        return qBound(240, qRound(logical * devicePixelRatioF()), 4096) & ~1;
    };
    return QSize(side(width()), side(height()));
}

void MirrorWindow::sendDisplaySize()
{
    // The phone drops control messages until the stream is up, and may round the size: compare with what was asked last
    if (m_frameSize.isEmpty() || displaySize() == m_sentDisplaySize) {
        return;
    }
    m_sentDisplaySize = displaySize();
    send(Scrcpy::resizeDisplay(m_sentDisplaySize));
}

void MirrorWindow::sendKey(int keycode, bool down, int meta)
{
    send(Scrcpy::injectKeycode(down ? Scrcpy::Android::ActionDown : Scrcpy::Android::ActionUp, keycode, meta));
}

void MirrorWindow::sendTouch(quint8 action, QPointF position)
{
    if (!m_frameSize.isEmpty()) {
        send(Scrcpy::injectTouch(action, framePosition(position), m_frameSize));
    }
}

// Left: touch; right: back, or the screen on; middle: home
void MirrorWindow::mouseButton(QMouseEvent *event, bool down)
{
    const quint8 action = down ? Scrcpy::Android::ActionDown : Scrcpy::Android::ActionUp;
    if (event->button() == Qt::LeftButton && (down ? pictureRect().contains(event->position()) : m_touching)) {
        m_touching = down;
        sendTouch(action, event->position());
    } else if (event->button() == Qt::RightButton) {
        send(Scrcpy::backOrScreenOn(action));
    } else if (event->button() == Qt::MiddleButton) {
        sendKey(Scrcpy::Android::KeycodeHome, down);
    }
}

void MirrorWindow::mousePressEvent(QMouseEvent *event)
{
    if (m_ended) {
        start();
        return;
    }
    mouseButton(event, true);
}

void MirrorWindow::mouseMoveEvent(QMouseEvent *event)
{
    if (m_touching) {
        sendTouch(Scrcpy::Android::ActionMove, event->position());
    }
}

void MirrorWindow::mouseReleaseEvent(QMouseEvent *event)
{
    mouseButton(event, false);
}

void MirrorWindow::wheelEvent(QWheelEvent *event)
{
    if (!m_frameSize.isEmpty()) {
        const QPointF notches = QPointF(event->angleDelta()) / 120.0;
        send(Scrcpy::injectScroll(framePosition(event->position()), m_frameSize, notches.x(), notches.y()));
    }
}

bool MirrorWindow::focusNextPrevChild(bool)
{
    return false;
}

void MirrorWindow::keyPressEvent(QKeyEvent *event)
{
    if (m_ended) {
        start();
        return;
    }
    const Qt::KeyboardModifiers mods = event->modifiers();
    const int key = event->key();
    if (mods == Qt::AltModifier && (key == Qt::Key_H || key == Qt::Key_S)) {
        const int keycode = key == Qt::Key_H ? Scrcpy::Android::KeycodeHome : Scrcpy::Android::KeycodeAppSwitch;
        sendKey(keycode, true);
        sendKey(keycode, false);
    } else if (mods == Qt::AltModifier && key == Qt::Key_B) {
        send(Scrcpy::backOrScreenOn(Scrcpy::Android::ActionDown));
        send(Scrcpy::backOrScreenOn(Scrcpy::Android::ActionUp));
    } else if (mods == Qt::AltModifier && key == Qt::Key_N) {
        send(Scrcpy::expandNotificationPanel());
    } else if (mods == (Qt::AltModifier | Qt::ShiftModifier) && key == Qt::Key_N) {
        send(Scrcpy::collapsePanels());
    } else if (mods == Qt::AltModifier && key == Qt::Key_P && appMode()) {
        returnToPhone();
    } else if (mods == Qt::AltModifier && key == Qt::Key_R) {
        send(Scrcpy::resetVideo());
    } else if (key == Qt::Key_O && (mods == Qt::ControlModifier || mods == (Qt::ControlModifier | Qt::ShiftModifier))) {
        setScreenOff(mods == Qt::ControlModifier);
    } else if (mods == Qt::ControlModifier && key == Qt::Key_V) {
        if (const QString text = QApplication::clipboard()->text(); !text.isEmpty()) {
            send(Scrcpy::pasteText(text));
        }
    } else if (kKeys.contains(key)) {
        sendKey(kKeys.value(key), true, androidMetaState(mods));
    } else if (!(mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) && !event->text().isEmpty() && event->text().at(0).isPrint()) {
        send(Scrcpy::injectText(event->text()));
    } else {
        QWidget::keyPressEvent(event);
    }
}

void MirrorWindow::keyReleaseEvent(QKeyEvent *event)
{
    if (kKeys.contains(event->key()) && !event->isAutoRepeat()) {
        sendKey(kKeys.value(event->key()), false, androidMetaState(event->modifiers()));
    }
}

void MirrorWindow::contextMenuEvent(QContextMenuEvent *event)
{
    if (event->reason() == QContextMenuEvent::Mouse && !(event->modifiers() & Qt::ControlModifier)) {
        return; // a plain right click is "back" on the phone
    }
    QMenu menu(this);
    QAction *off = menu.addAction(i18n("Phone screen off"), QKeySequence(Qt::CTRL | Qt::Key_O));
    off->setCheckable(true);
    off->setChecked(m_screenOff);
    connect(off, &QAction::toggled, this, &MirrorWindow::setScreenOff);
    if (appMode()) {
        menu.addAction(QIcon::fromTheme(u"smartphone"_s), i18n("Move to the phone"), QKeySequence(Qt::ALT | Qt::Key_P), this, &MirrorWindow::returnToPhone);
    }
    menu.exec(event->globalPos());
}

void MirrorWindow::flash(const QString &text, int milliseconds)
{
    m_hint = text;
    m_hintTimer.start(milliseconds);
    update();
}

void MirrorWindow::dragEnterEvent(QDragEnterEvent *event)
{
    const QMimeData *mime = event->mimeData();
    if (mime->hasUrls() || mime->hasImage() || mime->hasText()) {
        event->acceptProposedAction();
        beginDrag(mime, event->position());
    }
}

void MirrorWindow::dragMoveEvent(QDragMoveEvent *event)
{
    event->acceptProposedAction();
    m_dragPos = event->position();
    if (m_drag == Drag::Active) {
        sendTouch(Scrcpy::Android::ActionMove, m_dragPos);
    }
}

void MirrorWindow::dragLeaveEvent(QDragLeaveEvent *event)
{
    QWidget::dragLeaveEvent(event);
    abortDrag();
}

void MirrorWindow::dropEvent(QDropEvent *event)
{
    event->acceptProposedAction();
    m_dragPos = event->position();
    if (m_drag == Drag::Active) {
        finishDrop();
    } else if (m_drag == Drag::Preparing) {
        m_dropPending = true; // the phone's "ready" completes it
    } else {
        shareDropped(); // the phone cannot take it into an app
    }
}

void MirrorWindow::beginDrag(const QMimeData *mime, QPointF position)
{
    resetDrag();
    m_dragPos = position;
    m_dragFiles.clear();
    for (const QUrl &url : mime->urls()) {
        if (url.isLocalFile()) {
            m_dragFiles << url.toLocalFile();
        }
    }
    if (m_sessionId.isEmpty() || m_frameSize.isEmpty()) {
        return;
    }
    if (!m_dragFiles.isEmpty()) {
        const QString &file = m_dragFiles.first(); // the first of several
        startDragTransfer(u"file"_s, file, QMimeDatabase().mimeTypeForFile(file).name(), QFileInfo(file).size());
    } else if (mime->hasImage()) {
        const QImage image = qvariant_cast<QImage>(mime->imageData());
        const QString path = dragTempFile(u"png"_s);
        if (image.isNull() || !image.save(path, "PNG")) {
            return;
        }
        m_dragFiles << path;
        startDragTransfer(u"file"_s, path, u"image/png"_s, QFileInfo(path).size());
    } else if (const QUrl image = pageImageUrl(mime); image.isValid()) {
        fetchDraggedImage(image, mime->hasText() ? mime->text() : QString());
    } else if (mime->hasText()) {
        startDragTransfer(u"text"_s, mime->text(), {}, 0);
    }
}

// Hands the payload to the phone through the daemon: false when it cannot be sent
bool MirrorWindow::startDragTransfer(const QString &kind, const QString &data, const QString &type, qint64 size)
{
    const QDBusReply<bool> sent = m_plugin.call(u"beginDrag"_s, m_sessionId, kind, data, type);
    if (!sent.isValid() || !sent.value()) {
        return false;
    }
    m_drag = Drag::Preparing;
    m_dropTimer.start(int(qMin<qint64>(5000 + size / kDragTransferPerMs, 90000)));
    return true;
}

// An image dragged out of a web page arrives as its address, not as a picture: fetch it, and drag the file. Where that fails
// (an image only the page may load), the address is dragged as the text it is.
void MirrorWindow::fetchDraggedImage(const QUrl &url, const QString &fallbackText)
{
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setHeader(QNetworkRequest::UserAgentHeader, u"Mozilla/5.0 (X11; Linux x86_64)"_s);
    QNetworkReply *reply = m_net.get(request);
    m_fetch = reply;
    m_drag = Drag::Preparing;
    m_dropTimer.start(15000);
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 received) {
        if (received > DragLimits::MaxFileBytes) {
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, fallbackText, serial = m_dragSerial] {
        reply->deleteLater();
        if (serial != m_dragSerial) {
            return; // that drag is over
        }
        const QByteArray data = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
        const QMimeType type = QMimeDatabase().mimeTypeForData(data);
        bool started = false;
        if (!data.isEmpty() && data.size() <= DragLimits::MaxFileBytes && type.name().startsWith("image/"_L1)) {
            const QString path = dragTempFile(type.preferredSuffix().isEmpty() ? u"img"_s : type.preferredSuffix());
            QFile file(path);
            if (file.open(QIODevice::WriteOnly) && file.write(data) == data.size()) {
                file.close();
                m_dragFiles = QStringList{path};
                started = startDragTransfer(u"file"_s, path, type.name(), data.size());
            }
        }
        if (!started && !fallbackText.isEmpty()) {
            m_dragFiles.clear(); // the image's path is not what is dragged then
            started = startDragTransfer(u"text"_s, fallbackText, {}, 0);
        }
        if (!started) {
            giveUpDrag();
        }
    });
}

void MirrorWindow::abortDrag()
{
    if (m_drag == Drag::Dropped) {
        return; // released: the result is on its way
    }
    const bool active = m_drag == Drag::Active;
    if (m_drag != Drag::None) {
        m_plugin.call(QDBus::NoBlock, u"cancelDrag"_s, m_sessionId);
    }
    if (active) {
        // The phone cancels its drag first; the release then ends the touch, which would otherwise stay pressed
        QTimer::singleShot(250, this, [this, position = m_dragPos] {
            sendTouch(Scrcpy::Android::ActionUp, position);
        });
    }
    resetDrag();
}

void MirrorWindow::finishDrop()
{
    m_drag = Drag::Dropped;
    const QPointF position = m_dragPos;
    const int remaining = int(kDragDwellMs - m_dragClock.elapsed());
    auto release = [this, position] {
        if (m_drag == Drag::Dropped) {
            sendTouch(Scrcpy::Android::ActionMove, position);
            sendTouch(Scrcpy::Android::ActionUp, position);
            m_dropTimer.start(kDropResultMs);
        }
    };
    if (remaining <= 0) {
        release();
        return;
    }
    // Keep the drag moving meanwhile, a pixel or two, so that the app under it gets its drag events
    m_dropTimer.start(remaining + kDropResultMs);
    for (int t = 0, i = 0; t < remaining; t += kDragMoveIntervalMs, ++i) {
        QTimer::singleShot(t, this, [this, position, i] {
            if (m_drag == Drag::Dropped) {
                sendTouch(Scrcpy::Android::ActionMove, position + QPointF(i % 2 ? 2 : 0, 0));
            }
        });
    }
    QTimer::singleShot(remaining, this, release);
}

void MirrorWindow::resetDrag()
{
    ++m_dragSerial;
    if (m_fetch) {
        m_fetch->abort();
    }
    m_dropTimer.stop();
    m_drag = Drag::None;
    m_dropPending = false;
}

// The phone cannot take what is dragged. If it was released already, that is when it is told
void MirrorWindow::giveUpDrag()
{
    const bool released = m_dropPending;
    resetDrag();
    if (released) {
        shareDropped();
    }
}

// What was released on a window that cannot hand it to an app: files reach the phone as received files, text is lost
void MirrorWindow::shareDropped()
{
    if (m_dragFiles.isEmpty()) {
        flash(i18n("The phone cannot take this here."));
    } else {
        shareFiles(m_dragFiles);
    }
}

void MirrorWindow::onDragState(const QString &sessionId, const QString &state, bool accepted)
{
    if (sessionId != m_sessionId) {
        return;
    }
    if (state == "ready"_L1 && m_drag == Drag::Preparing) {
        m_drag = Drag::Active;
        m_dropTimer.stop();
        sendTouch(Scrcpy::Android::ActionDown, m_dragPos); // lands on the phone's transparent window, which starts the drag
        m_dragClock.start();
        if (m_dropPending) {
            m_dropPending = false;
            finishDrop();
        }
    } else if (state == "failed"_L1 && m_drag == Drag::Preparing) {
        giveUpDrag();
    } else if (state == "ended"_L1 && m_drag == Drag::Dropped) {
        const bool text = m_dragFiles.isEmpty();
        resetDrag();
        if (accepted) {
            flash(i18n("Dropped on the phone."), 2000);
        } else if (text) {
            flash(i18n("Nothing on the phone took the text."));
        } else {
            shareFiles(m_dragFiles);
            flash(i18n("Nothing on the phone took the drop: sent to the phone as a file instead."));
        }
    }
}

void MirrorWindow::shareFiles(const QStringList &paths)
{
    QStringList urls;
    for (const QString &path : paths) {
        urls << QUrl::fromLocalFile(path).toString();
    }
    QDBusInterface share(kService, u"/modules/kdeconnect/devices/%1/share"_s.arg(m_options.deviceId), u"org.kde.kdeconnect.device.share"_s);
    if (!urls.isEmpty() && share.isValid()) {
        share.call(QDBus::NoBlock, u"shareUrls"_s, urls);
    }
}

void MirrorWindow::closeEvent(QCloseEvent *event)
{
    m_retryTimer.stop();
    stopSession();
    QWidget::closeEvent(event);
}

#include "moc_mirrorwindow.cpp"
