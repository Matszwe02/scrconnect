/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "screenmirrorplugin.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>

#include <KPluginFactory>

#include <core/device.h>
#include <core/filetransferjob.h>

#include "audioplayer.h"
#include "draglimits.h"
#include "plugin_screenmirror_debug.h"
#include "streamrelay.h"

using namespace Qt::StringLiterals;

#define PACKET_TYPE_MIRROR_APPS_REQUEST u"kdeconnect.mirror.apps.request"_s
#define PACKET_TYPE_MIRROR_REQUEST u"kdeconnect.mirror.request"_s
#define PACKET_TYPE_MIRROR_CONTROL u"kdeconnect.mirror.control"_s
#define PACKET_TYPE_MIRROR_STOP u"kdeconnect.mirror.stop"_s
#define PACKET_TYPE_MIRROR_OPEN u"kdeconnect.mirror.open"_s
#define PACKET_TYPE_MIRROR_HANDOFF_RETURN u"kdeconnect.mirror.handoff.return"_s
#define PACKET_TYPE_MIRROR_DRAG u"kdeconnect.mirror.drag"_s
#define PACKET_TYPE_MIRROR_DRAG_STATE u"kdeconnect.mirror.drag.state"_s
#define PACKET_TYPE_MIRROR_DRAG_ITEM u"kdeconnect.mirror.drag.item"_s
#define PACKET_TYPE_MIRROR_STATUS u"kdeconnect.mirror.status"_s
#define PACKET_TYPE_MIRROR_APPS u"kdeconnect.mirror.apps"_s
#define PACKET_TYPE_MIRROR_ICONS u"kdeconnect.mirror.icons"_s
#define PACKET_TYPE_MIRROR_VIDEO u"kdeconnect.mirror.video"_s
#define PACKET_TYPE_MIRROR_AUDIO u"kdeconnect.mirror.audio"_s

K_PLUGIN_CLASS_WITH_JSON(ScreenMirrorPlugin, "kdeconnect_screenmirror.json")

static constexpr qsizetype kMaxControlChunk = 32 * 1024;

namespace
{
// Instead of a session id: what Phone Leap's pointer drags from or onto the phone, with no mirror window involved
const QString kLeapDragId = u"leap"_s;

QString dragOutRoot()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + u"/dragout"_s;
}
}

ScreenMirrorPlugin::~ScreenMirrorPlugin()
{
    const QStringList ids = m_sessions.keys();
    for (const QString &id : ids) {
        destroySession(id, true);
    }
}

QString ScreenMirrorPlugin::dbusPath() const
{
    return QLatin1String("/modules/kdeconnect/devices/%1/screenmirror").arg(device()->id());
}

bool ScreenMirrorPlugin::launchViewer(const QStringList &arguments)
{
    const QString program = StreamRelay::clientProgram(u"kdeconnect-mirror"_s);
    if (program.isEmpty() || !QProcess::startDetached(program, QStringList{u"--device"_s, device()->id()} + arguments)) {
        qCWarning(KDECONNECT_PLUGIN_SCREENMIRROR) << "Cannot start the kdeconnect-mirror viewer";
        return false;
    }
    return true;
}

void ScreenMirrorPlugin::openViewer(bool wholeScreen)
{
    launchViewer(wholeScreen ? QStringList{u"--screen"_s} : QStringList());
}

void ScreenMirrorPlugin::requestApps(const QStringList &iconsFor)
{
    NetworkPacket np(PACKET_TYPE_MIRROR_APPS_REQUEST);
    if (!iconsFor.isEmpty()) {
        np.set(u"icons"_s, iconsFor);
    }
    sendPacket(np);
}

bool ScreenMirrorPlugin::screenOffDefault(const QString &mode) const
{
    return config()->getBool(mode == "app"_L1 ? u"screenOffApps"_s : u"screenOffScreen"_s, false);
}

