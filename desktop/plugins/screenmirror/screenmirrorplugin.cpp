/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "screenmirrorplugin.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QProcess>
#include <QTimer>
#include <QUuid>
#include <QtEndian>

#include <KPluginFactory>

#include <core/device.h>
#include <core/filetransferjob.h>

#include "scrcpyprotocol.h"
#include "plugin_screenmirror_debug.h"
#include "streamrelay.h"

using namespace Qt::StringLiterals;

K_PLUGIN_CLASS_WITH_JSON(ScreenMirrorPlugin, "kdeconnect_screenmirror.json")

// Pipes the phone's PCM to kdeconnect-audio, restarted when the audio backend crashes
class AudioPlayer : public QObject
{
public:
    AudioPlayer(const QSharedPointer<QIODevice> &stream, QObject *parent)
        : QObject(parent)
        , m_stream(stream)
    {
        connect(stream.data(), &QIODevice::readyRead, this, &AudioPlayer::read);
        read();
    }

    ~AudioPlayer() override
    {
        m_stream->disconnect(this);
        m_stream->close();
        if (m_helper && m_helper->state() == QProcess::NotRunning) {
            delete m_helper;
        } else if (m_helper) {
            m_helper->disconnect(this);
            m_helper->setParent(nullptr);
            connect(m_helper, &QProcess::finished, m_helper, &QObject::deleteLater);
            QTimer::singleShot(2000, m_helper, &QProcess::kill);
            m_helper->closeWriteChannel();
        }
    }

private:
    void startHelper()
    {
        const QString program = StreamRelay::clientProgram(u"kdeconnect-audio"_s);
        if (program.isEmpty()) {
            return;
        }
        m_helper = new QProcess(this);
        m_helper->setProcessChannelMode(QProcess::ForwardedChannels);
        connect(m_helper, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            if ((status == QProcess::CrashExit || code != 0) && m_raw && ++m_crashes <= 5) {
                QTimer::singleShot(1000, this, &AudioPlayer::startHelper);
            }
            std::exchange(m_helper, nullptr)->deleteLater();
        });
        m_helper->start(program, {});
    }

    void read()
    {
        m_buffer += m_stream->readAll();
        if (!m_started) {
            if (m_buffer.size() < 4) {
                return;
            }
            m_started = true;
            m_raw = m_buffer.startsWith(QByteArray("\0raw", 4));
            if (m_raw) {
                startHelper();
            }
            m_buffer.remove(0, 4);
        }
        while (m_buffer.size() >= 12) {
            const qsizetype size = qFromBigEndian<quint32>(m_buffer.constData() + 8);
            m_raw = m_raw && size <= (1 << 20);
            if (!m_raw) {
                m_buffer.clear();
                return;
            }
            if (m_buffer.size() < 12 + size) {
                return;
            }
            // Dropped while the helper restarts; at most ~1.4 s is buffered
            if (m_helper && m_helper->state() == QProcess::Running && m_helper->bytesToWrite() < (1 << 18)) {
                m_helper->write(m_buffer.constData() + 12, size);
            }
            m_buffer.remove(0, 12 + size);
        }
    }

    QSharedPointer<QIODevice> m_stream;
    QByteArray m_buffer;
    bool m_started = false;
    bool m_raw = false;
    int m_crashes = 0;
    QProcess *m_helper = nullptr;
};

namespace
{
constexpr qsizetype kMaxControlChunk = 32 * 1024;

// Session id of Share input devices drags, which have no mirror window
const QString kSharedDragId = u"shared"_s;

QString dragOutRoot()
{
    // Not CacheLocation: in Flatpak other apps, such as browsers, cannot read it
    return QDir::homePath() + u"/.cache/scrconnect/dragout"_s;
}
}

ScreenMirrorPlugin::~ScreenMirrorPlugin()
{
    for (const QString &id : m_sessions.keys()) {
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
    send(u"kdeconnect.mirror.apps.request"_s, iconsFor.isEmpty() ? QVariantMap() : QVariantMap{{u"icons"_s, iconsFor}});
}

QString ScreenMirrorPlugin::startSession(const QString &mode, const QString &packageName, const QVariantMap &options)
{
    // Unguessable: the socket gives access to the phone's screen
    const QString id = QUuid::createUuid().toString(QUuid::Id128);
    auto *relay = new StreamRelay(u"kdeconnect-mirror-"_s + id, this);
    if (!relay->isListening()) {
        delete relay;
        return {};
    }
    connect(relay, &StreamRelay::clientConnected, this, [this, id](QLocalSocket *viewer) {
        auto relayControl = [this, id, viewer] {
            const QByteArray bytes = viewer->readAll();
            for (qsizetype offset = 0; offset < bytes.size(); offset += kMaxControlChunk) {
                send(u"kdeconnect.mirror.control"_s, {{u"sessionId"_s, id}, {u"data"_s, QString::fromLatin1(bytes.mid(offset, kMaxControlChunk).toBase64())}});
            }
        };
        connect(viewer, &QLocalSocket::readyRead, this, relayControl);
        relayControl();
    });
    connect(relay, &StreamRelay::closed, this, [this, id] {
        destroySession(id, true);
    });
    m_sessions.insert(id, {relay});

    NetworkPacket np(u"kdeconnect.mirror.request"_s, {{u"sessionId"_s, id}, {u"mode"_s, mode}, {u"package"_s, packageName}});
    for (const QString &key : {u"width"_s, u"height"_s}) {
        np.set(key, qMax(0, options.value(key).toInt()));
    }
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
        send(u"kdeconnect.mirror.open"_s, {{u"sessionId"_s, open}, {u"notificationId"_s, notificationId}, {u"package"_s, packageName}});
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
        m_ghostToken = token;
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
        if (watcher->isError() && attemptsLeft > 0) {
            QTimer::singleShot(100, this, [=, this] {
                callGhost(token, method, arguments, attemptsLeft - 1);
            });
        }
    });
}

