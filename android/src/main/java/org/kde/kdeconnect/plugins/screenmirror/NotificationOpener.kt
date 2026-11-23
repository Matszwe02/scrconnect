/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.app.ActivityOptions
import android.app.Notification
import android.content.Context
import android.os.Build
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import org.kde.kdeconnect.plugins.notifications.NotificationReceiver
import org.kde.kdeconnect.plugins.notifications.NotificationsPlugin

/** Fires a notification's own intent on a display, so that the exact chat or mail opens there. */
object NotificationOpener {
    /** Whether the notification was found and its intent sent. */
    fun open(context: Context, notificationId: String, displayId: Int): Boolean {
        val opened = CountDownLatch(1)
        val ok = AtomicBoolean()
        NotificationReceiver.RunCommand(context) { service ->
            runCatching {
                val sbn = service.activeNotifications.firstOrNull { NotificationsPlugin.getNotificationKeyCompat(it) == notificationId }
                val options = ActivityOptions.makeBasic().setLaunchDisplayId(displayId)
                // Allowed from the background: the setup granted SYSTEM_ALERT_WINDOW
                if (Build.VERSION.SDK_INT >= 36) {
                    options.setPendingIntentBackgroundActivityStartMode(ActivityOptions.MODE_BACKGROUND_ACTIVITY_START_ALLOW_ALWAYS)
                } else if (Build.VERSION.SDK_INT >= 34) {
                    @Suppress("DEPRECATION")
                    options.setPendingIntentBackgroundActivityStartMode(ActivityOptions.MODE_BACKGROUND_ACTIVITY_START_ALLOWED)
                }
                sbn?.notification?.contentIntent?.send(context, 0, null, null, null, null, options.toBundle())?.also {
                    if (sbn.notification.flags and Notification.FLAG_AUTO_CANCEL != 0) service.cancelNotification(sbn.key)
                    ok.set(true)
                }
            }
            opened.countDown()
        }
        opened.await(3, TimeUnit.SECONDS)
        return ok.get()
    }
}
