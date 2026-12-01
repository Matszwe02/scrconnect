/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.content.ClipData
import android.content.ContentResolver
import android.content.Context
import android.util.Log
import org.kde.kdeconnect.NetworkPacket
import org.kde.kdeconnect.helpers.FilesHelper

/** Turns what was dragged out of an app into the packets that bring it to the computer: files, or else one text. */
object DragOutContent {
    private const val TAG = "KDE/DragOutContent"
    private const val MAX_FILES = 20

    /** Empty when there is nothing that can be read. Opens the files: not on the main thread. */
    fun packets(context: Context, clip: ClipData, type: String): List<NetworkPacket> {
        val items = (0 until clip.itemCount).map(clip::getItemAt)
        val files = items.mapNotNull { it.uri }
            // Never our own files: another app must not be able to hand them to the computer
            .filter { it.scheme == ContentResolver.SCHEME_CONTENT && it.authority?.startsWith(context.packageName) == false }
            .take(MAX_FILES)
            .mapNotNull { uri ->
                val packet = try {
                    FilesHelper.uriToNetworkPacket(context, uri, type)
                } catch (e: Exception) {
                    Log.w(TAG, "Cannot read what was dragged from ${uri.authority}", e)
                    null
                }
                packet?.takeIf {
                    (it.payloadSize <= DragRequest.MAX_FILE_BYTES).also { fits -> if (!fits) it.payload?.close() }
                }
            }
        if (files.isNotEmpty()) return files
        val text = items.mapNotNull { item ->
            item.text?.toString() ?: item.uri?.takeIf { it.scheme == "http" || it.scheme == "https" }?.toString()
        }.joinToString("\n")
        return listOfNotNull(DragRequest.text(text)?.let { NetworkPacket(type).apply { this["text"] = it } })
    }
}
