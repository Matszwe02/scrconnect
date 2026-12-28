/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <KSystemClipboard>
#include <QDBusObjectPath>
#include <QMimeData>
#include <QVariantMap>

#include <memory>

class QDBusPendingCallWatcher;

/**
 * The clipboard through the desktop portal, for sandboxes that the compositor gives no clipboard access in the background.
 *
 * The portal only offers the clipboard as a part of a remote desktop session, which has to ask for an input device: the
 * keyboard is requested and never used. The user is asked once, then the saved token restores the permission.
 */
class ClipboardPortal : public KSystemClipboard
{
    Q_OBJECT

public:
    /// KSystemClipboard::instance(), or the portal if that one cannot work in this sandbox
    static KSystemClipboard *systemClipboard();

    void setMimeData(QMimeData *mime, QClipboard::Mode mode) override;
    void clear(QClipboard::Mode mode) override;
    const QMimeData *mimeData(QClipboard::Mode mode) const override;

private Q_SLOTS:
    void response(uint code, const QVariantMap &results);
    void sessionClosed();
    void ownerChanged(const QDBusObjectPath &session, const QVariantMap &options);
    void transferRequested(const QDBusObjectPath &session, const QString &mimeType, uint serial);

private:
    enum Step {
        CreateSession,
        SelectDevices,
        Start,
        Running,
        Closed,
    };

    explicit ClipboardPortal(QObject *parent);
    void request(Step step, const QString &method, QVariantList arguments, QVariantMap options);
    void closeSession();
    void setSelection();
    void read(const std::shared_ptr<QMimeData> &data, QStringList types);
    void transferDone(uint serial, bool success);

    Step m_step = CreateSession;
    QDBusObjectPath m_session;
    std::shared_ptr<QMimeData> m_data;
    std::unique_ptr<QObject> m_reader; // owns the reads in progress: a newer clipboard cancels them
};
