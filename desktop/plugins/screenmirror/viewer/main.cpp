/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include <KLocalizedString>

#include <QApplication>
#include <QCommandLineParser>
#include <QScreen>

#include "applauncherdialog.h"
#include "dbusinterfaces.h"
#include "dragcarry.h"
#include "mirrorwindow.h"

using namespace Qt::StringLiterals;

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
    parser.addOption({u"attach"_s, i18n("Show a session the daemon started"), u"id"_s});
    parser.addOption({u"handoff"_s, i18n("App hand-off: open the window under the pointer at this position and let it follow the pointer"), u"x,y"_s});
    parser.addOption({u"ghost"_s, i18n("With --handoff: show a blank window right away; the app is attached to it over D-Bus"), u"token"_s});
    parser.addOption({u"carry"_s, i18n("Drag the files given as arguments, under the pointer")});
    parser.addOption({u"carry-text"_s, i18n("Drag the text in this file, under the pointer"), u"file"_s});
    parser.process(app);

    if (parser.isSet(u"carry"_s) || parser.isSet(u"carry-text"_s)) {
        return carryDrag(parser.positionalArguments(), parser.value(u"carry-text"_s));
    }

    MirrorOptions options{parser.value(u"device"_s), parser.value(u"app"_s), parser.value(u"label"_s), parser.value(u"attach"_s)};
    if (options.deviceId.isEmpty()) {
        QDBusPendingReply<QStringList> devices = DaemonDbusInterface().devices(true, true);
        devices.waitForFinished();
        if (!devices.isValid() || devices.value().isEmpty()) {
            qCritical("No connected phone");
            return 1;
        }
        options.deviceId = devices.value().constFirst();
    }
    options.ghostToken = parser.value(u"ghost"_s);
    if (options.packageName.isEmpty() && options.ghostToken.isEmpty() && !parser.isSet(u"screen"_s)) {
        AppLauncherDialog picker(options.deviceId);
        if (picker.exec() != QDialog::Accepted || picker.package().isEmpty()) {
            return 0;
        }
        options.packageName = picker.package();
        options.label = picker.label();
    }

    MirrorWindow window(options);
    if (const QStringList position = parser.value(u"handoff"_s).split(u','); position.size() == 2) {
        const QPoint pointer(position[0].toInt(), position[1].toInt());
        const QScreen *screen = QGuiApplication::screenAt(pointer) ? QGuiApplication::screenAt(pointer) : QGuiApplication::primaryScreen();
        const QRect available = screen->availableGeometry();
        const QSize size = QSize(430, 820).boundedTo(available.size());
        window.setGeometry(QRect(QPoint(pointer.x() - size.width() / 2, pointer.y() - 12), size));
        window.move(qBound(available.left(), window.x(), available.right() - size.width()), qBound(available.top(), window.y(), available.bottom() - size.height()));
        window.followPointer();
    }
    window.show();
    window.start();
    return app.exec();
}
