/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "webcamplugin.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSize>
#include <QTimer>
#include <QUuid>

#include <KLocalizedString>
#include <KPluginFactory>

#include <core/daemon.h>
#include <core/device.h>

#include "../screenmirror/streamrelay.h"

using namespace Qt::StringLiterals;

K_PLUGIN_CLASS_WITH_JSON(WebcamPlugin, "kdeconnect_webcam.json")

WebcamPlugin::WebcamPlugin(QObject *parent, const QVariantList &args)
    : KdeConnectPlugin(parent, args)
{
    connect(config(), &KdeConnectPluginConfig::configChanged, this, &WebcamPlugin::restartHelper);
    NetworkPacket np(u"kdeconnect.webcam.cameras.request"_s);
    sendPacket(np);
}

WebcamPlugin::~WebcamPlugin()
{
    for (const QString &id : m_streams.keys()) {
        destroyStream(id, true);
    }
    stopHelper();
}

QString WebcamPlugin::dbusPath() const
{
    return QLatin1String("/modules/kdeconnect/devices/%1/webcam").arg(device()->id());
}

bool WebcamPlugin::virtualCamerasReady() const
{
    const QDir sys(u"/sys/class/video4linux"_s);
    for (const QString &entry : sys.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile name(sys.filePath(entry + u"/name"_s));
        if (name.open(QIODevice::ReadOnly) && name.readAll().trimmed() == "Phone front camera") {
            return true;
        }
    }
    return false;
}

void WebcamPlugin::setupVirtualCameras()
{
    if (findChild<QProcess *>(u"setup"_s)) {
        return;
    }
    auto *setup = new QProcess(this);
    setup->setObjectName(u"setup"_s);
    auto done = [this, setup](bool ok) {
        setup->deleteLater();
        const QString flatpak = u"flatpak run --command=/app/run.sh %1 kdeconnect-webcam --setup-script | sudo sh"_s.arg(qEnvironmentVariable("FLATPAK_ID"));
        const QString failure = i18n(
            "The virtual cameras could not be set up. They need the v4l2loopback kernel module (package v4l2loopback-dkms, v4l2loopback or "
            "linux-modules-extra; with Secure Boot it must be signed) and administrator rights.");
        Daemon::instance()->sendSimpleNotification(u"notification"_s,
                                                   i18n("Camera sharing"),
                                                   ok ? i18n("The virtual cameras are ready.")
                                                      : QFile::exists(u"/.flatpak-info"_s)
                                                      ? failure + u' ' + i18n("Or run in a terminal: %1", flatpak)
                                                      : failure + u' ' + i18n("Without a password dialog, run \"sudo kdeconnect-webcam --setup\"."),
                                                   u"camera-web"_s);
        Q_EMIT virtualCamerasChanged();
        startHelper();
    };
    connect(setup, &QProcess::finished, this, [done](int code, QProcess::ExitStatus status) {
        done(status == QProcess::NormalExit && code == 0);
    });
    connect(setup, &QProcess::errorOccurred, this, [done](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            done(false); // finished() does not come then
        }
    });
    stopHelper();
    setup->start(StreamRelay::clientProgram(u"kdeconnect-webcam"_s), {u"--setup"_s});
}

void WebcamPlugin::stopHelper()
{
    if (m_helper) {
        m_helper->disconnect(this);
        m_helper->terminate();
        if (!m_helper->waitForFinished(2000)) {
            m_helper->kill();
        }
        delete std::exchange(m_helper, nullptr);
    }
}

void WebcamPlugin::restartHelper()
{
    if (m_streams.isEmpty()) {
        startHelper();
    } else {
        m_restartPending = true;
    }
}

