/**
 * SPDX-FileCopyrightText: 2024 David Redondo <kde@david-redondo.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QLine>
#include <QObject>
#include <QPointF>
#include <QTimer>

#include <core/kdeconnectplugin.h>

class InputCaptureBackend;
class PhoneDrag;
class QScreen;

class ShareInputDevicesPlugin : public KdeConnectPlugin
{
    Q_OBJECT
public:
    ShareInputDevicesPlugin(QObject *parent, const QVariantList &args);

    void receivePacket(const NetworkPacket &np) override;
    QString dbusPath() const override;

private:
    Qt::Edge configuredEdge() const;
    void sendInput(QVariantMap input);
    void giveBack();
    InputCaptureBackend *m_inputCaptureSession = nullptr;
    PhoneDrag *m_phoneDrag = nullptr;
    QLine m_activatedBarrier;
    QPointF m_lastReleasePosition;
    bool m_shellInput = false; // the phone injects exact buttons and key codes
    bool m_setupNotified = false;
    double m_pointerSpeed = 1;
    // Takes the pointer back when the phone goes silent
    QTimer m_watchdog;
};
