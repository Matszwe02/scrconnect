/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include <KLocalizedString>

#include <QApplication>
#include <QCheckBox>
#include <QCommandLineParser>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QSaveFile>
#include <QScreen>
#include <QStandardPaths>
#include <QVBoxLayout>

#include "mirrordrag.h"
#include "mirrorwindow.h"

using namespace Qt::StringLiterals;

namespace
{
QPixmap decodeIcon(const QJsonValue &base64)
{
    QPixmap icon;
    icon.loadFromData(QByteArray::fromBase64(base64.toString().toLatin1()), "PNG");
    return icon;
}

// App picker over a cached list that refreshes meanwhile; false when cancelled
bool pickApp(MirrorOptions &options)
{
    QDialog dialog;
    auto *search = new QLineEdit(&dialog);
    auto *showSystem = new QCheckBox(i18n("Show system apps"), &dialog);
    auto *list = new QListWidget(&dialog);
    auto *status = new QLabel(i18n("Loading the apps from your phone…"), &dialog);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dialog);
    ScreenMirrorDeviceDbusInterface plugin(options.deviceId);
    const QString cachePath = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + u"/kdeconnect-mirror/apps-%1.json"_s.arg(options.deviceId);
    QJsonObject apps;
    QHash<QString, QListWidgetItem *> items;

    dialog.setWindowTitle(i18n("Mirror a phone app"));
    dialog.resize(620, 620);
    search->setPlaceholderText(i18n("Search"));
    search->setClearButtonEnabled(true);
    list->setViewMode(QListView::IconMode);
    list->setIconSize(QSize(48, 48));
    list->setGridSize(QSize(104, 92));
    list->setResizeMode(QListView::Adjust);
    list->setMovement(QListView::Static);
    list->setWordWrap(true);
    list->setSortingEnabled(true);
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(search);
    layout->addWidget(showSystem);
    layout->addWidget(list, 1);
    layout->addWidget(status);
    layout->addWidget(buttons);

    auto filter = [&] {
        const QString needle = search->text().trimmed();
        for (int i = 0; i < list->count(); ++i) {
            QListWidgetItem *item = list->item(i);
            const bool matches = item->text().contains(needle, Qt::CaseInsensitive) || item->toolTip().contains(needle, Qt::CaseInsensitive);
            item->setHidden(!matches || (item->data(Qt::UserRole).toBool() && !showSystem->isChecked()));
        }
    };
    auto populate = [&] {
        const QString current = list->currentItem() ? list->currentItem()->toolTip() : QString();
        list->clear();
        items.clear();
        for (auto it = apps.constBegin(); it != apps.constEnd(); ++it) {
            const QJsonObject app = it.value().toObject();
            const QPixmap icon = decodeIcon(app.value("icon"_L1));
            auto *item = new QListWidgetItem(icon.isNull() ? QIcon::fromTheme(u"application-x-executable"_s) : QIcon(icon), app.value("label"_L1).toString(it.key()), list);
            item->setData(Qt::UserRole, app.value("system"_L1).toBool());
            item->setToolTip(it.key());
            items.insert(it.key(), item);
        }
        list->setCurrentItem(items.value(current));
        filter();
        status->setText(i18np("%1 app", "%1 apps", list->count()));
    };
    auto save = [&] {
        QDir().mkpath(QFileInfo(cachePath).absolutePath());
        if (QSaveFile cache(cachePath); cache.open(QIODevice::WriteOnly)) {
            cache.write(QJsonDocument(apps).toJson(QJsonDocument::Compact));
            cache.commit();
        }
    };