void WebcamPlugin::startHelper()
{
    stopHelper();
    m_restartPending = false;
    QJsonArray cameras;
    for (const QString &facing : {u"front"_s, u"back"_s}) {
        // The first camera facing that way, at the size nearest to 720p
        const auto found = std::find_if(m_cameras.cbegin(), m_cameras.cend(), [&facing](const QJsonValue &c) {
            return c["facing"_L1].toString() == facing;
        });
        if (found != m_cameras.cend()) {
            const QJsonObject camera = found->toObject();
            const QJsonArray sizes = camera.value("sizes"_L1).toArray();
            const auto distance = [](const QJsonValue &s) { return std::abs(s[0].toInt() - 1280) + std::abs(s[1].toInt() - 720); };
            const auto nearest = std::min_element(sizes.begin(), sizes.end(), [&](const QJsonValue &a, const QJsonValue &b) { return distance(a) < distance(b); });
            const QSize best = nearest == sizes.end() ? QSize(1280, 720) : QSize((*nearest)[0].toInt(), (*nearest)[1].toInt());
            cameras.append(QJsonObject{
                {u"id"_s, camera.value("id"_L1)},
                {u"device"_s, u"Phone %1 camera"_s.arg(facing)},
                {u"label"_s, i18n("%1 %2 camera", device()->name(), facing)},
                {u"width"_s, best.width()},
                {u"height"_s, best.height()},
                {u"rotation"_s, config()->getInt(facing + u"Rotation"_s, 0)},
                {u"mirror"_s, config()->getBool(facing + u"Mirror"_s, false)},
            });
        }
    }
    const QString program = StreamRelay::clientProgram(u"kdeconnect-webcam"_s);
    if (cameras.isEmpty() || program.isEmpty()) {
        return;
    }
    m_helper = new QProcess(this);
    m_helper->setProcessChannelMode(QProcess::ForwardedChannels);
    connect(m_helper, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if ((status == QProcess::CrashExit || code != 0) && ++m_crashes <= 5) {
            QTimer::singleShot(3000, this, &WebcamPlugin::startHelper);
        }
    });
    m_helper->start(program,
                    {u"--device"_s,
                     device()->id(),
                     u"--backend"_s,
                     config()->getString(u"backend"_s, u"auto"_s),
                     u"--cameras"_s,
                     QString::fromUtf8(QJsonDocument(cameras).toJson(QJsonDocument::Compact))});
}

QString WebcamPlugin::startStream(const QString &cameraId, int width, int height, const QString &codec)
{
    const QString id = QUuid::createUuid().toString(QUuid::Id128);
    auto *relay = new StreamRelay(u"kdeconnect-webcam-"_s + id, this);
    if (!relay->isListening()) {
        delete relay;
        return {};
    }
    connect(relay, &StreamRelay::closed, this, [this, id] {
        destroyStream(id, true);
    });
    m_streams.insert(id, relay);
    NetworkPacket np(u"kdeconnect.webcam.start"_s,
                     {{u"streamId"_s, id}, {u"cameraId"_s, cameraId}, {u"width"_s, width}, {u"height"_s, height}, {u"codec"_s, codec}});
    if (!sendPacket(np)) {
        destroyStream(id, false);
        return {};
    }
    return id;
}

void WebcamPlugin::stopStream(const QString &streamId)
{
    destroyStream(streamId, true);
}

void WebcamPlugin::destroyStream(const QString &id, bool notifyPhone)
{
    StreamRelay *relay = m_streams.take(id);
    if (!relay) {
        return;
    }
    if (notifyPhone) {
        NetworkPacket np(u"kdeconnect.webcam.stop"_s, {{u"streamId"_s, id}});
        sendPacket(np);
    }
    relay->disconnect(this);
    relay->deleteLater(); // this may run inside one of its signals
    if (m_streams.isEmpty() && m_restartPending) {
        QTimer::singleShot(0, this, &WebcamPlugin::startHelper);
    }
}

void WebcamPlugin::receivePacket(const NetworkPacket &np)
{
    const QString id = np.get<QString>(u"streamId"_s);
    if (np.type() == "kdeconnect.webcam.cameras"_L1) {
        m_cameras = QJsonArray::fromVariantList(np.get<QVariantList>(u"cameras"_s));
        m_crashes = 0;
        restartHelper();
    } else if (np.type() == "kdeconnect.webcam.status"_L1) {
        const QString state = np.get<QString>(u"state"_s);
        const QString message = np.get<QString>(u"message"_s);
        Q_EMIT statusChanged(id, state, message);
        destroyStream(id, false);
        if (state == "error"_L1 && message != std::exchange(m_lastError, message)) {
            Daemon::instance()->sendSimpleNotification(u"notification"_s,
                                                       i18n("Camera sharing"),
                                                       i18n("%1 could not start its camera: %2", device()->name(), message),
                                                       u"camera-web"_s);
        }
    } else if (StreamRelay *relay = m_streams.value(id); relay && np.type() == "kdeconnect.webcam.video"_L1 && np.payload()) {
        relay->setSource(np.payload());
        m_lastError.clear();
    }
}

#include "moc_webcamplugin.cpp"
#include "webcamplugin.moc"
