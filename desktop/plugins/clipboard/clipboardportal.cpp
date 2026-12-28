/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "clipboardportal.h"
#include "plugin_clipboard_debug.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QBuffer>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusUnixFileDescriptor>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QMimeDatabase>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSocketNotifier>
#include <QUrl>

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>

using namespace Qt::StringLiterals;

static const QString SERVICE = u"org.freedesktop.portal.Desktop"_s;
static const QString PATH = u"/org/freedesktop/portal/desktop"_s;
static const QString CLIPBOARD = u"org.freedesktop.portal.Clipboard"_s;
static const QString REMOTE_DESKTOP = u"org.freedesktop.portal.RemoteDesktop"_s;
static const QString SESSION = u"org.freedesktop.portal.Session"_s;

static const QString PASSWORD_HINT = u"x-kde-passwordManagerHint"_s;
static const QString URI_LIST = u"text/uri-list"_s;
static const QString TEXT = u"text/plain"_s;
static const QString TEXT_UTF8 = u"text/plain;charset=utf-8"_s;
static const QString PNG = u"image/png"_s;

static KConfigGroup stateConfig()
{
    return KSharedConfig::openStateConfig()->group(u"clipboard"_s);
}

static QDBusPendingCallWatcher *call(QObject *parent, const QString &path, const QString &interface, const QString &method, const QVariantList &arguments)
{
    auto message = QDBusMessage::createMethodCall(SERVICE, path, interface, method);
    message.setArguments(arguments);
    auto watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(message), parent);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, watcher, [watcher, method] {
        if (watcher->isError()) {
            qCWarning(KDECONNECT_PLUGIN_CLIPBOARD) << "Clipboard portal:" << method << "failed:" << watcher->error().message();
        }
        watcher->deleteLater();
    });
    return watcher;
}

static void setNonBlocking(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

static QString imageType(const QStringList &types)
{
    return types.contains(PNG) ? PNG : types.value(types.indexOf(QRegularExpression(u"^image/.*"_s)));
}

KSystemClipboard *ClipboardPortal::systemClipboard()
{
    auto clipboard = KSystemClipboard::instance();
    // On Wayland, the QClipboard fallback only works while one of our windows has focus, and the daemon has none
    if (clipboard && clipboard->inherits("QtClipboard") && qGuiApp->platformName().startsWith("wayland"_L1) && QFile::exists(u"/.flatpak-info"_s)) {
        return new ClipboardPortal(qGuiApp);
    }
    return clipboard;
}

ClipboardPortal::ClipboardPortal(QObject *parent)
    : KSystemClipboard(parent)
{
    std::signal(SIGPIPE, SIG_IGN); // an app may stop reading what it pastes

    auto bus = QDBusConnection::sessionBus();
    bus.connect(SERVICE, PATH, CLIPBOARD, u"SelectionOwnerChanged"_s, this, SLOT(ownerChanged(QDBusObjectPath, QVariantMap)));
    bus.connect(SERVICE, PATH, CLIPBOARD, u"SelectionTransfer"_s, this, SLOT(transferRequested(QDBusObjectPath, QString, uint)));

    request(CreateSession, u"CreateSession"_s, {}, {{u"session_handle_token"_s, u"scrconnect%1"_s.arg(QRandomGenerator::global()->generate())}});
}

void ClipboardPortal::request(Step step, const QString &method, QVariantList arguments, QVariantMap options)
{
    m_step = step;
    const QString token = u"scrconnect%1"_s.arg(QRandomGenerator::global()->generate());
    options[u"handle_token"_s] = token;
    arguments << options;

    auto bus = QDBusConnection::sessionBus();
    const QString sender = bus.baseService().mid(1).replace(u'.', u'_');
    bus.connect(SERVICE,
                u"%1/request/%2/%3"_s.arg(PATH, sender, token),
                u"org.freedesktop.portal.Request"_s,
                u"Response"_s,
                this,
                SLOT(response(uint, QVariantMap)));
    auto watcher = call(this, PATH, REMOTE_DESKTOP, method, arguments);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
        if (watcher->isError()) {
            closeSession();
        }
    });
}

