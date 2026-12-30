/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QDBusServiceWatcher>
#include <QImage>
#include <QLocalSocket>
#include <QTemporaryFile>
#include <QTimer>
#include <QVariantMap>
#include <QWidget>

#include <optional>

#include "../scrcpyprotocol.h"
#include "../videodecoder.h"
#include "dbusinterfaces.h"

class MirrorDrag;
class MirrorDragOut;

struct MirrorOptions {
    QString deviceId;
    QString packageName;
    QString label;
    QString ghostToken;
    QVariantMap opening = {}; // what the first session shows: a notification or an app handed off by the phone
    bool followPointer = false;
};

inline QVariantMap handoffOf(int taskId)
{
    return {{QStringLiteral("handoff"), true}, {QStringLiteral("handoffTaskId"), taskId}};
}

/** One window, one session. A single app runs on a virtual display that follows the window size. */
class MirrorWindow : public QWidget
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.kdeconnect.mirror.window")
public:
    explicit MirrorWindow(const MirrorOptions &options);
    ~MirrorWindow() override;

    void start();

public Q_SLOTS:
    Q_SCRIPTABLE void returnToPhone();
    Q_SCRIPTABLE void takeOver(const QString &packageName, const QString &label, int taskId);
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
    bool loadKWinScript();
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
    void sendHover();
    void mouseButton(QMouseEvent *event, bool down);
    void setScreenOff(bool off);
    void fitToPicture();
    void sendDisplaySize();
    void requestDisplaySize();
    void flash(const QString &text, int milliseconds);
    QSize displaySize() const;
    QRectF pictureRect() const;
    QPoint framePosition(QPointF position) const;

    MirrorOptions m_options;
    ScreenMirrorDeviceDbusInterface m_plugin;
    QDBusServiceWatcher m_daemonWatcher;
    bool m_ended = false;
    QString m_sessionId;
    QLocalSocket m_socket;
    QTimer m_retryTimer;
    QTimer m_resizeTimer;
    QTimer m_staleTimer;
    bool m_resizePending = false;
    bool m_stale = false; // picture is from before the last resize request
    Scrcpy::VideoParser m_parser;
    VideoDecoder m_decoder;
    QImage m_image;
    QSize m_frameSize;
    QSize m_sentDisplaySize;
    qreal m_scale = 1; // the session's: the phone cannot change a display's density later
    QString m_message;
    bool m_touching = false;
    bool m_fingerDown = false; // on the phone: a drag can hold it after the button is released
    std::optional<QPointF> m_hover; // not sent yet
    QTimer m_hoverTimer;
    bool m_screenOff = false;
    // Wayland: a KWin script places the window and returns it to the phone at the edge
    bool m_kwinTried = false;
    QString m_kwinScript;
    QTemporaryFile m_kwinFile;
    QString m_hint;
    QTimer m_hintTimer;
    int m_phoneEdge = 0; // Qt::Edge
    bool m_dragArmed = false;
    QTimer m_dragTimer;
    MirrorDrag *m_drag;
    MirrorDragOut *m_dragOut;
};
