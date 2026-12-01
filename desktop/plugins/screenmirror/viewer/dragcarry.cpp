/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "dragcarry.h"

#include <KLocalizedString>

#include <QApplication>
#include <QDrag>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QMimeData>
#include <QMimeDatabase>
#include <QPainter>
#include <QPalette>
#include <QPixmap>
#include <QTimer>
#include <QUrl>

#include <memory>

using namespace Qt::StringLiterals;

namespace
{
// The target reads the data from this process after the drop
constexpr int kServeMs = 60000;

QPixmap labelPixmap(const QString &iconName, const QString &label)
{
    const QFontMetrics metrics(QApplication::font());
    const QString text = metrics.elidedText(label, Qt::ElideMiddle, 220);
    QPixmap pixmap(32 + metrics.horizontalAdvance(text) + 20, 40);
    pixmap.fill(QApplication::palette().color(QPalette::ToolTipBase));
    QPainter painter(&pixmap);
    painter.drawPixmap(4, 4, QIcon::fromTheme(iconName, QIcon::fromTheme(u"text-x-generic"_s)).pixmap(32, 32));
    painter.setPen(QApplication::palette().color(QPalette::ToolTipText));
    painter.drawText(QRect(42, 0, pixmap.width() - 46, pixmap.height()), Qt::AlignVCenter | Qt::AlignLeft, text);
    return pixmap;
}
}

void labelDrag(QDrag *drag)
{
    const QMimeData *mime = drag->mimeData();
    const QList<QUrl> urls = mime->urls();
    QString iconName = u"text-x-generic"_s;
    QString label = mime->text().simplified().left(80);
    if (!urls.isEmpty()) {
        const QString path = urls.constFirst().toLocalFile();
        iconName = QMimeDatabase().mimeTypeForFile(path).iconName();
        label = urls.size() == 1 ? QFileInfo(path).fileName() : i18np("%1 file", "%1 files", urls.size());
    }
    drag->setPixmap(labelPixmap(iconName, label));
    drag->setHotSpot(QPoint(-8, -8));
}

int carryDrag(const QStringList &files, const QString &textFile)
{
    auto mime = std::make_unique<QMimeData>();
    if (!textFile.isEmpty()) {
        QFile file(textFile);
        if (!file.open(QIODevice::ReadOnly)) {
            return 1;
        }
        mime->setText(QString::fromUtf8(file.readAll()));
    } else if (!files.isEmpty()) {
        QList<QUrl> urls;
        for (const QString &path : files) {
            urls << QUrl::fromLocalFile(path);
        }
        mime->setUrls(urls);
    } else {
        return 1;
    }

    QApplication::setQuitOnLastWindowClosed(false);
    QObject source;
    auto *drag = new QDrag(&source);
    drag->setMimeData(mime.release());
    labelDrag(drag);
    if (drag->exec(Qt::CopyAction) == Qt::IgnoreAction) {
        return 0;
    }
    QTimer::singleShot(kServeMs, qApp, &QCoreApplication::quit);
    return qApp->exec();
}