void ClipboardPortal::response(uint code, const QVariantMap &results)
{
    if (code != 0) {
        qCWarning(KDECONNECT_PLUGIN_CLIPBOARD) << "Clipboard portal: no permission, the clipboard will not be synced. Code" << code << "at step" << m_step;
        closeSession();
        return;
    }

    if (m_step == CreateSession) {
        m_session = QDBusObjectPath(results.value(u"session_handle"_s).toString());
        QDBusConnection::sessionBus().connect(SERVICE, m_session.path(), SESSION, u"Closed"_s, this, SLOT(sessionClosed()));
        auto watcher = call(this, PATH, CLIPBOARD, u"RequestClipboard"_s, {QVariant::fromValue(m_session), QVariantMap()});
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
            if (m_step == Closed) {
                return;
            }
            if (watcher->isError()) {
                closeSession();
                return;
            }
            QVariantMap options{{u"types"_s, 1u}, {u"persist_mode"_s, 2u}}; // keyboard, until revoked
            if (const QString token = stateConfig().readEntry("RestoreToken"); !token.isEmpty()) {
                options[u"restore_token"_s] = token;
            }
            request(SelectDevices, u"SelectDevices"_s, {QVariant::fromValue(m_session)}, options);
        });
    } else if (m_step == SelectDevices) {
        request(Start, u"Start"_s, {QVariant::fromValue(m_session), QString()}, {});
    } else if (m_step == Start) {
        // Every token works once: the next start needs the new one
        auto config = stateConfig();
        config.writeEntry("RestoreToken", results.value(u"restore_token"_s).toString());
        config.sync();
        if (!results.value(u"clipboard_enabled"_s).toBool()) {
            qCWarning(KDECONNECT_PLUGIN_CLIPBOARD) << "Clipboard portal: this desktop did not enable the clipboard";
            closeSession();
            return;
        }
        m_step = Running;
        if (m_data) {
            setSelection();
        }
    }
}

void ClipboardPortal::closeSession()
{
    if (!m_session.path().isEmpty()) {
        call(this, m_session.path(), SESSION, u"Close"_s, {});
    }
    sessionClosed();
}

void ClipboardPortal::sessionClosed()
{
    m_step = Closed;
    m_session = {};
    m_reader.reset();
}

const QMimeData *ClipboardPortal::mimeData(QClipboard::Mode mode) const
{
    return mode == QClipboard::Clipboard ? m_data.get() : nullptr;
}

void ClipboardPortal::clear(QClipboard::Mode mode)
{
    setMimeData(new QMimeData, mode);
}

void ClipboardPortal::setMimeData(QMimeData *mime, QClipboard::Mode mode)
{
    std::shared_ptr<QMimeData> data(mime);
    if (mode != QClipboard::Clipboard) {
        return;
    }

    // Received images are in this sandbox's own /tmp, where other apps cannot open them: offer the image itself
    if (const auto urls = data->urls(); urls.size() == 1 && urls.first().isLocalFile()) {
        QFile file(urls.first().toLocalFile());
        const QString type = QMimeDatabase().mimeTypeForFile(file.fileName()).name();
        if (type.startsWith("image/"_L1) && file.open(QIODevice::ReadOnly)) {
            data = std::make_shared<QMimeData>();
            data->setData(type, file.readAll());
        }
    }

    m_reader.reset();
    m_data = data;
    if (m_step == Running) {
        setSelection();
    }
}

void ClipboardPortal::setSelection()
{
    QStringList types = m_data->formats();
    if (m_data->hasText()) {
        types << TEXT_UTF8;
    }
    if (!imageType(types).isEmpty() && !types.contains(PNG)) {
        types << PNG; // the one that every app takes, converted on demand
    }
    call(this, PATH, CLIPBOARD, u"SetSelection"_s, {QVariant::fromValue(m_session), QVariantMap{{u"mime_types"_s, types}}});
}

