/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.content.ClipData
import android.content.ClipDescription
import android.content.Context
import android.util.Log
import android.view.View
import android.webkit.MimeTypeMap
import androidx.core.content.FileProvider
import java.io.File
import java.io.IOException
import java.security.SecureRandom
import org.kde.kdeconnect.NetworkPacket

/**
 * Prepares what the computer drags over a mirror window and puts it in a [DragOverlay]. Files are kept in the cache and handed
 * to the app that takes the drop through the FileProvider.
 *
 * Each begin and cancel for a session is numbered on the packet thread: a begin that is still fetching its file when the
 * pointer has already left (or came back) finds its number outdated, and drops what it has.
 */
class DragHandler(
    context: Context,
    /** state: "ready" (the window waits for the touch), "failed" (message), "ended" (accepted: an app took the drop). */
    private val report: (id: String, state: String, accepted: Boolean?, message: String?) -> Unit,
) {
    private val context = context.applicationContext
    private val overlays = HashMap<String, DragOverlay>()
    private val generations = HashMap<String, Int>()

    /** Packet thread: what was prepared before is obsolete. Returns the number to give to [run]. */
    fun next(id: String): Int {
        val old: DragOverlay?
        val generation: Int
        synchronized(this) {
            generation = (generations[id] ?: 0) + 1
            generations[id] = generation
            old = overlays.remove(id)
        }
        old?.cancel()
        return generation
    }

    /** The pointer left, or the session ended. */
    fun cancel(id: String) {
        next(id)
    }

    fun closeAll() {
        val all = synchronized(this) {
            generations.keys.forEach { generations[it] = generations.getValue(it) + 1 }
            overlays.values.toList().also { overlays.clear() }
        }
        all.forEach { it.close() }
    }

    /** Off the packet thread: it may fetch a file. [displayId] is where the mirrored screen or app is. */
    fun run(id: String, generation: Int, displayId: Int?, np: NetworkPacket) {
        if (displayId == null) return report(id, "failed", null, "The app's display is not ready")
        val prepared = try {
            prepare(np)
        } catch (e: Exception) {
            Log.w(TAG, "Cannot prepare the drag", e)
            return report(id, "failed", null, e.message)
        } ?: return report(id, "failed", null, "Nothing to drag")
        lateinit var overlay: DragOverlay
        overlay = DragOverlay(context, displayId, prepared.clip, prepared.flags, prepared.label) { accepted ->
            // Not when a newer drag or a cancel has already replaced this one
            val mine = synchronized(this) { overlays[id] === overlay && overlays.remove(id) != null }
            if (mine) report(id, "ended", accepted, null)
        }
        synchronized(this) {
            if (generations[id] != generation) return
            overlays[id] = overlay
        }
        overlay.show { shown ->
            if (shown) return@show report(id, "ready", null, null)
            val current = synchronized(this) {
                if (overlays[id] === overlay) overlays.remove(id)
                generations[id] == generation
            }
            if (current) report(id, "failed", null, "The phone cannot draw over other apps here")
        }
    }

    private class Prepared(val clip: ClipData, val flags: Int, val label: String)

    /** Null when there is nothing to drag. */
    private fun prepare(np: NetworkPacket): Prepared? {
        if (np.getString("kind", "") != "file") {
            val text = DragRequest.text(np.getStringOrNull("text")) ?: return null
            return Prepared(ClipData.newPlainText("SCR Connect", text), View.DRAG_FLAG_GLOBAL, DragRequest.label(text))
        }
        val file = store(np)
        val type = DragRequest.cleanMime(np.getStringOrNull("mime"))
            ?: MimeTypeMap.getSingleton().getMimeTypeFromExtension(file.extension.lowercase())
            ?: "application/octet-stream"
        val uri = FileProvider.getUriForFile(context, "${context.packageName}.fileprovider", file)
        return Prepared(ClipData(ClipDescription(file.name, arrayOf(type)), ClipData.Item(uri)), View.DRAG_FLAG_GLOBAL or View.DRAG_FLAG_GLOBAL_URI_READ, DragRequest.label(file.name))
    }

    private fun store(np: NetworkPacket): File {
        val payload = np.payload ?: throw IOException("No file")
        if (np.payloadSize !in 1..DragRequest.MAX_FILE_BYTES) throw IOException("The file is too large")
        val root = File(context.cacheDir, "drag")
        purge(root)
        val dir = File(root, "%08x".format(SecureRandom().nextInt())).apply { mkdirs() }
        val file = File(dir, DragRequest.cleanName(np.getStringOrNull("name")))
        try {
            payload.inputStream?.use { input -> file.outputStream().use { input.copyTo(it) } } ?: throw IOException("No file")
        } finally {
            payload.close()
        }
        return file
    }

    /** An app may read the file a while after the drop: only files of hours ago go. */
    private fun purge(root: File) {
        val limit = System.currentTimeMillis() - KEEP_MS
        root.listFiles()?.filter { it.lastModified() < limit }?.forEach { it.deleteRecursively() }
    }

    private companion object {
        const val TAG = "KDE/DragHandler"
        const val KEEP_MS = 60 * 60 * 1000L
    }
}
