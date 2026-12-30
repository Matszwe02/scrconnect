/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "mirrorwindow.h"

#include "mirrordrag.h"

#include <KLocalizedString>

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDir>
#include <QKeyEvent>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QScreen>
#include <QWindow>

using namespace Qt::StringLiterals;

namespace
{
const QString kKWin = u"org.kde.KWin"_s;
const QSize kMinimumSize(200, 200);
constexpr int kResizeThrottleMs = 100;
constexpr int kHoverThrottleMs = 16;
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

// Ctrl shortcuts for the phone's text fields: select all, copy, cut, undo
const QHash<int, int> kCtrlKeys{{Qt::Key_A, 29}, {Qt::Key_C, 31}, {Qt::Key_X, 52}, {Qt::Key_Z, 54}};

int androidMetaState(Qt::KeyboardModifiers modifiers)
{
    return (modifiers & Qt::ShiftModifier ? 0x1 : 0) | (modifiers & Qt::AltModifier ? 0x2 : 0) | (modifiers & Qt::ControlModifier ? 0x1000 : 0)
        | (modifiers & Qt::MetaModifier ? 0x10000 : 0);
}

bool isWayland()
{
    return QGuiApplication::platformName().startsWith("wayland"_L1);
}

QString ghostService(const QString &token)
{
    return u"org.kde.kdeconnect.mirror.ghost"_s + token;
}

// KWin 6 scripting API: https://develop.kde.org/docs/plasma/kwin/api/
const char kScript[] = R"(
const pid = %1, edge = %2, viewer = "%4", path = "%5", iface = "%6", method = "%7";
let follow = %3;

function screenAt(p) {
    return workspace.screens.find(s => p.x >= s.geometry.x && p.x < s.geometry.x + s.geometry.width
                                       && p.y >= s.geometry.y && p.y < s.geometry.y + s.geometry.height);
}

function distanceToPhoneEdge(p) {
    const screen = screenAt(p);
    if (!screen) {
        return -1;
    }
    const r = screen.geometry;
    let distance, outside;
    if (edge === 2) {
        distance = p.x - r.x; outside = {x: r.x - 1, y: p.y};
    } else if (edge === 4) {
        distance = r.x + r.width - 1 - p.x; outside = {x: r.x + r.width, y: p.y};
    } else if (edge === 1) {
        distance = p.y - r.y; outside = {x: p.x, y: r.y - 1};
    } else {
        distance = r.y + r.height - 1 - p.y; outside = {x: p.x, y: r.y + r.height};
    }
    return screenAt(outside) ? -1 : distance;
}

function watch(window) {
    if (window.pid !== pid || !window.normalWindow) {
        return;
    }
    if (follow) {
        follow = false;
        const place = () => {
            const cursor = workspace.cursorPos;
            const g = window.frameGeometry;
            window.frameGeometry = {x: Math.round(cursor.x - g.width / 2), y: cursor.y - 12, width: g.width, height: g.height};
            workspace.activeWindow = window;
            workspace.slotWindowMove();
        };
        if (window.frameGeometry.width > 1) {
            place();
        } else {
            const once = () => {
                if (window.frameGeometry.width > 1) {
                    window.frameGeometryChanged.disconnect(once);
                    place();
                }
            };
            window.frameGeometryChanged.connect(once);
        }
    }
    if (edge) {
        let armed = false;
        window.interactiveMoveResizeStarted.connect(() => armed = false);
        window.interactiveMoveResizeStepped.connect(() => {
            const distance = distanceToPhoneEdge(workspace.cursorPos);
            if (distance > 100) {
                armed = true;
            } else if (armed && distance >= 0 && distance <= 1) {
                armed = false;
                callDBus(viewer, path, iface, method);
            }
        });
    }
}

workspace.windowList().forEach(watch);
workspace.windowAdded.connect(watch);
)";
}

