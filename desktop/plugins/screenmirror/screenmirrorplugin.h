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
class QLocalSocket;
class StreamRelay;

/**
 * Relays each session's video from the phone to a kdeconnect-mirror viewer over a local socket, and the viewer's control
 * messages back to the phone. The phone's sound is played here.
 */
class ScreenMirrorPlugin : public KdeConnectPlugin
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.kdeconnect.device.screenmirror")

public:
    using KdeConnectPlugin::KdeConnectPlugin;
    ~ScreenMirrorPlugin() override;

    void receivePacket(const NetworkPacket &np) override;
    QString dbusPath() const override;

    /**
     * mode: "screen" or "app" (packageName required). options: width, height, codec, notificationId, handoff, handoffTaskId.
     * Returns the session id, empty on failure; the viewer then connects to the local socket "kdeconnect-mirror-<id>".
     */
    Q_SCRIPTABLE QString startSession(const QString &mode, const QString &packageName, const QVariantMap &options);
    Q_SCRIPTABLE void stopSession(const QString &sessionId);
    Q_SCRIPTABLE bool screenOffDefault(const QString &mode) const;
    Q_SCRIPTABLE void requestApps(const QStringList &iconsFor);
    Q_SCRIPTABLE void openViewer(bool wholeScreen);

    Q_SCRIPTABLE void openNotification(const QString &notificationId, const QString &packageName);
    /** An app dragged out of the phone with Phone Leap: opens it in a window that follows the pointer. */
    Q_INVOKABLE void openHandoffWindow(const QString &packageName, const QString &label, int taskId, int x, int y);
    /**
     * The pointer left the phone with the button held, and an app may follow: shows a blank window under the pointer at once,
     * which openHandoffWindow then fills. cancelHandoffWindow closes it when no app comes.
     */
    Q_INVOKABLE void prepareHandoffWindow(int x, int y);
    Q_INVOKABLE void cancelHandoffWindow();
    Q_SCRIPTABLE void returnToPhone(const QString &sessionId);

    /**
     * Something is being dragged over a viewer: kind "text" (data: the text) or "file" (data: a local path, mimeType: its type).
     * The phone answers with dragStateChanged "ready" or "failed". False when it cannot be sent at all.
     */
    Q_SCRIPTABLE bool beginDrag(const QString &sessionId, const QString &kind, const QString &data, const QString &mimeType);
    /** The pointer left the viewer without dropping. */
    Q_SCRIPTABLE void cancelDrag(const QString &sessionId);
    /**
     * The pointer left the viewer with the button held. The phone answers with dragStateChanged "out_ready" (release the touch;
     * dragOutItem then brings what was dragged), "out_none" or "out_failed". cancelDrag withdraws it.
     */
    Q_SCRIPTABLE bool beginDragOut(const QString &sessionId);
    /** The screen edge (Qt::Edge) behind which Phone Leap puts the phone, 0 if that plugin is off. */
    Q_SCRIPTABLE int phoneEdge() const;

Q_SIGNALS:
    Q_SCRIPTABLE void statusChanged(const QString &sessionId, const QString &state, const QString &message);
    /** state: "ready" (inject the touch that starts the drag), "failed", "ended" (accepted: an app took the drop). */
    Q_SCRIPTABLE void dragStateChanged(const QString &sessionId, const QString &state, bool accepted);
    /** Item [index] of [count] dragged out of the phone: kind "text" (data: the text) or "file" (data: a local path). */
    Q_SCRIPTABLE void dragOutItem(const QString &sessionId, int index, int count, const QString &kind, const QString &data);
    Q_SCRIPTABLE void appsReceived(const QString &json);
    Q_SCRIPTABLE void iconsReceived(const QString &json);

private:
    struct Session {
        StreamRelay *video = nullptr;
        AudioPlayer *audio = nullptr;
    };

    void viewerConnected(const QString &id, QLocalSocket *viewer);
    void destroySession(const QString &id, bool notifyPhone);
    void receiveDragItem(const QString &id, const NetworkPacket &np);
    void deliverDragItem(const QString &id, int index, int count, const QString &kind, const QString &data);
    bool launchViewer(const QStringList &arguments);
    /** Calls a ghost window, which may still be starting: tries again for a while. */
    void callGhost(const QString &token, const QString &method, const QVariantList &arguments, int attemptsLeft = 40);

    QHash<QString, Session> m_sessions;
    QHash<QString, QString> m_notificationWindows;
    QString m_ghostToken; // the blank hand-off window waiting for its app
    QMap<int, QString> m_leapFiles; // dragged out by Phone Leap, until all of them arrived
};