void ClipboardPortal::transferRequested(const QDBusObjectPath &session, const QString &mimeType, uint serial)
{
    if (session != m_session) {
        return;
    }

    QByteArray content;
    if (m_data && mimeType.startsWith(TEXT)) {
        content = m_data->text().toUtf8();
    } else if (m_data) {
        content = m_data->data(mimeType);
        if (content.isEmpty() && mimeType == PNG) {
            QBuffer buffer(&content);
            QImage::fromData(m_data->data(imageType(m_data->formats()))).save(&buffer, "PNG");
        }
    }
    if (content.isEmpty()) {
        transferDone(serial, false);
        return;
    }

    auto watcher = call(this, PATH, CLIPBOARD, u"SelectionWrite"_s, {QVariant::fromValue(m_session), serial});
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, content, serial] {
        const QDBusPendingReply<QDBusUnixFileDescriptor> reply = *watcher;
        if (reply.isError()) {
            transferDone(serial, false);
            return;
        }
        const QDBusUnixFileDescriptor fd = reply.value();
        setNonBlocking(fd.fileDescriptor());
        auto notifier = new QSocketNotifier(fd.fileDescriptor(), QSocketNotifier::Write, this);
        connect(notifier, &QSocketNotifier::activated, this, [this, notifier, fd, content, serial, written = qsizetype(0)]() mutable {
            const auto size = write(fd.fileDescriptor(), content.constData() + written, content.size() - written);
            if (size < 0 && (errno == EAGAIN || errno == EINTR)) {
                return;
            }
            written += qMax<qsizetype>(size, 0);
            if (size < 0 || written == content.size()) {
                notifier->setEnabled(false);
                notifier->deleteLater(); // closes our end of the pipe too
                transferDone(serial, size >= 0);
            }
        });
    });
}

void ClipboardPortal::transferDone(uint serial, bool success)
{
    call(this, PATH, CLIPBOARD, u"SelectionWriteDone"_s, {QVariant::fromValue(m_session), serial, success});
}

void ClipboardPortal::ownerChanged(const QDBusObjectPath &session, const QVariantMap &options)
{
    if (session != m_session) {
        return;
    }
    m_reader.reset();
    if (options.value(u"session_is_owner"_s).toBool()) {
        return;
    }

    // Only what ClipboardListener looks at, in its order of preference
    const QStringList offered = options.value(u"mime_types"_s).toStringList();
    QStringList wanted;
    if (offered.contains(PASSWORD_HINT)) {
        wanted << PASSWORD_HINT;
    }
    if (offered.contains(URI_LIST)) {
        wanted << URI_LIST;
    } else if (const QString image = imageType(offered); !image.isEmpty()) {
        wanted << image;
    } else if (offered.contains(TEXT_UTF8)) {
        wanted << TEXT_UTF8;
    } else if (offered.contains(TEXT)) {
        wanted << TEXT;
    }
    m_reader = std::make_unique<QObject>();
    read(std::make_shared<QMimeData>(), wanted);
}

void ClipboardPortal::read(const std::shared_ptr<QMimeData> &data, QStringList types)
{
    if (types.isEmpty()) {
        m_data = data;
        Q_EMIT changed(QClipboard::Clipboard);
        return;
    }

    const QString type = types.takeFirst();
    auto finish = [this, data, types, type](const QByteArray &content) {
        if (type == PASSWORD_HINT) {
            data->setData(type, content.isEmpty() ? "secret"_ba : content); // unreadable: better not to share it
        } else if (type.startsWith("image/"_L1)) {
            data->setImageData(QImage::fromData(content));
        } else if (type.startsWith(TEXT)) {
            data->setText(QString::fromUtf8(content));
        } else {
            data->setData(type, content);
        }
        read(data, types);
    };

    auto watcher = call(m_reader.get(), PATH, CLIPBOARD, u"SelectionRead"_s, {QVariant::fromValue(m_session), type});
    connect(watcher, &QDBusPendingCallWatcher::finished, m_reader.get(), [this, watcher, finish] {
        const QDBusPendingReply<QDBusUnixFileDescriptor> reply = *watcher;
        if (reply.isError()) {
            finish({});
            return;
        }
        const QDBusUnixFileDescriptor fd = reply.value();
        setNonBlocking(fd.fileDescriptor());
        auto notifier = new QSocketNotifier(fd.fileDescriptor(), QSocketNotifier::Read, m_reader.get());
        connect(notifier, &QSocketNotifier::activated, m_reader.get(), [notifier, fd, finish, content = QByteArray()]() mutable {
            char buffer[65536];
            const auto size = ::read(fd.fileDescriptor(), buffer, sizeof(buffer));
            if (size > 0) {
                content.append(buffer, size);
            } else if (size == 0 || (errno != EAGAIN && errno != EINTR)) {
                notifier->setEnabled(false);
                notifier->deleteLater();
                finish(content);
            }
        });
    });
}

#include "moc_clipboardportal.cpp"
