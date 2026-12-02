/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QDBusServiceWatcher>
#include <QImage>
#include <QLocalSocket>
#include <QTimer>
#include <QWidget>

#include <memory>

#include "../scrcpyprotocol.h"
#include "../videodecoder.h"
#include "dbusinterfaces.h"
#include "kwinscript.h"

class MirrorDrag;
class MirrorDragOut;

struct MirrorOptions {
    QString deviceId;
    QString packageName; // empty: the whole screen
    QString label;
    QString attachSession; // a session the daemon started (Open on PC, hand-off)
    QString ghostToken; // not empty: a blank hand-off window until attach() brings the app; reachable at ghostService(token)
};

/** One window, one session. A single app runs on a virtual display that follows the window size. */
class MirrorWindow : public QWidget
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.kdeconnect.mirror.window")
public:
    explicit MirrorWindow(const MirrorOptions &options);
    ~MirrorWindow() override;

    void start();
    /** The D-Bus name a hand-off ghost window with this token answers to. */
    static QString ghostService(const QString &token);
    void followPointer()
    {
        m_followPointer = true;
    }

public Q_SLOTS:
    Q_SCRIPTABLE void returnToPhone();
    /** A ghost window gets its app: the session the daemon started for it. */
    Q_SCRIPTABLE void attach(const QString &sessionId, const QString &packageName, const QString &label);
    /** A ghost window is not needed after all. */
    Q_SCRIPTABLE void dismiss();

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    void moveEvent(QMoveEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    bool focusNextPrevChild(bool next) override;

private:
    void onStatus(const QString &sessionId, const QString &state, const QString &message);
    void onDragState(const QString &sessionId, const QString &state, bool accepted);
    void lockSize(bool lock);
    bool isGhost() const
    {
        return !m_options.ghostToken.isEmpty();
    }
    bool appMode() const
    {
        return !m_options.packageName.isEmpty() || isGhost();
    }
    void stopSession();
    void endSession(const QString &message);
    void readVideo();
    void setMessage(const QString &text);
    void send(const QByteArray &message);
    void sendKey(int keycode, bool down, int meta = 0);
    void sendTouch(quint8 action, QPointF position);
    void mouseButton(QMouseEvent *event, bool down);
    void setScreenOff(bool off);
    void fitToPicture();
    void sendDisplaySize();
    void flash(const QString &text, int milliseconds = 5000);
    QSize displaySize() const;
    QRectF pictureRect() const;
    QPoint framePosition(QPointF position) const;

    MirrorOptions m_options;
    ScreenMirrorDeviceDbusInterface m_plugin;
    QDBusServiceWatcher m_daemonWatcher;
    bool m_ended = false; // the session is over and nothing will revive it by itself: a click or key press starts a new one
    QString m_sessionId;
    QLocalSocket m_socket;
    QTimer m_retryTimer;
    QTimer m_resizeTimer;
    Scrcpy::VideoParser m_parser;
    VideoDecoder m_decoder;
    QImage m_image;
    QSize m_frameSize;
    QSize m_sentDisplaySize;
    QString m_message;
    bool m_touching = false;
    bool m_screenOff = false;
    bool m_followPointer = false;
    std::unique_ptr<KWinScript> m_kwin;
    QString m_hint; // shown for a while at the bottom
    QTimer m_hintTimer;
    int m_phoneEdge = 0; // Qt::Edge
    bool m_dragArmed = false;
    QTimer m_dragTimer;
    MirrorDrag *m_drag;
    MirrorDragOut *m_dragOut;
    bool m_sizeLocked = false;
    QTimer m_ghostTimer; // a ghost nobody asked to attach goes away by itself
};
