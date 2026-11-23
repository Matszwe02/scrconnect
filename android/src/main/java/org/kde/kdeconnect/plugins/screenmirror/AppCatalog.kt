/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.content.Context
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.graphics.Bitmap
import android.graphics.Canvas
import android.util.Base64
import java.io.ByteArrayOutputStream
import kotlinx.serialization.json.JsonObjectBuilder
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import org.kde.kdeconnect.NetworkPacket

/** The apps the computer can open in a window. Icons are slow to draw, so they come separately, only for the apps asked for. */
object AppCatalog {
    private const val ICON_SIZE = 64
    private const val ICONS_PER_PACKET = 20

    fun packets(context: Context, iconsFor: List<String>?, appsType: String, iconsType: String): List<NetworkPacket> {
        val pm = context.packageManager
        val apps = pm.queryIntentActivities(Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER), 0)
            .map { it.activityInfo.applicationInfo }
            .distinctBy { it.packageName }
            .filter { it.packageName != context.packageName }
        fun packet(type: String, key: String, list: List<ApplicationInfo>, entry: JsonObjectBuilder.(ApplicationInfo) -> Unit) =
            NetworkPacket(type).also { np ->
                np[key] = buildJsonArray { list.forEach { add(buildJsonObject { put("package", it.packageName); entry(it) }) } }
            }
        if (iconsFor == null) {
            return listOf(
                packet(appsType, "apps", apps) {
                    put("label", it.loadLabel(pm).toString())
                    put("system", it.flags and ApplicationInfo.FLAG_SYSTEM != 0)
                }
            )
        }
        return apps.filter { it.packageName in iconsFor }.chunked(ICONS_PER_PACKET)
            .map { batch -> packet(iconsType, "icons", batch) { put("icon", icon(context, it)) } }
    }

    private fun icon(context: Context, app: ApplicationInfo): String {
        val bitmap = Bitmap.createBitmap(ICON_SIZE, ICON_SIZE, Bitmap.Config.ARGB_8888)
        app.loadIcon(context.packageManager).apply { setBounds(0, 0, ICON_SIZE, ICON_SIZE) }.draw(Canvas(bitmap))
        val png = ByteArrayOutputStream()
        bitmap.compress(Bitmap.CompressFormat.PNG, 100, png)
        bitmap.recycle()
        return Base64.encodeToString(png.toByteArray(), Base64.NO_WRAP)
    }
}
