/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QList>
#include <QRect>
#include <QStringList>
#include <QTimer>

#include <memory>
#include <vector>

class QMimeData;
class QRasterWindow;

/**
 * What lets a drag leave through Phone Leap's edge. The application dragging holds the pointer, so the pointer barriers cannot
 * take it: while something is dragged, a thin invisible window lies along each barrier, and a drag held over one is reported.
 */
class X11DragEdge : public QObject
{
    Q_OBJECT
public:
    explicit X11DragEdge(QObject *parent);
    ~X11DragEdge() override;

    /** Strips at these places, in X11 pixels. */
    void show(const QList<QRect> &strips);
    void hide();
    bool isShown() const
    {
        return !m_strips.empty();
    }

Q_SIGNALS:
    /** Local [files], or else [text], held at strip [index]; [position] in X11 pixels. */
    void held(int index, const QPoint &position, const QStringList &files, const QString &text);

private:
    class Strip;
    void enter(int index, const QPoint &position, const QMimeData *mime);

    std::vector<std::unique_ptr<QRasterWindow>> m_strips;
    QTimer m_dwell;
    int m_index = 0;
    QPoint m_position;
    QStringList m_files;
    QString m_text;
};
