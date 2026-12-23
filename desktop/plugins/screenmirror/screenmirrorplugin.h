/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QHash>
#include <QMap>
#include <QVariantMap>

#include <core/kdeconnectplugin.h>

class AudioPlayer;
class StreamRelay;

// Relays each session's video and control to a kdeconnect-mirror viewer and plays its sound
class ScreenMirrorPlugin : public KdeConnectPlugin
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.kdeconnect.device.screenmirror")

public:
    using KdeConnectPlugin::KdeConnectPlugin;
    ~ScreenMirrorPlugin() override;

    void receivePacket(const NetworkPacket &np) override;
    QString dbusPath() const override;

    // Returns the session id (empty on failure); the viewer reads it from the local socket "kdeconnect-mirror-<id>".
    // Only the viewer calls this: it knows the size and scale of its window
    Q_SCRIPTABLE QString startSession(const QString &mode, const QString &packageName, const QVariantMap &options);
    Q_SCRIPTABLE void stopSession(const QString &sessionId)
    {
        destroySession(sessionId, true);
    }
    Q_SCRIPTABLE void requestApps(const QStringList &iconsFor);
    Q_SCRIPTABLE void openViewer(bool wholeScreen);

    Q_SCRIPTABLE void openNotification(const QString &notificationId, const QString &packageName);
    Q_INVOKABLE void openHandoffWindow(const QString &packageName, const QString &label, int taskId, int x, int y);
    Q_INVOKABLE void prepareHandoffWindow(int x, int y);
    Q_INVOKABLE void cancelHandoffWindow();
    Q_SCRIPTABLE void returnToPhone(const QString &sessionId);

    // kind "text" or "file"; the phone answers with dragStateChanged
    Q_SCRIPTABLE bool beginDrag(const QString &sessionId, const QString &kind, const QString &data, const QString &mimeType);
    Q_SCRIPTABLE void cancelDrag(const QString &sessionId);
    Q_SCRIPTABLE bool beginDragOut(const QString &sessionId);
    // Qt::Edge where Share input devices puts the phone, 0 if off
    Q_SCRIPTABLE int phoneEdge() const;

Q_SIGNALS:
    Q_SCRIPTABLE void statusChanged(const QString &sessionId, const QString &state, const QString &message);
    Q_SCRIPTABLE void dragStateChanged(const QString &sessionId, const QString &state, bool accepted);
    Q_SCRIPTABLE void dragOutItem(const QString &sessionId, int index, int count, const QString &kind, const QString &data);
    Q_SCRIPTABLE void appsReceived(const QString &json);
    Q_SCRIPTABLE void iconsReceived(const QString &json);

private:
    struct Session {
        StreamRelay *video = nullptr;
        AudioPlayer *audio = nullptr;
    };

    void destroySession(const QString &id, bool notifyPhone);
    void receiveDragItem(const QString &id, const NetworkPacket &np);
    void deliverDragItem(const QString &id, int index, int count, const QString &kind, const QString &data);
    bool launchViewer(const QStringList &arguments);
    bool send(const QString &type, const QVariantMap &body)
    {
        NetworkPacket np(type, body);
        return sendPacket(np);
    }
    // Retries while the ghost window is still starting
    void callGhost(const QString &token, const QString &method, const QVariantList &arguments, int attemptsLeft = 40);

    QHash<QString, Session> m_sessions;
    QHash<QString, QString> m_notificationWindows;
    QString m_ghostToken;
    QMap<int, QString> m_sharedFiles;
};
