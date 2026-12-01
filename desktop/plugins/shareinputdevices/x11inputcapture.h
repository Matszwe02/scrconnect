/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QElapsedTimer>
#include <QList>
#include <QRect>
#include <QSocketNotifier>
#include <QTimer>

#include <memory>

#include <xcb/xcb.h>

#include "inputcapturebackend.h"

class X11DragEdge;
struct xkb_keymap;
struct xkb_state;

/**
 * Input capture for X11 sessions, which have no InputCapture portal. An XFixes pointer barrier lies on the chosen edge of
 * every monitor that has no neighbour there; pushing the pointer into it far enough grabs pointer and keyboard, hides the
 * cursor and reports XInput 2 raw events (relative motion, buttons, keys) until release(). The grabs end with the process,
 * on screen lock, and with Alt+X or Ctrl+Alt+Shift+Esc.
 *
 * While another application drags something, it holds the pointer: X11DragEdge reports it at the edge instead, the drag is
 * cancelled with a simulated Escape, and the pointer captured as above.
 */
class X11InputCapture : public InputCaptureBackend
{
    Q_OBJECT
public:
    explicit X11InputCapture(QObject *parent);
    ~X11InputCapture() override;

    /** A plain X11 session (not XWayland: barriers only affect X clients there). */
    static bool isSession();
    /** The X server has XFixes 5 and XInput 2.3. */
    bool isValid() const
    {
        return m_notifier != nullptr;
    }

    void setBarrierEdge(Qt::Edge edge) override;
    void release(const QPointF &position) override;
    bool isActive() const override
    {
        return m_active;
    }

private Q_SLOTS:
    void onScreenLocked(bool locked = true);

private:
    void rebuildBarriers();
    void readEvents();
    void barrierHit(xcb_generic_event_t *event);
    /** False when the pointer or keyboard are not to be had. */
    bool activate(const QPointF &position);
    void watchDrag();
    void takeDrag(int barrier, const QPoint &position, const QStringList &files, const QString &text);
    void activateForDrag(const QPoint &position, const QStringList &files, const QString &text, int attempts);
    void deactivate();
    void selectEvents(bool raw);
    void rawKey(uint32_t keycode, bool pressed);
    void rawButton(uint32_t button, bool pressed);

    xcb_connection_t *m_connection = nullptr;
    xcb_window_t m_root = 0;
    xcb_window_t m_grabWindow = 0;
    uint8_t m_xiOpcode = 0;
    uint8_t m_randrEvent = 0;
    uint8_t m_fixesEvent = 0;
    xcb_atom_t m_dragSelection = 0;
    X11DragEdge *m_dragEdge = nullptr;
    QTimer m_dragWatch;
    std::unique_ptr<QSocketNotifier> m_notifier;
    Qt::Edge m_edge = Qt::LeftEdge;
    struct Barrier {
        uint32_t id = 0;
        QLine line;
        QRect monitor;
    };
    QList<Barrier> m_barriers;
    Barrier m_crossed{};
    double m_push = 0;
    QElapsedTimer m_lastHit;
    QElapsedTimer m_lastRelease;
    bool m_active = false;
    bool m_stale = false; // the monitors or the edge changed while the barriers were in use
    xkb_keymap *m_keymap = nullptr;
    xkb_state *m_xkbState = nullptr;
    int32_t m_keyboardId = -1;
};