void ScreenMirrorPlugin::openHandoffWindow(const QString &packageName, const QString &label, int taskId, int x, int y)
{
    const QString id = startSession(u"app"_s, packageName, {{u"handoff"_s, true}, {u"handoffTaskId"_s, taskId}});
    if (const QString token = std::exchange(m_ghostToken, {}); !token.isEmpty()) {
        callGhost(token, id.isEmpty() ? u"dismiss"_s : u"attach"_s, id.isEmpty() ? QVariantList() : QVariantList{id, packageName, label});
    } else if (!id.isEmpty() && !launchViewer({u"--attach"_s, id, u"--app"_s, packageName, u"--label"_s, label, u"--handoff"_s, u"%1,%2"_s.arg(x).arg(y)})) {
        destroySession(id, true);
    }
}

void ScreenMirrorPlugin::returnToPhone(const QString &sessionId)
{
    if (m_sessions.contains(sessionId)) {
        send(u"kdeconnect.mirror.handoff.return"_s, {{u"sessionId"_s, sessionId}});
        destroySession(sessionId, false);
    }
}

bool ScreenMirrorPlugin::beginDrag(const QString &sessionId, const QString &kind, const QString &data, const QString &mimeType)
{
    if (!m_sessions.contains(sessionId) && sessionId != kSharedDragId) {
        return false;
    }
    NetworkPacket np(u"kdeconnect.mirror.drag"_s, {{u"sessionId"_s, sessionId}, {u"action"_s, u"begin"_s}, {u"kind"_s, kind}});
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
    if (m_sessions.contains(sessionId) || sessionId == kSharedDragId) {
        send(u"kdeconnect.mirror.drag"_s, {{u"sessionId"_s, sessionId}, {u"action"_s, u"cancel"_s}});
    }
}

bool ScreenMirrorPlugin::beginDragOut(const QString &sessionId)
{
    return m_sessions.contains(sessionId) && send(u"kdeconnect.mirror.drag"_s, {{u"sessionId"_s, sessionId}, {u"action"_s, u"out"_s}});
}

// Files go to the cache, not the temp folder, which is private inside Flatpak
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
    if (id != kSharedDragId) {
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
    if (m_sharedFiles.contains(index)) {
        m_sharedFiles.clear();
    }
    m_sharedFiles.insert(index, data);
    if (m_sharedFiles.size() >= count) {
        launchViewer(QStringList{u"--carry"_s, u"--"_s} + std::exchange(m_sharedFiles, {}).values());
    }
}

int ScreenMirrorPlugin::phoneEdge() const
{
    const KdeConnectPlugin *share = device()->plugin(u"kdeconnect_shareinputdevices"_s);
    return share ? share->config()->getInt(u"edge"_s, Qt::LeftEdge) : 0;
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
        send(u"kdeconnect.mirror.stop"_s, {{u"sessionId"_s, id}});
    }
    delete s.audio;
    s.video->disconnect(this);
    s.video->deleteLater();
}

void ScreenMirrorPlugin::receivePacket(const NetworkPacket &np)
{
    const QString id = np.get<QString>(u"sessionId"_s);
    const auto s = m_sessions.find(id);
    auto json = [&np](const QString &list) {
        return QString::fromUtf8(QJsonDocument::fromVariant(np.get<QVariantList>(list)).toJson(QJsonDocument::Compact));
    };
    if (np.type() == "kdeconnect.mirror.status"_L1) {
        const QString state = np.get<QString>(u"state"_s);
        Q_EMIT statusChanged(id, state, np.get<QString>(u"message"_s));
        // moved_to_phone: the viewer stops the session
        if (s != m_sessions.end() && !state.startsWith("screen_"_L1) && state != "moved_to_phone"_L1) {
            destroySession(id, false);
        }
    } else if (np.type() == "kdeconnect.mirror.drag.state"_L1) {
        Q_EMIT dragStateChanged(id, np.get<QString>(u"state"_s), np.get<bool>(u"accepted"_s, false));
    } else if (np.type() == "kdeconnect.mirror.drag.item"_L1) {
        if (s != m_sessions.end() || id == kSharedDragId) {
            receiveDragItem(id, np);
        }
    } else if (np.type() == "kdeconnect.mirror.apps"_L1) {
        Q_EMIT appsReceived(json(u"apps"_s));
    } else if (np.type() == "kdeconnect.mirror.icons"_L1) {
        Q_EMIT iconsReceived(json(u"icons"_s));
    } else if (s == m_sessions.end() || !np.payload()) {
        return;
    } else if (np.type() == "kdeconnect.mirror.video"_L1) {
        s->video->setSource(np.payload());
    } else if (np.type() == "kdeconnect.mirror.audio"_L1) {
        if (!s->audio) {
            s->audio = new AudioPlayer(np.payload(), this);
        }
    }
}

#include "moc_screenmirrorplugin.cpp"
#include "screenmirrorplugin.moc"
