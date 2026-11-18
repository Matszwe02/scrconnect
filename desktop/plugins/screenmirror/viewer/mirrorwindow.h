/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QDBusInterface>
#include <QDBusServiceWatcher>
#include <QElapsedTimer>
#include <QImage>
#include <QLocalSocket>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <memory>

#include "../scrcpyprotocol.h"
#include "kwinscript.h"
#include "../videodecoder.h"

class QMimeData;

struct MirrorOptions {
    QString deviceId;
    QString packageName; // empty: the whole screen
    QString label;
    QString attachSession; // a session the daemon started (Open on PC, hand-off)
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
    void followPointer()
    {
        m_followPointer = true;
    }

public Q_SLOTS:
    Q_SCRIPTABLE void returnToPhone();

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

private Q_SLOTS:
    void onStatus(const QString &sessionId, const QString &state, const QString &message);
    void onDragState(const QString &sessionId, const QString &state, bool accepted);

private:
    void lockSize(bool lock);
    bool appMode() const
    {
        return !m_options.packageName.isEmpty();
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
    // Dragging text or files from the computer onto an app of the phone: the phone puts a transparent window over the display
    // and answers "ready"; the touch injected then is a drag of the phone's own, and the app under the pointer gets the drop.
    void beginDrag(const QMimeData *mime, QPointF position);
    bool startDragTransfer(const QString &kind, const QString &data, const QString &type, qint64 size);
    void fetchDraggedImage(const QUrl &url, const QString &fallbackText);
    void abortDrag();
    void giveUpDrag();
    void shareDropped();
    void finishDrop();
    void resetDrag();
    void shareFiles(const QStringList &paths);
    QSize displaySize() const;
    QRectF pictureRect() const;
    QPoint framePosition(QPointF position) const;

    MirrorOptions m_options;
    QDBusInterface m_plugin;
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
    enum class Drag {
        None,
        Preparing, // the phone is getting the payload and its window ready
        Active, // the phone's drag runs: the pointer's moves are touches
        Dropped, // released; waiting to hear whether an app took it
    };
    Drag m_drag = Drag::None;
    QPointF m_dragPos;
    bool m_dropPending = false; // released while the phone was still preparing
    QStringList m_dragFiles; // what is dragged, to send to the phone the old way when no app takes the drop
    QTimer m_dropTimer;
    QNetworkAccessManager m_net; // an image dragged out of a web page is fetched here
    QPointer<QNetworkReply> m_fetch;
    int m_dragSerial = 0; // changes with every drag, so that a fetch that outlived its drag is ignored
    QElapsedTimer m_dragClock; // since the touch that starts the phone's drag
    bool m_sizeLocked = false;
    QSize m_unlockedMinimum;
    QSize m_unlockedMaximum;
};
