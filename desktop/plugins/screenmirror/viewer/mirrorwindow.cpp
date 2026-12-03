/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "mirrorwindow.h"

#include "mirrordrag.h"
#include "mirrordragout.h"

#include <KLocalizedString>

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QDBusConnection>
#include <QKeyEvent>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QScreen>
#include <QWindow>

using namespace Qt::StringLiterals;

namespace
{
const QString kService = u"org.kde.kdeconnect"_s;
const QSize kMinimumSize(200, 200);
constexpr int kDragOutMargin = 24;
constexpr int kGhostLifetimeMs = 15000;
constexpr int kSnapGuard = 150; // pixels from the phone's edge within which a dragged window cannot tile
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

int androidMetaState(Qt::KeyboardModifiers modifiers)
{
    return (modifiers & Qt::ShiftModifier ? 0x1 : 0) | (modifiers & Qt::AltModifier ? 0x2 : 0) | (modifiers & Qt::ControlModifier ? 0x1000 : 0)
        | (modifiers & Qt::MetaModifier ? 0x10000 : 0);
}
}

MirrorWindow::MirrorWindow(const MirrorOptions &options)
    : m_options(options)
    , m_plugin(options.deviceId)
    , m_daemonWatcher(kService, QDBusConnection::sessionBus(), QDBusServiceWatcher::WatchForOwnerChange)
    , m_drag(new MirrorDrag(m_plugin, options.deviceId, this))
    , m_dragOut(new MirrorDragOut(m_plugin, this))
{
    // These calls run on the GUI thread: an unresponsive daemon must not freeze the window for the default 25 s each
    m_plugin.setTimeout(3000);
    setWindowTitle(options.label.isEmpty() ? i18n("Phone") : options.label);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setAcceptDrops(true);
    setMinimumSize(kMinimumSize);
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
    connect(m_drag, &MirrorDrag::touch, this, &MirrorWindow::sendTouch);
    connect(m_drag, &MirrorDrag::message, this, &MirrorWindow::flash);
    connect(m_dragOut, &MirrorDragOut::touch, this, &MirrorWindow::sendTouch);
    connect(m_dragOut, &MirrorDragOut::message, this, &MirrorWindow::flash);
    connect(m_dragOut, &MirrorDragOut::touchTaken, this, [this] {
        m_touching = false;
    });
    QDBusConnection::sessionBus().registerObject(u"/MirrorWindow"_s, this, QDBusConnection::ExportScriptableSlots);
    if (isGhost()) {
        QDBusConnection::sessionBus().registerService(ghostService(options.ghostToken));
        m_ghostTimer.setSingleShot(true);
        connect(&m_ghostTimer, &QTimer::timeout, this, &MirrorWindow::dismiss);
        m_ghostTimer.start(kGhostLifetimeMs);
    }

    connect(&m_plugin, &ScreenMirrorDeviceDbusInterface::statusChanged, this, &MirrorWindow::onStatus);
    connect(&m_plugin, &ScreenMirrorDeviceDbusInterface::dragStateChanged, this, &MirrorWindow::onDragState);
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
    m_phoneEdge = m_plugin.phoneEdge().value(); // value() waits for the reply, and is 0 when there is none
    if (appMode() && KWinScript::isWayland() && !m_kwin) {
        m_kwin = std::make_unique<KWinScript>();
        if (KWinScript::isAvailable() && m_kwin->load(m_followPointer, m_phoneEdge, u"/MirrorWindow"_s, u"org.kde.kdeconnect.mirror.window"_s, u"returnToPhone"_s)) {
            m_followPointer = false;
        } else {
            m_hint = i18n("On this desktop, Alt+P sends the app back to the phone (or Ctrl+right click, Move to the phone).");
            m_hintTimer.start(8000);
        }
    }
    if (isGhost()) {
        return; // blank, and following the pointer, until attach()
    }
    m_screenOff = m_plugin.screenOffDefault(appMode() ? u"app"_s : u"screen"_s).value();
    if (!m_options.attachSession.isEmpty()) {
        m_sessionId = std::exchange(m_options.attachSession, {});
        m_sentDisplaySize = {};
    } else {
        m_sentDisplaySize = appMode() ? displaySize() : QSize();
        m_sessionId = m_plugin
                          .startSession(appMode() ? u"app"_s : u"screen"_s,
                                        m_options.packageName,
                                        {{u"width"_s, m_sentDisplaySize.width()}, {u"height"_s, m_sentDisplaySize.height()}, {u"codec"_s, VideoDecoder::preferredCodec()}})
                          .value();
        if (m_sessionId.isEmpty()) {
            endSession(i18n("Could not start mirroring. Is the phone connected, with screen mirroring enabled?"));
            return;
        }
    }
    setMessage(i18n("Starting on your phone…"));
    m_socket.connectToServer(u"kdeconnect-mirror-"_s + m_sessionId);
}