MirrorWindow::MirrorWindow(const MirrorOptions &options)
    : m_options(options)
    , m_plugin(options.deviceId)
    , m_daemonWatcher(u"org.kde.kdeconnect"_s, QDBusConnection::sessionBus(), QDBusServiceWatcher::WatchForOwnerChange)
    , m_drag(new MirrorDrag(m_plugin, options.deviceId, this))
    , m_dragOut(new MirrorDragOut(m_plugin, this))
{
    // Short timeout: these calls block the GUI thread
    m_plugin.setTimeout(3000);
    setWindowTitle(options.label.isEmpty() ? i18n("Phone") : options.label);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setAcceptDrops(true);
    setMouseTracking(true);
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
            m_sessionId.clear();
            m_socket.abort();
            endSession(i18n("KDE Connect stopped. This window continues when it is back."));
        } else if (m_ended) {
            start();
        }
    });
    auto setUp = [this](QTimer &timer, int milliseconds, auto onTimeout) {
        timer.setSingleShot(true);
        timer.setInterval(milliseconds);
        timer.callOnTimeout(this, onTimeout);
    };
    setUp(m_retryTimer, 3000, &MirrorWindow::start);
    setUp(m_resizeTimer, 150, [this] {
        if (!appMode()) {
            fitToPicture();
        } else if (std::exchange(m_resizePending, false)) {
            sendDisplaySize();
            m_resizeTimer.start(kResizeThrottleMs);
        }
    });
    setUp(m_staleTimer, 2000, [this] {
        m_stale = false;
        update();
    });
    setUp(m_hoverTimer, kHoverThrottleMs, &MirrorWindow::sendHover);
    setUp(m_hintTimer, 0, [this] {
        m_hint.clear();
        update();
    });
    setUp(m_dragTimer, 500, [this] {
        m_dragArmed = false;
        lockSize(false);
    });

    connect(&m_socket, &QLocalSocket::readyRead, this, &MirrorWindow::readVideo);
    connect(&m_socket, &QLocalSocket::disconnected, this, [this] {
        if (!m_sessionId.isEmpty()) {
            if (!m_image.isNull()) {
                close();
                return;
            }
            endSession(i18n("The phone stopped before showing anything."));
        }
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
        QTimer::singleShot(15000, this, &MirrorWindow::dismiss);
    }

    connect(&m_plugin, &ScreenMirrorDeviceDbusInterface::statusChanged, this, &MirrorWindow::onStatus);
    connect(&m_plugin, &ScreenMirrorDeviceDbusInterface::dragStateChanged, this, [this](const QString &sessionId, const QString &state, bool accepted) {
        if (sessionId == m_sessionId && !state.startsWith("out_"_L1)) {
            m_drag->onState(state, accepted);
        }
    });
}

MirrorWindow::~MirrorWindow()
{
    stopSession();
    if (!m_kwinScript.isEmpty()) {
        QDBusInterface(kKWin, u"/Scripting"_s, u"org.kde.kwin.Scripting"_s).call(QDBus::NoBlock, u"unloadScript"_s, m_kwinScript);
    }
}

bool MirrorWindow::loadKWinScript()
{
    if (!QDBusConnection::sessionBus().interface()->isServiceRegistered(kKWin)) {
        return false;
    }
    m_kwinFile.setFileTemplate(QDir::tempPath() + u"/kdeconnect-mirror-XXXXXX.js"_s);
    if (!m_kwinFile.open()) {
        return false;
    }
    m_kwinFile.write(QString::fromLatin1(kScript)
                         .arg(QCoreApplication::applicationPid())
                         .arg(m_phoneEdge)
                         .arg(m_options.followPointer ? u"true"_s : u"false"_s)
                         .arg(QDBusConnection::sessionBus().baseService(), u"/MirrorWindow"_s, u"org.kde.kdeconnect.mirror.window"_s, u"returnToPhone"_s)
                         .toUtf8());
    m_kwinFile.flush();

    const QString name = u"kdeconnect-mirror-%1"_s.arg(QCoreApplication::applicationPid());
    QDBusInterface scripting(kKWin, u"/Scripting"_s, u"org.kde.kwin.Scripting"_s);
    scripting.call(u"unloadScript"_s, name);
    const QDBusReply<int> id = scripting.call(u"loadScript"_s, m_kwinFile.fileName(), name);
    if (!id.isValid() || id.value() < 0) {
        return false;
    }
    m_kwinScript = name;
    QDBusInterface(kKWin, u"/Scripting/Script%1"_s.arg(id.value()), u"org.kde.kwin.Script"_s).call(u"run"_s);
    return true;
}

