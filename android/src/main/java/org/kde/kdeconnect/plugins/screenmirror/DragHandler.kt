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
    /** state: "ready" (the window waits for the touch), "failed", "ended" (accepted: an app took the drop). */
    private val report: (id: String, state: String, accepted: Boolean?) -> Unit,
) {
    private val context = context.applicationContext
    private val overlays = HashMap<String, DragOverlay>()
    private val generations = HashMap<String, Int>() // of the drag that [run] may still show; none: it may not
    private var counter = 0

    /** Packet thread: what was prepared before is obsolete. Returns the number to give to [run]. */
    @Synchronized
    fun next(id: String): Int {
        overlays.remove(id)?.cancel()
        return (++counter).also { generations[id] = it }
    }

    /** The pointer left, or the session ended. */
    @Synchronized
    fun cancel(id: String) {
        overlays.remove(id)?.cancel()
        generations.remove(id)
    }

    @Synchronized
    fun closeAll() {
        generations.clear()
        overlays.values.forEach { it.close() }
        overlays.clear()
    }

    /** Off the packet thread: it may fetch a file. [displayId] is where the mirrored screen or app is. */
    fun run(id: String, generation: Int, displayId: Int?, np: NetworkPacket) {
        fun fail(reason: String, e: Exception? = null) = report(id, "failed", null).also { Log.w(TAG, "Cannot drag: $reason", e) }
        if (displayId == null) return fail("the app's display is not ready")
        val prepared = try {
            prepare(np)
        } catch (e: Exception) {
            return fail("the payload cannot be prepared", e)
        } ?: return fail("nothing to drag")
        lateinit var overlay: DragOverlay
        overlay = DragOverlay(context, displayId, prepared.clip, prepared.flags, prepared.label) { accepted ->
            // Not when a newer drag or a cancel has already replaced this one
            if (take(id, overlay)) report(id, "ended", accepted)
        }
        synchronized(this) {
            if (generations[id] != generation) return
            overlays[id] = overlay
        }
        overlay.show { shown ->
            if (shown) return@show report(id, "ready", null)
            take(id, overlay)
            if (synchronized(this) { generations[id] == generation }) fail("the phone cannot draw over other apps here")
        }
    }

    /** Whether [overlay] was still the one of [id]: it is forgotten either way. */
    @Synchronized
    private fun take(id: String, overlay: DragOverlay): Boolean = (overlays[id] === overlay).also { if (it) overlays.remove(id) }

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
        payload.inputStream?.use { input -> file.outputStream().use { input.copyTo(it) } } ?: throw IOException("No file")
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