void MirrorWindow::stopSession()
{
    const QString id = std::exchange(m_sessionId, {}); // before the abort: its disconnected() must stay silent
    m_socket.abort();
    if (!id.isEmpty()) {
        m_plugin.stopSession(id);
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
    } else if (state == "moved_to_phone"_L1) {
        // The app was opened on the phone, and left this window's display: nothing would show here any more. Closing stops the
        // session, which the phone kept going until now
        close();
    }
}

QString MirrorWindow::ghostService(const QString &token)
{
    return u"org.kde.kdeconnect.mirror.ghost"_s + token;
}

void MirrorWindow::attach(const QString &sessionId, const QString &packageName, const QString &label)
{
    if (!isGhost()) {
        return;
    }
    m_ghostTimer.stop();
    QDBusConnection::sessionBus().unregisterService(ghostService(m_options.ghostToken));
    m_options.ghostToken.clear();
    m_options.packageName = packageName;
    m_options.label = label;
    m_options.attachSession = sessionId;
    setWindowTitle(label.isEmpty() ? i18n("Phone") : label);
    start();
}

void MirrorWindow::dismiss()
{
    if (isGhost()) {
        close();
    }
}

void MirrorWindow::returnToPhone()
{
    if (isGhost()) {
        return;
    }
    if (!m_sessionId.isEmpty()) {
        m_plugin.returnToPhone(std::exchange(m_sessionId, {}));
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
    if (!appMode() || !m_phoneEdge || !isVisible() || KWinScript::isWayland()) {
        return;
    }
    m_dragTimer.start();
    const QPoint pointer = QCursor::pos();
    const QScreen *screen = QGuiApplication::screenAt(pointer);
    if (!screen) {
        return;
    }
    const QRect r = screen->geometry();
    // How far the pointer is from the phone's edge of its screen, and the point just past that edge
    const QPoint step = m_phoneEdge == Qt::LeftEdge ? QPoint(-1, 0) : m_phoneEdge == Qt::RightEdge ? QPoint(1, 0) : m_phoneEdge == Qt::TopEdge ? QPoint(0, -1) : QPoint(0, 1);
    const QPoint edge = QPoint(step.x() < 0 ? r.left() : step.x() > 0 ? r.right() : pointer.x(), step.y() < 0 ? r.top() : step.y() > 0 ? r.bottom() : pointer.y());
    const int distance = QPoint::dotProduct(edge - pointer, step);
    if (QGuiApplication::screenAt(edge + step)) {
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
    setMinimumSize(lock ? size() : kMinimumSize);
    setMaximumSize(lock ? size() : QSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX));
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
                stopSession();
                endSession(i18n("This computer cannot decode the phone's video."));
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
        const QString error = m_parser.error();
        stopSession();
        endSession(error);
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
            if (!KWinScript::isWayland()) {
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
        if (down) {
            m_dragOut->reset();
        } else if (m_dragOut->release(event->position())) {
            return;
        }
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
        // A little beyond the window, so that a swipe ending at its edge is not taken for a drag out
        m_dragOut->move(m_sessionId, event->position(), !QRectF(rect()).adjusted(-kDragOutMargin, -kDragOutMargin, kDragOutMargin, kDragOutMargin).contains(event->position()));
    }
}

void MirrorWindow::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && !m_touching && m_dragOut->active()) {
        m_dragOut->release(event->position());
        return;
    }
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
        m_drag->enter(mime, event->position(), m_sessionId, !m_sessionId.isEmpty() && !m_frameSize.isEmpty());
    }
}

void MirrorWindow::dragMoveEvent(QDragMoveEvent *event)
{
    event->acceptProposedAction();
    m_drag->move(event->position());
}

void MirrorWindow::dragLeaveEvent(QDragLeaveEvent *event)
{
    QWidget::dragLeaveEvent(event);
    m_drag->leave();
}

void MirrorWindow::dropEvent(QDropEvent *event)
{
    event->acceptProposedAction();
    m_drag->drop(event->position());
}

void MirrorWindow::onDragState(const QString &sessionId, const QString &state, bool accepted)
{
    if (state.startsWith("out_"_L1)) {
        m_dragOut->onState(sessionId, state);
        return;
    }
    if (sessionId == m_sessionId) {
        m_drag->onState(state, accepted);
    }
}

void MirrorWindow::closeEvent(QCloseEvent *event)
{
    m_retryTimer.stop();
    stopSession();
    QWidget::closeEvent(event);
}

#include "moc_mirrorwindow.cpp"