QString ScreenMirrorPlugin::startSession(const QString &mode, const QString &packageName, const QVariantMap &options)
{
    // Unguessable: the socket name gives access to a live view of the phone
    const QString id = QUuid::createUuid().toString(QUuid::Id128);
    auto *relay = new StreamRelay(u"kdeconnect-mirror-"_s + id, this);
    if (!relay->isListening()) {
        delete relay;
        return {};
    }
    connect(relay, &StreamRelay::clientConnected, this, [this, id](QLocalSocket *viewer) {
        viewerConnected(id, viewer);
    });
    connect(relay, &StreamRelay::closed, this, [this, id] {
        destroySession(id, true);
    });
    m_sessions.insert(id, {relay});

    NetworkPacket np(PACKET_TYPE_MIRROR_REQUEST, {{u"sessionId"_s, id}, {u"mode"_s, mode}, {u"package"_s, packageName}});
    for (const QString &key : {u"width"_s, u"height"_s}) {
        np.set(key, qMax(0, options.value(key).toInt()));
    }
    np.set(u"screenOff"_s, screenOffDefault(mode));
    np.set(u"lockOnClose"_s, config()->getBool(u"lockOnClose"_s, false));
    np.set(u"audio"_s, config()->getBool(u"audio"_s, true));
    if (const QString codec = options.value(u"codec"_s).toString(); !codec.isEmpty()) {
        config()->set(u"codec"_s, codec);
    }
    np.set(u"codec"_s, config()->getString(u"codec"_s, u"h264"_s));
    for (const QString &key : {u"notificationId"_s, u"handoff"_s, u"handoffTaskId"_s}) {
        if (options.contains(key)) {
            np.set(key, options.value(key));
        }
    }
    if (!sendPacket(np)) {
        destroySession(id, false);
        return {};
    }
    return id;
}

void ScreenMirrorPlugin::openNotification(const QString &notificationId, const QString &packageName)
{
    if (const QString open = m_notificationWindows.value(packageName); m_sessions.contains(open)) {
        NetworkPacket np(PACKET_TYPE_MIRROR_OPEN, {{u"sessionId"_s, open}, {u"notificationId"_s, notificationId}, {u"package"_s, packageName}});
        sendPacket(np);
        return;
    }
    const QString id = startSession(u"app"_s, packageName, {{u"notificationId"_s, notificationId}});
    if (!id.isEmpty() && launchViewer({u"--attach"_s, id, u"--app"_s, packageName})) {
        m_notificationWindows.insert(packageName, id);
    } else {
        destroySession(id, true);
    }
}

void ScreenMirrorPlugin::prepareHandoffWindow(int x, int y)
{
    if (!m_ghostToken.isEmpty()) {
        return;
    }
    const QString token = QUuid::createUuid().toString(QUuid::Id128);
    if (launchViewer({u"--ghost"_s, token, u"--handoff"_s, u"%1,%2"_s.arg(x).arg(y)})) {
        m_ghostToken = token; // the window closes by itself if nobody ever attaches to it
    }
}

void ScreenMirrorPlugin::cancelHandoffWindow()
{
    if (const QString token = std::exchange(m_ghostToken, {}); !token.isEmpty()) {
        callGhost(token, u"dismiss"_s, {}, 3);
    }
}

void ScreenMirrorPlugin::callGhost(const QString &token, const QString &method, const QVariantList &arguments, int attemptsLeft)
{
    QDBusMessage call = QDBusMessage::createMethodCall(u"org.kde.kdeconnect.mirror.ghost"_s + token, u"/MirrorWindow"_s, u"org.kde.kdeconnect.mirror.window"_s, method);
    call.setArguments(arguments);
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, token, method, arguments, attemptsLeft] {
        watcher->deleteLater();
        if (watcher->isError() && attemptsLeft > 0) { // the viewer is not up yet
            QTimer::singleShot(100, this, [=, this] {
                callGhost(token, method, arguments, attemptsLeft - 1);
            });
        }
    });
}

void ScreenMirrorPlugin::openHandoffWindow(const QString &packageName, const QString &label, int taskId, int x, int y)
{
    if (const QString token = std::exchange(m_ghostToken, {}); !token.isEmpty()) {
        const QString id = startSession(u"app"_s, packageName, {{u"handoff"_s, true}, {u"handoffTaskId"_s, taskId}});
        callGhost(token, id.isEmpty() ? u"dismiss"_s : u"attach"_s, id.isEmpty() ? QVariantList() : QVariantList{id, packageName, label});
        return;
    }
    const QString id = startSession(u"app"_s, packageName, {{u"handoff"_s, true}, {u"handoffTaskId"_s, taskId}});
    if (!id.isEmpty() && !launchViewer({u"--attach"_s, id, u"--app"_s, packageName, u"--label"_s, label, u"--handoff"_s, u"%1,%2"_s.arg(x).arg(y)})) {
        destroySession(id, true);
    }
}