void MirrorWindow::start()
{
    stopSession();
    m_ended = false;
    m_parser = Scrcpy::VideoParser();
    m_decoder.close();
    m_image = QImage();
    m_frameSize = {};
    m_phoneEdge = m_plugin.phoneEdge().value();
    if (appMode() && isWayland() && !std::exchange(m_kwinTried, true)) {
        if (loadKWinScript()) {
            m_options.followPointer = false;
        } else {
            flash(i18n("On this desktop, Alt+P sends the app back to the phone (or Ctrl+right click, Move to the phone)."), 8000);
        }
    }
    if (isGhost()) {
        return;
    }
    m_screenOff = false;
    QVariantMap request = std::exchange(m_options.opening, {});
    request.insert(u"codec"_s, VideoDecoder::preferredCodec());
    if (appMode()) {
        m_scale = devicePixelRatioF();
        m_sentDisplaySize = displaySize();
        request.insert(u"width"_s, m_sentDisplaySize.width());
        request.insert(u"height"_s, m_sentDisplaySize.height());
        request.insert(u"dpi"_s, qRound(160 * m_scale)); // 1 dp is 1 logical pixel
    }
    m_sessionId = m_plugin.startSession(appMode() ? u"app"_s : u"screen"_s, m_options.packageName, request).value();
    if (m_sessionId.isEmpty()) {
        endSession(i18n("Could not start mirroring. Is the phone connected, with screen mirroring enabled?"));
        return;
    }
    setMessage(i18n("Starting on your phone…"));
    m_socket.connectToServer(u"kdeconnect-mirror-"_s + m_sessionId);
}

void MirrorWindow::stopSession()
{
    const QString id = std::exchange(m_sessionId, {});
    m_socket.abort();
    if (!id.isEmpty()) {
        m_plugin.stopSession(id);
    }
}

void MirrorWindow::endSession(const QString &message)
{
    m_ended = true;
    m_touching = false;
    m_fingerDown = false;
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
    } else if (state == "screen_off"_L1 || state == "screen_on"_L1) {
        m_hintTimer.stop();
        m_hint = state == "screen_off"_L1 ? i18n("The phone's screen is off. Alt+B turns it on.") : QString();
        update();
    } else if (state == "error"_L1) {
        m_sessionId.clear();
        endSession(i18n("The phone reported an error:\n%1", message));
    } else if (state == "moved_to_phone"_L1) {
        close();
    }
}

