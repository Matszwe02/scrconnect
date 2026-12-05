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
#include <vector>

#include <xcb/xcb.h>

#include "inputcapturesession.h"

class QMimeData;
class QRasterWindow;
struct xkb_keymap;
struct xkb_state;

// Input capture for X11: pointer barriers on the screen edge grab pointer and keyboard; during a drag, invisible strips
// along the edge take over instead
class X11InputCapture : public InputCaptureBackend
{
    Q_OBJECT
public:
    explicit X11InputCapture(QObject *parent);
    ~X11InputCapture() override;

    // A plain X11 session (not XWayland) with XFixes 5 and XInput 2.3
    bool isValid() const
    {
        return m_notifier != nullptr;
    }

    void setBarrierEdge(Qt::Edge edge) override;
    void release(const QPointF &position) override;

private Q_SLOTS:
    void onScreenLocked(bool locked = true);

private:
    void rebuildBarriers();
    void readEvents();
    void barrierHit(xcb_generic_event_t *event);
    bool activate(const QPointF &position);
    void watchDrag();
    void hideStrips();
    void dragEnter(int barrier, const QPoint &position, const QMimeData *mime);
    void takeDrag();
    void activateForDrag(int attempts);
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
    class Strip;
    std::vector<std::unique_ptr<QRasterWindow>> m_strips;
    QTimer m_dragWatch;
    QTimer m_dragDwell;
    int m_dragBarrier = 0;
    QPoint m_dragPosition;
    QStringList m_dragFiles;
    QString m_dragText;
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
    bool m_stale = false;
    xkb_keymap *m_keymap = nullptr;
    xkb_state *m_xkbState = nullptr;
    int32_t m_keyboardId = -1;
};
