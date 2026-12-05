/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QHash>
#include <QJsonArray>
#include <QString>

#include <core/kdeconnectplugin.h>

class QProcess;
class StreamRelay;

// The phone's cameras as webcams: the daemon relays, the kdeconnect-webcam helper owns the virtual cameras
class WebcamPlugin : public KdeConnectPlugin
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.kdeconnect.device.webcam")
    Q_PROPERTY(bool virtualCamerasReady READ virtualCamerasReady NOTIFY virtualCamerasChanged)

public:
    WebcamPlugin(QObject *parent, const QVariantList &args);
    ~WebcamPlugin() override;

    void receivePacket(const NetworkPacket &np) override;
    QString dbusPath() const override;

    Q_SCRIPTABLE QString startStream(const QString &cameraId, int width, int height, const QString &codec);
    Q_SCRIPTABLE void stopStream(const QString &streamId);
    bool virtualCamerasReady() const;
    Q_SCRIPTABLE void setupVirtualCameras();

Q_SIGNALS:
    Q_SCRIPTABLE void virtualCamerasChanged();
    Q_SCRIPTABLE void statusChanged(const QString &streamId, const QString &state, const QString &message);

private:
    void startHelper();
    void restartHelper();
    void stopHelper();
    void destroyStream(const QString &id, bool notifyPhone);

    QHash<QString, StreamRelay *> m_streams;
    QJsonArray m_cameras;
    QProcess *m_helper = nullptr;
    bool m_restartPending = false;
    int m_crashes = 0;
    QString m_lastError;
};