void MirrorWindow::takeOver(const QString &packageName, const QString &label, int taskId)
{
    if (!isGhost()) {
        return;
    }
    QDBusConnection::sessionBus().unregisterService(ghostService(m_options.ghostToken));
    m_options.ghostToken.clear();
    m_options.packageName = packageName;
    m_options.label = label;
    m_options.opening = handoffOf(taskId);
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

// X11: an app window dragged to the phone's screen edge goes back to the phone (KWin script on Wayland)
void MirrorWindow::moveEvent(QMoveEvent *event)
{
    QWidget::moveEvent(event);
    if (!appMode() || !m_phoneEdge || !isVisible() || isWayland()) {
        return;
    }
    m_dragTimer.start();
    const QPoint pointer = QCursor::pos();
    const QScreen *screen = QGuiApplication::screenAt(pointer);
    if (!screen) {
        return;
    }
    const QRect r = screen->geometry();
    const QPoint step = m_phoneEdge == Qt::LeftEdge ? QPoint(-1, 0) : m_phoneEdge == Qt::RightEdge ? QPoint(1, 0) : m_phoneEdge == Qt::TopEdge ? QPoint(0, -1) : QPoint(0, 1);
    const QPoint edge = QPoint(step.x() < 0 ? r.left() : step.x() > 0 ? r.right() : pointer.x(), step.y() < 0 ? r.top() : step.y() > 0 ? r.bottom() : pointer.y());
    const int distance = QPoint::dotProduct(edge - pointer, step);
    if (QGuiApplication::screenAt(edge + step)) {
        lockSize(false);
        return;
    }
    // Fixed size near the edge, or the WM's tiling preview stays on screen
    lockSize(distance <= 150);
    if (distance > 100) {
        m_dragArmed = true;
    } else if (m_dragArmed && distance <= 1) {
        returnToPhone();
    }
}

void MirrorWindow::lockSize(bool lock)
{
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
            m_stale = false;
            m_staleTimer.stop();
            appMode() ? requestDisplaySize() : m_resizeTimer.start();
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
        stopSession();
        endSession(m_parser.error());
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
    if (m_stale) {
        return rect();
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
    if (std::exchange(m_options.followPointer, false)) {
        QMetaObject::invokeMethod(this, [this] {
            if (!isWayland()) {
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
    appMode() ? requestDisplaySize() : m_resizeTimer.start();
}

void MirrorWindow::requestDisplaySize()
{
    if (m_resizeTimer.isActive()) {
        m_resizePending = true;
    } else {
        sendDisplaySize();
        m_resizeTimer.start(kResizeThrottleMs);
    }
}

void MirrorWindow::fitToPicture()
{
    if (m_frameSize.isEmpty() || isMaximized() || isFullScreen()) {
        return;
    }
    const QSize size = m_frameSize.scaled(width(), screen() ? int(screen()->availableGeometry().height() * 0.92) : QWIDGETSIZE_MAX, Qt::KeepAspectRatio);
    if (qAbs(size.width() - width()) > 1 || qAbs(size.height() - height()) > 1) {
        resize(size);
    }
}

QSize MirrorWindow::displaySize() const
{
    auto side = [this](int logical) {
        return qBound(240, qRound(logical * m_scale), 4096) & ~1;
    };
    return QSize(side(width()), side(height()));
}

void MirrorWindow::sendDisplaySize()
{
    // The phone may round the size: compare with what was asked last
    if (m_frameSize.isEmpty() || displaySize() == m_sentDisplaySize) {
        return;
    }
    m_sentDisplaySize = displaySize();
    send(Scrcpy::resizeDisplay(m_sentDisplaySize));
    m_stale = true;
    m_staleTimer.start();
}

void MirrorWindow::sendKey(int keycode, bool down, int meta)
{
    send(Scrcpy::injectKeycode(down ? Scrcpy::Android::ActionDown : Scrcpy::Android::ActionUp, keycode, meta));
}

void MirrorWindow::sendTouch(quint8 action, QPointF position)
{
    if (action == Scrcpy::Android::ActionDown || action == Scrcpy::Android::ActionUp) {
        m_fingerDown = action == Scrcpy::Android::ActionDown;
    }
    if (!m_frameSize.isEmpty()) {
        send(Scrcpy::injectTouch(action, framePosition(position), m_frameSize));
    }
}

void MirrorWindow::sendHover()
{
    const auto position = std::exchange(m_hover, std::nullopt);
    if (position && !m_fingerDown) { // with a finger down it would count as a second one
        sendTouch(Scrcpy::Android::ActionHoverMove, *position);
        m_hoverTimer.start();
    }
}

// Left: touch; right: a mouse right click; middle: home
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
    } else if (event->button() == Qt::RightButton && !m_frameSize.isEmpty()) {
        send(Scrcpy::injectTouch(action, framePosition(event->position()), m_frameSize, Scrcpy::Android::ButtonSecondary));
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
    m_hover.reset();
    mouseButton(event, true);
}

void MirrorWindow::mouseMoveEvent(QMouseEvent *event)
{
    if (m_touching) {
        sendTouch(Scrcpy::Android::ActionMove, event->position());
        m_dragOut->move(m_sessionId, event->position(), !QRectF(rect()).adjusted(-24, -24, 24, 24).contains(event->position()));
    } else if (event->buttons() == Qt::NoButton && pictureRect().contains(event->position())) {
        m_hover = event->position();
        if (!m_hoverTimer.isActive()) {
            sendHover();
        }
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
    } else if (mods == (Qt::ControlModifier | Qt::ShiftModifier) && key == Qt::Key_V) {
        // Terminals paste with Ctrl+Shift+V: hand over the clipboard, then send the chord itself.
        if (const QString text = QApplication::clipboard()->text(); !text.isEmpty()) {
            send(Scrcpy::setClipboard(text));
        }
        sendKey(50, true, androidMetaState(mods)); // KEYCODE_V
        sendKey(50, false, androidMetaState(mods));
    } else if ((mods & ~Qt::ShiftModifier) == Qt::ControlModifier && kCtrlKeys.contains(key)) {
        sendKey(kCtrlKeys.value(key), true, androidMetaState(mods));
        sendKey(kCtrlKeys.value(key), false, androidMetaState(mods));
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
        return;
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

void MirrorWindow::closeEvent(QCloseEvent *event)
{
    m_retryTimer.stop();
    stopSession();
    QWidget::closeEvent(event);
}

#include "moc_mirrorwindow.cpp"