    QObject::connect(search, &QLineEdit::textChanged, &dialog, filter);
    QObject::connect(showSystem, &QCheckBox::toggled, &dialog, filter);
    QObject::connect(list, &QListWidget::itemActivated, &dialog, &QDialog::accept);
    QObject::connect(search, &QLineEdit::returnPressed, &dialog, [&] {
        for (int i = 0; i < list->count(); ++i) {
            if (!list->item(i)->isHidden()) {
                list->setCurrentRow(i);
                dialog.accept();
                return;
            }
        }
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(&plugin, &ScreenMirrorDeviceDbusInterface::appsReceived, &dialog, [&](const QString &json) {
        QJsonObject received;
        QStringList missingIcons;
        for (const QJsonValue &value : QJsonDocument::fromJson(json.toUtf8()).array()) {
            const QString package = value["package"_L1].toString();
            QJsonObject app = apps.value(package).toObject();
            app.insert(u"label"_s, value["label"_L1]);
            app.insert(u"system"_s, value["system"_L1]);
            if (!app.contains("icon"_L1)) {
                missingIcons << package;
            }
            received.insert(package, app);
        }
        apps = received;
        populate();
        save();
        if (!missingIcons.isEmpty()) {
            plugin.requestApps(missingIcons);
        }
    });
    QObject::connect(&plugin, &ScreenMirrorDeviceDbusInterface::iconsReceived, &dialog, [&](const QString &json) {
        for (const QJsonValue &value : QJsonDocument::fromJson(json.toUtf8()).array()) {
            const QString package = value["package"_L1].toString();
            if (QJsonObject app = apps.value(package).toObject(); !app.isEmpty()) {
                app.insert(u"icon"_s, value["icon"_L1]);
                apps.insert(package, app);
                if (const QPixmap icon = decodeIcon(value["icon"_L1]); items.contains(package) && !icon.isNull()) {
                    items[package]->setIcon(icon);
                }
            }
        }
        save();
    });
    if (QFile cache(cachePath); cache.open(QIODevice::ReadOnly)) {
        apps = QJsonDocument::fromJson(cache.readAll()).object();
        populate();
    }
    plugin.requestApps({});

    if (dialog.exec() != QDialog::Accepted || !list->currentItem()) {
        return false;
    }
    options.packageName = list->currentItem()->toolTip();
    options.label = list->currentItem()->text();
    return true;
}
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName(u"kdeconnect-mirror"_s);
    app.setDesktopFileName(u"org.kde.kdeconnect.mirror"_s);
    KLocalizedString::setApplicationDomain("kdeconnect-plugins");

    QCommandLineParser parser;
    parser.setApplicationDescription(i18n("Show your phone's screen or a single phone app in a window"));
    parser.addHelpOption();
    parser.addOption({u"device"_s, i18n("Device id (default: the first connected phone)"), u"id"_s});
    parser.addOption({u"app"_s, i18n("Package name of the app to show, e.g. org.mozilla.firefox"), u"package"_s});
    parser.addOption({u"label"_s, i18n("App name for the window title"), u"text"_s});
    parser.addOption({u"screen"_s, i18n("Show the whole screen")});
    parser.addOption({u"notification"_s, i18n("With --app: open this notification of the app"), u"id"_s});
    parser.addOption({u"handoff"_s, i18n("App hand-off: open the window under the pointer at this position and let it follow the pointer"), u"x,y"_s});
    parser.addOption({u"task"_s, i18n("With --app: move this running task of the app from the phone's screen"), u"id"_s});
    parser.addOption({u"ghost"_s, i18n("With --handoff: show a blank window right away; it is told the app over D-Bus"), u"token"_s});
    parser.addOption({u"carry"_s, i18n("Drag the files given as arguments, under the pointer")});
    parser.addOption({u"carry-text"_s, i18n("Drag the text in this file, under the pointer; the file is deleted"), u"file"_s});
    parser.process(app);

    if (parser.isSet(u"carry"_s) || parser.isSet(u"carry-text"_s)) {
        return carryDrag(parser.positionalArguments(), parser.value(u"carry-text"_s));
    }

    MirrorOptions options{parser.value(u"device"_s), parser.value(u"app"_s), parser.value(u"label"_s), parser.value(u"ghost"_s)};
    if (parser.isSet(u"notification"_s)) {
        options.opening = {{u"notificationId"_s, parser.value(u"notification"_s)}};
    } else if (parser.isSet(u"task"_s)) {
        options.opening = handoffOf(parser.value(u"task"_s).toInt());
    }
    if (options.deviceId.isEmpty()) {
        QDBusPendingReply<QStringList> devices = DaemonDbusInterface().devices(true, true);
        devices.waitForFinished();
        if (!devices.isValid() || devices.value().isEmpty()) {
            qCritical("No connected phone");
            return 1;
        }
        options.deviceId = devices.value().constFirst();
    }
    if (options.packageName.isEmpty() && options.ghostToken.isEmpty() && !parser.isSet(u"screen"_s) && !pickApp(options)) {
        return 0;
    }

    const QStringList position = parser.value(u"handoff"_s).split(u',');
    options.followPointer = position.size() == 2;
    MirrorWindow window(options);
    if (options.followPointer) {
        const QPoint pointer(position[0].toInt(), position[1].toInt());
        const QScreen *screen = QGuiApplication::screenAt(pointer);
        const QRect available = (screen ? screen : QGuiApplication::primaryScreen())->availableGeometry();
        const QSize size = QSize(430, 820).boundedTo(available.size());
        window.setGeometry(QRect(QPoint(qBound(available.left(), pointer.x() - size.width() / 2, available.right() - size.width()),
                                        qBound(available.top(), pointer.y() - 12, available.bottom() - size.height())),
                                 size));
    }
    window.show();
    window.start();
    return app.exec();
}