void ScreenMirrorPlugin::returnToPhone(const QString &sessionId)
{
    if (m_sessions.contains(sessionId)) {
        NetworkPacket np(PACKET_TYPE_MIRROR_HANDOFF_RETURN, {{u"sessionId"_s, sessionId}});
        sendPacket(np);
        destroySession(sessionId, false);
    }
}

bool ScreenMirrorPlugin::beginDrag(const QString &sessionId, const QString &kind, const QString &data, const QString &mimeType)
{
    if (!m_sessions.contains(sessionId) && sessionId != kLeapDragId) {
        return false;
    }
    NetworkPacket np(PACKET_TYPE_MIRROR_DRAG, {{u"sessionId"_s, sessionId}, {u"action"_s, u"begin"_s}, {u"kind"_s, kind}});
    if (kind == "text"_L1) {
        np.set(u"text"_s, data.left(DragLimits::MaxText));
    } else if (kind == "file"_L1) {
        const QFileInfo info(data);
        if (!info.isFile() || !info.isReadable() || info.size() <= 0 || info.size() > DragLimits::MaxFileBytes) {
            return false;
        }
        np.setPayload(QSharedPointer<QFile>::create(data), info.size());
        np.set(u"name"_s, info.fileName());
        np.set(u"mime"_s, mimeType);
    } else {
        return false;
    }
    return sendPacket(np);
}

void ScreenMirrorPlugin::cancelDrag(const QString &sessionId)
{
    if (m_sessions.contains(sessionId) || sessionId == kLeapDragId) {
        NetworkPacket np(PACKET_TYPE_MIRROR_DRAG, {{u"sessionId"_s, sessionId}, {u"action"_s, u"cancel"_s}});
        sendPacket(np);
    }
}

bool ScreenMirrorPlugin::beginDragOut(const QString &sessionId)
{
    if (!m_sessions.contains(sessionId)) {
        return false;
    }
    NetworkPacket np(PACKET_TYPE_MIRROR_DRAG, {{u"sessionId"_s, sessionId}, {u"action"_s, u"out"_s}});
    return sendPacket(np);
}

// Files go to a folder of their own in the cache, where the application they are dropped on can read them for a day. Not the
// temp folder: inside Flatpak that one is private
void ScreenMirrorPlugin::receiveDragItem(const QString &id, const NetworkPacket &np)
{
    const int index = np.get<int>(u"index"_s);
    const int count = np.get<int>(u"count"_s);
    if (np.has(u"text"_s)) {
        deliverDragItem(id, index, count, u"text"_s, np.get<QString>(u"text"_s).left(DragLimits::MaxText));
        return;
    }
    if (!np.hasPayload() || np.payloadSize() > DragLimits::MaxFileBytes) {
        Q_EMIT dragStateChanged(id, u"out_failed"_s, false);
        return;
    }
    const QDir root(dragOutRoot());
    const QDateTime old = QDateTime::currentDateTime().addDays(-1);
    for (const QFileInfo &entry : root.entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot)) {
        if (entry.lastModified() < old) {
            entry.isDir() ? QDir(entry.absoluteFilePath()).removeRecursively() : QFile::remove(entry.absoluteFilePath());
        }
    }
    const QString dir = root.filePath(QUuid::createUuid().toString(QUuid::Id128));
    QString name = QFileInfo(np.get<QString>(u"filename"_s)).fileName();
    if (name.isEmpty() || name == "."_L1 || name == ".."_L1) {
        name = u"file"_s;
    }
    if (!QDir().mkpath(dir)) {
        Q_EMIT dragStateChanged(id, u"out_failed"_s, false);
        return;
    }
    const QString path = dir + u"/"_s + name;
    FileTransferJob *job = np.createPayloadTransferJob(QUrl::fromLocalFile(path));
    connect(job, &KJob::result, this, [this, id, index, count, path](KJob *job) {
        if (job->error()) {
            qCWarning(KDECONNECT_PLUGIN_SCREENMIRROR) << "Receiving what was dragged out of the phone failed:" << job->errorString();
            Q_EMIT dragStateChanged(id, u"out_failed"_s, false);
        } else {
            deliverDragItem(id, index, count, u"file"_s, path);
        }
    });
    job->start();
}

