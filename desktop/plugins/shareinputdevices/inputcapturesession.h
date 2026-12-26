/**
 * SPDX-FileCopyrightText: 2024 David Redondo <kde@david-redondo.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QDBusObjectPath>
#include <QLine>
#include <QObject>
#include <QStringList>

#include <memory>

class OrgFreedesktopPortalInputCaptureInterface;
class QSocketNotifier;
class OrgFreedesktopPortalSessionInterface;
class Xkb;
struct ei;
struct ei_event;

// Captures pointer and keyboard at a screen edge: the portal (InputCaptureSession), or X11InputCapture
class InputCaptureBackend : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    virtual void setBarrierEdge(Qt::Edge edge) = 0;
    virtual void release(const QPointF &position) = 0;
    bool isActive() const
    {
        return m_active;
    }

Q_SIGNALS:
    void started(const QLine &barrier, const QPointF &delta);
    // X11 only: the pointer left while dragging local files or text
    void dragTaken(const QStringList &files, const QString &text);
    void mouseMove(double dx, double dy);
    void mouseButton(int button, bool pressed); // Linux button code
    void scrollDelta(double dx, double dy);
    void scrollDiscrete(int dx, int dy);
    void key(Qt::Key key, Qt::KeyboardModifiers modifiers, const QString &text);
    void keyEvent(int evdev, bool pressed); // every key, modifiers included
    void escapeRequested(); // hotkey, screen locked...
    void unavailable();

protected:
    bool m_active = false;
};

class InputCaptureSession : public InputCaptureBackend
{
    Q_OBJECT
public:
    InputCaptureSession(QObject *parent);
    ~InputCaptureSession() override;

    void setBarrierEdge(Qt::Edge edge) override;
    void release(const QPointF &position) override;

private:
    void getZones();
    void setUpBarrier();
    void enable();
    void startSession();

    void sessionCreated(uint response, const QVariantMap &results);
    void sessionStarted(uint response, const QVariantMap &results);
    void zonesReceived(uint response, const QVariantMap &results);
    void barriersSet(uint response, const QVariantMap &results);

    void sessionClosed();
    void disabled(const QDBusObjectPath &sessionHandle, const QVariantMap &options);
    void activated(const QDBusObjectPath &sessionHandle, const QVariantMap &options);
    void deactivated(const QDBusObjectPath &sessionHandle, const QVariantMap &options);
    void zonesChanged(const QDBusObjectPath &sessionHandle, const QVariantMap &options);

    void setupEi(int fd);
    void handleEiEvent(ei_event *event);

    Qt::Edge m_barrierEdge;
    QLine m_barrier;

    uint m_currentZoneSet = 0;
    QList<QRect> m_currentZones;
    uint m_currentActivationId = 0;
    uint m_currentEisSequence = 0;
    QList<ei_event *> queuedEiEvents;
    std::unique_ptr<QSocketNotifier> m_eiNotifier;
    std::unique_ptr<OrgFreedesktopPortalSessionInterface> m_session;
    std::unique_ptr<Xkb> m_xkb;
    ei *m_ei = nullptr;
    OrgFreedesktopPortalInputCaptureInterface *m_inputCapturePortal;
    bool m_usesCreateSession2 = false;
};
