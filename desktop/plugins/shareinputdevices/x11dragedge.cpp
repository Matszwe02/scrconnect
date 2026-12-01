/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "x11dragedge.h"

#include <QDragEnterEvent>
#include <QGuiApplication>
#include <QMimeData>
#include <QPainter>
#include <QRasterWindow>
#include <QScreen>
#include <QUrl>

namespace
{
// Held for this long: a drag that only brushes the edge stays on this computer
constexpr int kDwellMs = 250;
}

class X11DragEdge::Strip : public QRasterWindow
{
public:
    Strip(X11DragEdge *edge, int index)
        : m_edge(edge)
        , m_index(index)
    {
        setFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::X11BypassWindowManagerHint | Qt::WindowDoesNotAcceptFocus);
        QSurfaceFormat format;
        format.setAlphaBufferSize(8);
        setFormat(format);
    }

protected:
    bool event(QEvent *event) override
    {
        switch (event->type()) {
        case QEvent::DragEnter: {
            auto *drag = static_cast<QDragEnterEvent *>(event);
            const QPoint position = (mapToGlobal(drag->position()) * devicePixelRatio()).toPoint();
            m_edge->enter(m_index, position, drag->mimeData());
            [[fallthrough]];
        }
        case QEvent::DragMove: {
            auto *drag = static_cast<QDragMoveEvent *>(event);
            drag->setDropAction(Qt::CopyAction);
            drag->accept();
            return true;
        }
        case QEvent::DragLeave:
        case QEvent::Drop: // released here: nothing is taken, so the source keeps what it dragged
            m_edge->m_dwell.stop();
            event->ignore();
            return true;
        default:
            return QRasterWindow::event(event);
        }
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.fillRect(QRect(QPoint(), size()), Qt::transparent);
    }

private:
    X11DragEdge *m_edge;
    int m_index;
};

X11DragEdge::X11DragEdge(QObject *parent)
    : QObject(parent)
{
    m_dwell.setSingleShot(true);
    m_dwell.setInterval(kDwellMs);
    connect(&m_dwell, &QTimer::timeout, this, [this] {
        Q_EMIT held(m_index, m_position, m_files, m_text);
    });
}

X11DragEdge::~X11DragEdge() = default;

void X11DragEdge::show(const QList<QRect> &strips)
{
    hide();
    const qreal ratio = qGuiApp->devicePixelRatio();
    for (const QRect &strip : strips) {
        auto window = std::make_unique<Strip>(this, int(m_strips.size()));
        window->setGeometry(QRect(strip.topLeft() / ratio, strip.size() / ratio));
        window->show();
        m_strips.push_back(std::move(window));
    }
}

void X11DragEdge::hide()
{
    m_dwell.stop();
    for (auto &strip : m_strips) {
        strip.release()->deleteLater(); // one of them may be handling an event right now
    }
    m_strips.clear();
}

void X11DragEdge::enter(int index, const QPoint &position, const QMimeData *mime)
{
    m_index = index;
    m_position = position;
    m_files.clear();
    const QList<QUrl> urls = mime->urls();
    for (const QUrl &url : urls) {
        if (url.isLocalFile()) {
            m_files << url.toLocalFile();
        }
    }
    m_text = m_files.isEmpty() ? mime->text() : QString();
    if (!m_files.isEmpty() || !m_text.isEmpty()) {
        m_dwell.start();
    }
}

#include "moc_x11dragedge.cpp"