void ScreenMirrorPlugin::deliverDragItem(const QString &id, int index, int count, const QString &kind, const QString &data)
{
    if (id != kLeapDragId) {
        Q_EMIT dragOutItem(id, index, count, kind, data);
        return;
    }
    if (kind == "text"_L1) {
        QDir().mkpath(dragOutRoot());
        QFile file(dragOutRoot() + u"/text-"_s + QUuid::createUuid().toString(QUuid::Id128));
        if (file.open(QIODevice::WriteOnly) && file.write(data.toUtf8()) >= 0) {
            file.close();
            launchViewer({u"--carry-text"_s, file.fileName()});
        }
        return;
    }
    if (m_leapFiles.contains(index)) {
        m_leapFiles.clear(); // an earlier drag never got all of its files
    }
    m_leapFiles.insert(index, data);
    if (m_leapFiles.size() >= count) {
        launchViewer(QStringList{u"--carry"_s, u"--"_s} + m_leapFiles.values());
        m_leapFiles.clear();
    }
}

int ScreenMirrorPlugin::phoneEdge() const
{
    const KdeConnectPlugin *share = device()->plugin(u"kdeconnect_shareinputdevices"_s);
    return share ? share->config()->getInt(u"edge"_s, Qt::LeftEdge) : 0;
}

void ScreenMirrorPlugin::stopSession(const QString &sessionId)
{
    destroySession(sessionId, true);
}

void ScreenMirrorPlugin::destroySession(const QString &id, bool notifyPhone)
{
    const Session s = m_sessions.take(id);
    if (!s.video) {
        return;
    }
    m_notificationWindows.removeIf([&id](const auto &it) {
        return it.value() == id;
    });
    if (notifyPhone) {
        NetworkPacket np(PACKET_TYPE_MIRROR_STOP, {{u"sessionId"_s, id}});
        sendPacket(np);
    }
    delete s.audio;
    s.video->disconnect(this);
    s.video->deleteLater(); // this may run inside one of its signals
}

void ScreenMirrorPlugin::receivePacket(const NetworkPacket &np)
{
    const QString id = np.get<QString>(u"sessionId"_s);
    const auto s = m_sessions.find(id);
    auto json = [&np](const QString &list) {
        return QString::fromUtf8(QJsonDocument::fromVariant(np.get<QVariantList>(list)).toJson(QJsonDocument::Compact));
    };
    if (np.type() == PACKET_TYPE_MIRROR_STATUS) {
        const QString state = np.get<QString>(u"state"_s);
        Q_EMIT statusChanged(id, state, np.get<QString>(u"message"_s));
        // moved_to_phone: the session goes on until the viewer stops it, so that it does not show mirroring ended first
        if (s != m_sessions.end() && !state.startsWith("screen_"_L1) && state != "moved_to_phone"_L1) {
            destroySession(id, false);
        }
    } else if (np.type() == PACKET_TYPE_MIRROR_DRAG_STATE) {
        Q_EMIT dragStateChanged(id, np.get<QString>(u"state"_s), np.get<bool>(u"accepted"_s, false));
    } else if (np.type() == PACKET_TYPE_MIRROR_DRAG_ITEM) {
        if (s != m_sessions.end() || id == kLeapDragId) {
            receiveDragItem(id, np);
        }
    } else if (np.type() == PACKET_TYPE_MIRROR_APPS) {
        Q_EMIT appsReceived(json(u"apps"_s));
    } else if (np.type() == PACKET_TYPE_MIRROR_ICONS) {
        Q_EMIT iconsReceived(json(u"icons"_s));
    } else if (s == m_sessions.end() || !np.payload()) {
        return;
    } else if (np.type() == PACKET_TYPE_MIRROR_VIDEO) {
        s->video->setSource(np.payload());
    } else if (np.type() == PACKET_TYPE_MIRROR_AUDIO) {
        if (!s->audio) {
            s->audio = new AudioPlayer(np.payload(), this);
        }
    }
}

void ScreenMirrorPlugin::viewerConnected(const QString &id, QLocalSocket *socket)
{
    auto relayControl = [this, id, socket] {
        // Packets, not a payload: a payload ends as soon as its source has nothing to read
        const QByteArray bytes = socket->readAll();
        for (qsizetype offset = 0; offset < bytes.size(); offset += kMaxControlChunk) {
            NetworkPacket np(PACKET_TYPE_MIRROR_CONTROL, {{u"sessionId"_s, id}, {u"data"_s, QString::fromLatin1(bytes.mid(offset, kMaxControlChunk).toBase64())}});
            sendPacket(np);
        }
    };
    connect(socket, &QLocalSocket::readyRead, this, relayControl);
    relayControl(); // sent before the connection above existed
}

#include "moc_screenmirrorplugin.cpp"
#include "screenmirrorplugin.moc"
