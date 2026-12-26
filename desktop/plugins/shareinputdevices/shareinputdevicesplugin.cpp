/**
 * SPDX-FileCopyrightText: 2024 David Redondo <kde@david-redondo.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
#include "shareinputdevicesplugin.h"

#include "inputcapturesession.h"
#include "plugin_shareinputdevices_debug.h"
#ifdef HAVE_X11_BACKEND
#include "x11inputcapture.h"
#endif

#include <core/daemon.h>
#include <core/device.h>

#include <KLocalizedString>
#include <KPluginFactory>

#include <QDBusConnection>
#include <QElapsedTimer>
#include <QMimeDatabase>
#include <QPointF>
#include <QUrl>

#include <linux/input-event-codes.h>

using namespace Qt::StringLiterals;

#define PACKET_TYPE_MOUSEPAD_REQUEST u"kdeconnect.mousepad.request"_s
#define PACKET_TYPE_SHAREINPUTDEVICES u"kdeconnect.shareinputdevices"_s
#define PACKET_TYPE_SHAREINPUTDEVICES_REQUEST u"kdeconnect.shareinputdevices.request"_s

QMap<int, int> specialKeysMap = {
    // 0,              // Invalid
    {Qt::Key_Backspace, 1},
    {Qt::Key_Tab, 2},
    // XK_Linefeed,    // 3
    {Qt::Key_Left, 4},
    {Qt::Key_Up, 5},
    {Qt::Key_Right, 6},
    {Qt::Key_Down, 7},
    {Qt::Key_PageUp, 8},
    {Qt::Key_PageDown, 9},
    {Qt::Key_Home, 10},
    {Qt::Key_End, 11},
    {Qt::Key_Return, 12},
    {Qt::Key_Enter, 12},
    {Qt::Key_Delete, 13},
    {Qt::Key_Escape, 14},
    {Qt::Key_SysReq, 15},
    {Qt::Key_ScrollLock, 16},
    // 0,              // 17
    // 0,              // 18
    // 0,              // 19
    // 0,              // 20
    {Qt::Key_F1, 21},
    {Qt::Key_F2, 22},
    {Qt::Key_F3, 23},
    {Qt::Key_F4, 24},
    {Qt::Key_F5, 25},
    {Qt::Key_F6, 26},
    {Qt::Key_F7, 27},
    {Qt::Key_F8, 28},
    {Qt::Key_F9, 29},
    {Qt::Key_F10, 30},
    {Qt::Key_F11, 31},
    {Qt::Key_F12, 32},
};

K_PLUGIN_CLASS_WITH_JSON(ShareInputDevicesPlugin, "kdeconnect_shareinputdevices.json")

// Carries a drag from this computer onto the phone: once the phone has the content, a press there starts its own drag
class PhoneDrag : public QObject
{
    Q_OBJECT
public:
    PhoneDrag(const Device *device, QObject *parent)
        : QObject(parent)
        , m_device(device)
    {
        m_timeout.setSingleShot(true);
        connect(&m_timeout, &QTimer::timeout, this, [this] {
            if (m_state == State::Pressed) { // Android only takes a drop after a short dwell
                m_state = State::Dropped;
                m_timeout.start(kResultMs);
                Q_EMIT press(false);
                return;
            }
            if (m_state == State::Waiting || m_state == State::Preparing) {
                share();
                leave();
            }
            reset();
        });
    }

    void take(const QStringList &files, const QString &text)
    {
        reset();
        m_files = files;
        m_text = text;
        m_state = State::Waiting;
        m_timeout.start(kTakeOverMs);
    }

    void phoneReady()
    {
        if (m_state != State::Waiting) {
            return;
        }
        bool sent = false;
        if (KdeConnectPlugin *mirror = m_device->plugin(u"kdeconnect_screenmirror"_s)) {
            connect(mirror, SIGNAL(dragStateChanged(QString, QString, bool)), this, SLOT(onDragState(QString, QString, bool)), Qt::UniqueConnection);
            const bool file = !m_files.isEmpty();
            const QString data = file ? m_files.constFirst() : m_text;
            QMetaObject::invokeMethod(mirror,
                                      "beginDrag",
                                      Q_RETURN_ARG(bool, sent),
                                      Q_ARG(QString, kSessionId),
                                      Q_ARG(QString, file ? u"file"_s : u"text"_s),
                                      Q_ARG(QString, data),
                                      Q_ARG(QString, file ? QMimeDatabase().mimeTypeForFile(data).name() : QString()));
        }
        if (!sent) {
            qCWarning(KDECONNECT_PLUGIN_SHAREINPUTDEVICES) << "Cannot send what is dragged: it needs screen mirroring and a readable file of a limited size";
            share();
            reset();
            return;
        }
        m_state = State::Preparing;
        m_timeout.start(kPrepareMs);
    }

    // True when the button must not be forwarded to the phone as it is
    bool button(bool pressed)
    {
        if (m_state == State::Waiting || m_state == State::Preparing) {
            m_released = m_released || !pressed;
            return true;
        }
        if (m_state == State::Pressed && !pressed) {
            m_timeout.start(qMax<qint64>(0, kDwellMs - m_pressedFor.elapsed()));
            return true;
        }
        return false;
    }

    void leave()
    {
        if (m_state == State::Preparing) {
            if (KdeConnectPlugin *mirror = m_device->plugin(u"kdeconnect_screenmirror"_s)) {
                QMetaObject::invokeMethod(mirror, "cancelDrag", Q_ARG(QString, kSessionId));
            }
        }
        if (m_state == State::Waiting || m_state == State::Preparing) {
            reset();
        }
    }

Q_SIGNALS:
    void press(bool pressed);

private Q_SLOTS:
    void onDragState(const QString &sessionId, const QString &state, bool accepted)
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
                Q_EMIT press(false);
            } else if (!accepted) {
                share();
            }
            reset();
        }
    }

private:
    static inline const QString kSessionId = u"shared"_s;
    static constexpr int kDwellMs = 500;
    static constexpr int kTakeOverMs = 5000;
    static constexpr int kPrepareMs = 90000;
    static constexpr int kResultMs = 5000;

    enum class State { None, Waiting, Preparing, Pressed, Dropped };

    // Fallback: send the files as plain shares
    void share()
    {
        if (KdeConnectPlugin *sharePlugin = m_device->plugin(u"kdeconnect_share"_s)) {
            for (const QString &path : std::as_const(m_files)) {
                QMetaObject::invokeMethod(sharePlugin, "shareUrl", Q_ARG(QString, QUrl::fromLocalFile(path).toString()));
            }
        }
    }

    void reset()
    {
        m_timeout.stop();
        m_state = State::None;
        m_released = false;
        m_files.clear();
        m_text.clear();
    }

    const Device *m_device;
    State m_state = State::None;
    QStringList m_files;
    QString m_text;
    bool m_released = false;
    QElapsedTimer m_pressedFor;
    QTimer m_timeout;
};

ShareInputDevicesPlugin::ShareInputDevicesPlugin(QObject *parent, const QVariantList &args)
    : KdeConnectPlugin(parent, args)
{
#ifdef HAVE_X11_BACKEND
    if (auto *x11 = new X11InputCapture(this); x11->isValid()) {
        m_inputCaptureSession = x11;
    } else {
        delete x11;
    }
#endif
    if (!m_inputCaptureSession) {
        m_inputCaptureSession = new InputCaptureSession(this);
    }
    m_phoneDrag = new PhoneDrag(device(), this);
    connect(m_inputCaptureSession, &InputCaptureBackend::dragTaken, m_phoneDrag, &PhoneDrag::take);
    connect(m_phoneDrag, &PhoneDrag::press, this, [this](bool pressed) {
        sendInput({{u"button"_s, BTN_LEFT}, {u"pressed"_s, pressed}});
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::started, this, [this](const QLine &barrier, const QPointF &delta) {
        m_activatedBarrier = barrier;
        m_shellInput = false;
        m_watchdog.start();
        // "modded" and "along" (0..1) are for this fork's phone app
        const bool horizontal = barrier.dx() != 0;
        const double length = horizontal ? barrier.dx() : barrier.dy();
        const double along = length ? (horizontal ? delta.x() : delta.y()) / length : 0.5;
        NetworkPacket packet(PACKET_TYPE_SHAREINPUTDEVICES_REQUEST,
                             {{u"exitEdge"_s, configuredEdge()}, {u"deltax"_s, delta.x()}, {u"deltay"_s, delta.y()}, {u"along"_s, along}, {u"modded"_s, true}});
        sendPacket(packet);
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::mouseMove, this, [this](double x, double y) {
        sendInput({{u"dx"_s, x * m_pointerSpeed}, {u"dy"_s, y * m_pointerSpeed}});
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::mouseButton, this, [this](int button, bool pressed) {
        if (button == BTN_LEFT && m_phoneDrag->button(pressed)) {
            return;
        }
        QVariantMap input;
        if (m_shellInput) {
            input = {{u"button"_s, button}, {u"pressed"_s, pressed}};
        } else if (button == BTN_LEFT) {
            // mousepad only supports separate press and release for left click currently, so send event on release even though not entirely correct
            input.insert(pressed ? u"singlehold"_s : u"singlerelease"_s, true);
        } else if (button == BTN_RIGHT && pressed) {
            input.insert(u"rightclick"_s, true);
        } else if (button == BTN_MIDDLE) {
            input.insert(u"middleclick"_s, true);
        }
        sendInput(input);
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::scrollDelta, this, [this](double x, double y) {
        // scrollDirection in kdeconnect is inverted compared to what we get here
        sendInput({{u"scroll"_s, true}, {u"dx"_s, x}, {u"dy"_s, y}});
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::scrollDiscrete, this, [this](int x, int y) {
        constexpr auto anglePer120Step = 15 / 120.0;
        QVariantMap input{{u"scroll"_s, true}, {u"dx"_s, x * anglePer120Step}, {u"dy"_s, -y * anglePer120Step}};
        if (m_shellInput) { // wheel notches, positive = right / up
            input.insert(u"wheelX"_s, x / 120.0);
            input.insert(u"wheelY"_s, -y / 120.0);
        }
        sendInput(input);
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::keyEvent, this, [this](int evdev, bool pressed) {
        if (m_shellInput) {
            sendInput({{u"evdev"_s, evdev}, {u"pressed"_s, pressed}});
        }
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::unavailable, this, [this] {
        Daemon::instance()->sendSimpleNotification(u"error"_s,
                                                   i18n("Share input devices"),
                                                   i18n("This desktop does not let applications capture the pointer at the screen edge (it needs "
                                                        "the InputCapture portal: Plasma 6.1 or GNOME 45 and newer, or an X11 session)."),
                                                   u"dialog-input-devices"_s);
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::escapeRequested, this, &ShareInputDevicesPlugin::giveBack);
    m_watchdog.setSingleShot(true);
    m_watchdog.setInterval(5000); // the phone sends a packet every second while it holds the pointer
    connect(&m_watchdog, &QTimer::timeout, this, [this] {
        if (m_inputCaptureSession->isActive()) {
            qCWarning(KDECONNECT_PLUGIN_SHAREINPUTDEVICES) << "The phone went silent, taking the pointer back";
            giveBack();
        }
    });
    connect(m_inputCaptureSession, &InputCaptureBackend::key, this, [this](Qt::Key key, Qt::KeyboardModifiers modifiers, const QString &text) {
        if (key == Qt::Key_Backtab) {
            key = Qt::Key_Tab;
            modifiers |= Qt::ShiftModifier;
        }
        if (key == Qt::Key_X && modifiers == Qt::AltModifier) {
            giveBack();
        } else if (!m_shellInput) {
            sendInput({
                {u"key"_s, text},
                {u"specialKey"_s, specialKeysMap.value(key)},
                {u"shift"_s, static_cast<bool>(modifiers & Qt::ShiftModifier)},
                {u"ctrl"_s, static_cast<bool>(modifiers & Qt::ControlModifier)},
                {u"alt"_s, static_cast<bool>(modifiers & Qt::AltModifier)},
                {u"super"_s, static_cast<bool>(modifiers & Qt::MetaModifier)},
            });
        }
    });

    auto applyConfig = [this] {
        m_inputCaptureSession->setBarrierEdge(configuredEdge());
        m_pointerSpeed = qBound(25, config()->getInt(u"pointerSpeed"_s, 100), 400) / 100.0;
    };
    applyConfig();
    connect(config(), &KdeConnectPluginConfig::configChanged, this, applyConfig);
}

void ShareInputDevicesPlugin::giveBack()
{
    m_watchdog.stop();
    m_phoneDrag->leave();
    m_inputCaptureSession->release(QPointF(m_activatedBarrier.p1() + m_activatedBarrier.p2()) / 2);
    m_shellInput = false;
    NetworkPacket packet(u"kdeconnect.shareinputdevices.leave"_s);
    sendPacket(packet);
}

// "sharedInput" marks this fork's shared input for its phone app
void ShareInputDevicesPlugin::sendInput(QVariantMap input)
{
    input.insert(u"sharedInput"_s, true);
    NetworkPacket packet(PACKET_TYPE_MOUSEPAD_REQUEST, input);
    sendPacket(packet);
}

Qt::Edge ShareInputDevicesPlugin::configuredEdge() const
{
    return static_cast<Qt::Edge>(config()->getInt(u"edge"_s, Qt::LeftEdge));
}

void ShareInputDevicesPlugin::receivePacket(const NetworkPacket &np)
{
    if (np.type() == PACKET_TYPE_SHAREINPUTDEVICES) {
        if (m_watchdog.isActive()) {
            m_watchdog.start();
        }
        if (np.get<bool>(u"shellInput"_s)) {
            m_shellInput = true;
            m_phoneDrag->phoneReady();
        }
        if (np.get<QString>(u"reason"_s) == "needs_setup"_L1 && !std::exchange(m_setupNotified, true)) {
            Daemon::instance()->sendSimpleNotification(u"notification"_s,
                                                       device()->name(),
                                                       i18n("The phone cannot take the pointer yet: finish the ADB setup on the phone (SCR Connect, this computer, Screen mirroring), "
                                                            "or enable the Mouse receiver (accessibility) of SCR Connect there."),
                                                       u"input-mouse"_s);
        }
        // Only while captured: the phone repeats its release, and late input may follow one
        if (np.has(u"releaseDeltax"_s) && m_inputCaptureSession->isActive()) {
            m_shellInput = false;
            m_phoneDrag->leave();
            m_lastReleasePosition = m_activatedBarrier.p1()
                + (np.has(u"releaseAlong"_s) ? QPointF(m_activatedBarrier.p2() - m_activatedBarrier.p1()) * np.get<double>(u"releaseAlong"_s)
                                             : QPointF(np.get<double>(u"releaseDeltax"_s), np.get<double>(u"releaseDeltay"_s)));
            m_inputCaptureSession->release(m_lastReleasePosition);
        }
        // Dragged out of the phone with the button held: its front app opens as a mirror window
        if (KdeConnectPlugin *mirror = device()->plugin(u"kdeconnect_screenmirror"_s)) {
            const int x = m_lastReleasePosition.x(), y = m_lastReleasePosition.y();
            if (np.has(u"handoffGhost"_s)) {
                QMetaObject::invokeMethod(mirror, "prepareHandoffWindow", Q_ARG(int, x), Q_ARG(int, y));
            }
            if (np.has(u"handoffNone"_s)) {
                QMetaObject::invokeMethod(mirror, "cancelHandoffWindow");
            }
            if (np.has(u"handoffPackage"_s)) {
                QMetaObject::invokeMethod(mirror,
                                          "openHandoffWindow",
                                          Q_ARG(QString, np.get<QString>(u"handoffPackage"_s)),
                                          Q_ARG(QString, np.get<QString>(u"handoffLabel"_s)),
                                          Q_ARG(int, np.get<int>(u"handoffTaskId"_s)),
                                          Q_ARG(int, x),
                                          Q_ARG(int, y));
            }
        }
    }
}

QString ShareInputDevicesPlugin::dbusPath() const
{
    return QLatin1String("/modules/kdeconnect/devices/%1/shareinputdevices").arg(device()->id());
}

#include "shareinputdevicesplugin.moc"
