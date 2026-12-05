/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.content.ClipData
import android.content.ClipDescription
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.PixelFormat
import android.graphics.Point
import android.graphics.RectF
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.util.Log
import android.view.Display
import android.view.DragEvent
import android.view.MotionEvent
import android.view.View
import android.view.WindowManager
import android.view.WindowManager.LayoutParams
import android.webkit.MimeTypeMap
import androidx.core.content.FileProvider
import androidx.core.view.doOnPreDraw
import java.io.File
import java.security.SecureRandom
import org.kde.kdeconnect.KdeConnectAccessibilityService
import org.kde.kdeconnect.NetworkPacket

private const val TAG = "KDE/MirrorDrag"
private const val OVERLAY_FLAGS = LayoutParams.FLAG_NOT_FOCUSABLE or LayoutParams.FLAG_LAYOUT_IN_SCREEN or LayoutParams.FLAG_LAYOUT_NO_LIMITS

private class Overlay(val manager: WindowManager, val view: View, val layout: LayoutParams) {
    fun update(change: LayoutParams.() -> Unit) {
        layout.change()
        runCatching { manager.updateViewLayout(view, layout) }
    }

    fun remove() = runCatching { manager.removeView(view) }

    companion object {
        fun add(app: Context, displayId: Int, service: Context?, configure: LayoutParams.() -> Unit = {}, setUp: View.() -> Unit): Overlay? {
            if (Build.VERSION.SDK_INT < 24 || (service == null && !Settings.canDrawOverlays(app))) return null
            val display = app.getSystemService(DisplayManager::class.java).getDisplay(displayId) ?: return null
            val context = when {
                service != null -> service
                displayId == Display.DEFAULT_DISPLAY -> app
                Build.VERSION.SDK_INT >= 30 -> app.createDisplayContext(display).createWindowContext(LayoutParams.TYPE_APPLICATION_OVERLAY, null)
                else -> return null
            }
            val type = if (service != null) LayoutParams.TYPE_ACCESSIBILITY_OVERLAY else LayoutParams.TYPE_APPLICATION_OVERLAY
            val layout = LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT, type, OVERLAY_FLAGS, PixelFormat.TRANSLUCENT).apply(configure)
            val view = View(context).apply(setUp)
            val manager = context.getSystemService(WindowManager::class.java)
            return runCatching { manager.addView(view, layout) }.onFailure { Log.w(TAG, "Cannot add a window to display $displayId", it) }
                .getOrNull()?.let { Overlay(manager, view, layout) }
        }
    }
}

object DragRequest {
    const val MAX_TEXT = 100_000
    const val MAX_FILE_BYTES = 50L * 1024 * 1024
    private const val MAX_LABEL = 14
    private const val MAX_NAME = 100
    private val MIME = Regex("[a-z0-9][a-z0-9!#$&^_.+-]*/[a-z0-9][a-z0-9!#$&^_.+-]*")

    fun text(text: String?): String? = text?.takeIf { it.isNotBlank() }?.take(MAX_TEXT)

    fun label(text: String): String = text.replace(Regex("\\s+"), " ").trim().let { if (it.length > MAX_LABEL) it.take(MAX_LABEL - 1) + "…" else it }

    fun cleanName(name: String?): String {
        val clean = name.orEmpty().substringAfterLast('/').substringAfterLast('\\').filter { it >= ' ' && it != '\u007f' }.trim().trimStart('.')
        if (clean.isEmpty()) return "file"
        if (clean.length <= MAX_NAME) return clean
        val extension = clean.substringAfterLast('.', "").takeIf { it.length in 1..10 }?.let { ".$it" } ?: ""
        return clean.take(MAX_NAME - extension.length) + extension
    }

    fun cleanMime(mime: String?): String? = mime?.trim()?.lowercase()?.takeIf { MIME.matches(it) && !it.endsWith("/*") }
}

/** Prepares what the computer drags over a mirror window; a newer begin/cancel token makes a slow one drop its result. */
class DragHandler(
    context: Context,
    private val report: (id: String, state: String, accepted: Boolean?) -> Unit,
) {
    private val context = context.applicationContext
    private val overlays = HashMap<String, DragOverlay>()
    private val generations = HashMap<String, Any>()

    @Synchronized
    fun next(id: String): Any {
        overlays.remove(id)?.cancel()
        return Any().also { generations[id] = it }
    }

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

    fun run(id: String, generation: Any, displayId: Int?, np: NetworkPacket) {
        fun fail() = report(id, "failed", null)
        if (displayId == null) return fail()
        val prepared = runCatching { prepare(np) }.onFailure { Log.w(TAG, "Cannot prepare the drag", it) }.getOrNull() ?: return fail()
        lateinit var overlay: DragOverlay
        overlay = DragOverlay(context, displayId, prepared.first, prepared.second) { accepted ->
            if (take(id, overlay)) report(id, "ended", accepted)
        }
        synchronized(this) {
            if (generations[id] !== generation) return
            overlays[id] = overlay
        }
        overlay.show { shown ->
            if (shown) return@show report(id, "ready", null)
            take(id, overlay)
            if (synchronized(this) { generations[id] === generation }) fail()
        }
    }

    @Synchronized
    private fun take(id: String, overlay: DragOverlay): Boolean = (overlays[id] === overlay).also { if (it) overlays.remove(id) }

    private fun prepare(np: NetworkPacket): Pair<ClipData, String>? {
        if (np.getString("kind", "") != "file") {
            val text = DragRequest.text(np.getStringOrNull("text")) ?: return null
            return ClipData.newPlainText("SCR Connect", text) to DragRequest.label(text)
        }
        val payload = np.payload ?: return null
        if (np.payloadSize !in 1..DragRequest.MAX_FILE_BYTES) return null
        val root = File(context.cacheDir, "drag")
        // Apps may read the file a while after the drop
        val limit = System.currentTimeMillis() - 60 * 60 * 1000L
        root.listFiles()?.filter { it.lastModified() < limit }?.forEach { it.deleteRecursively() }
        val file = File(File(root, "%08x".format(SecureRandom().nextInt())).apply { mkdirs() }, DragRequest.cleanName(np.getStringOrNull("name")))
        payload.inputStream?.use { input -> file.outputStream().use { input.copyTo(it) } } ?: return null
        val type = DragRequest.cleanMime(np.getStringOrNull("mime"))
            ?: MimeTypeMap.getSingleton().getMimeTypeFromExtension(file.extension.lowercase())
            ?: "application/octet-stream"
        val uri = FileProvider.getUriForFile(context, "${context.packageName}.fileprovider", file)
        return ClipData(ClipDescription(file.name, arrayOf(type)), ClipData.Item(uri)) to DragRequest.label(file.name)
    }
}

/**
 * A transparent overlay that starts a global drag on its first touch, then turns untouchable so the injected rest of the
 * gesture drops on the app below. It must be an overlay: an activity in front would pause that app.
 */
class DragOverlay(
    context: Context,
    private val displayId: Int,
    private val clip: ClipData,
    private val label: String,
    private val onEnded: (accepted: Boolean) -> Unit,
) {
    private val app = context.applicationContext
    private val handler = Handler(Looper.getMainLooper())

    @Volatile
    private var closed = false
    private var window: Overlay? = null
    private var touched = false
    private var dragging = false
    private val giveUp = Runnable { detach() }

    // Reports ready only after the first frame: a touch sooner would go to the app below
    fun show(done: (Boolean) -> Unit) = handler.post { if (closed || !attach { done(true) }) done(false) }

    fun cancel() {
        closed = true
        handler.post {
            val v = window?.view
            if (v != null && dragging && Build.VERSION.SDK_INT >= 24) v.cancelDragAndDrop() else detach()
        }
    }

    fun close() {
        closed = true
        handler.post { detach() }
    }

    private fun attach(ready: () -> Unit): Boolean {
        val w = Overlay.add(app, displayId, null) {
            setOnTouchListener { v, event ->
                if (event.actionMasked == MotionEvent.ACTION_DOWN && !touched) {
                    touched = true
                    startDrag(v)
                }
                true
            }
            setOnDragListener { _, event ->
                when (event.action) {
                    DragEvent.ACTION_DRAG_STARTED -> true
                    DragEvent.ACTION_DRAG_ENDED -> {
                        if (dragging && !closed) onEnded(event.result)
                        dragging = false
                        handler.post { detach() }
                        true
                    }
                    else -> false
                }
            }
        } ?: return false
        window = w
        var reported = false
        val report = Runnable {
            if (!reported && !closed) {
                reported = true
                ready()
            }
        }
        w.view.doOnPreDraw { handler.postDelayed(report, 120) }
        handler.postDelayed(report, 600)
        handler.postDelayed(giveUp, 15_000)
        return true
    }

    private fun startDrag(v: View) {
        handler.removeCallbacks(giveUp)
        val flags = View.DRAG_FLAG_GLOBAL or if (clip.getItemAt(0).uri != null) View.DRAG_FLAG_GLOBAL_URI_READ else 0
        if (Build.VERSION.SDK_INT < 24 || !v.startDragAndDrop(clip, Shadow(v, label), null, flags)) {
            onEnded(false)
            return detach()
        }
        dragging = true
        window?.update { this.flags = this.flags or LayoutParams.FLAG_NOT_TOUCHABLE }
        handler.postDelayed(giveUp, 60_000)
    }

    private fun detach() {
        closed = true
        handler.removeCallbacks(giveUp)
        window?.remove()
        window = null
    }

    private class Shadow(view: View, private val label: String) : View.DragShadowBuilder(view) {
        private val density = view.resources.displayMetrics.density
        private val width = (140 * density).toInt()
        private val height = (48 * density).toInt()
        private val background = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(0xE0, 0x30, 0x30, 0x30) }
        private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.WHITE
            textSize = 16 * density
            textAlign = Paint.Align.CENTER
        }

        override fun onProvideShadowMetrics(size: Point, touch: Point) {
            size.set(width, height)
            touch.set(width / 2, height / 2)
        }

        override fun onDrawShadow(canvas: Canvas) {
            canvas.drawRoundRect(RectF(0f, 0f, width.toFloat(), height.toFloat()), 12 * density, 12 * density, background)
            canvas.drawText(label, width / 2f, height / 2f + text.textSize / 3, text)
        }
    }
}

/**
 * Catches drags out of the phone. Added while the press is held, since Android only drops on windows that saw the drag
 * start; an accessibility overlay on the phone's screen, to sit above Samsung's split-screen drop target.
 */
class DragCatcher(context: Context, private val displayId: Int) {
    interface Listener {
        fun ready()
        fun none()
        fun dropped(clip: ClipData)
        fun lost()
    }

    private val app = context.applicationContext
    private val handler = Handler(Looper.getMainLooper())

    private var closed = false
    private var window: Overlay? = null
    private var listener: Listener? = null

    @Volatile
    var started = false
        private set

    private val addWindow = Runnable { attach() }
    private val nothing = Runnable { finish { it.none() } }
    private val ready = Runnable { listener?.ready() }
    private val giveUp = Runnable { finish { it.lost() } }

    fun arm() = handler.postDelayed(addWindow, 150)

    fun take(listener: Listener, noDragMs: Long = 400) {
        handler.post {
            if (closed) return@post listener.none()
            this.listener = listener
            handler.removeCallbacks(addWindow)
            if (window == null && !attach()) return@post finish { it.none() }
            setTouchable(true)
            handler.postDelayed(giveUp, 15_000)
            handler.postDelayed(if (started) ready else nothing, if (started) INPUT_SETTLE_MS else noDragMs)
        }
    }

    fun release() {
        handler.post {
            if (closed) return@post
            listener = null
            stopTimers()
            setTouchable(false)
        }
    }

    fun disarm() = handler.post { if (listener == null) shut() }

    fun close() = handler.post { shut() }

    private fun attach(): Boolean {
        if (closed) return false
        val service = KdeConnectAccessibilityService.instance?.takeIf { displayId == Display.DEFAULT_DISPLAY }
        window = Overlay.add(app, displayId, service, {
            flags = flags or LayoutParams.FLAG_NOT_TOUCHABLE
            alpha = PASS_THROUGH_ALPHA
            // Share input devices drops at an edge
            if (Build.VERSION.SDK_INT >= 30) {
                fitInsetsTypes = 0
                layoutInDisplayCutoutMode = LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            }
        }) {
            setOnDragListener { _, event ->
                if (!closed) onDrag(event)
                true
            }
        }
        return window != null
    }

    private fun onDrag(event: DragEvent) {
        when (event.action) {
            DragEvent.ACTION_DRAG_STARTED -> if (!started) {
                started = true
                if (listener != null) {
                    handler.removeCallbacks(nothing)
                    handler.postDelayed(ready, INPUT_SETTLE_MS)
                }
            }

            DragEvent.ACTION_DROP -> event.clipData?.let { clip -> finish { it.dropped(clip) } }

            DragEvent.ACTION_DRAG_ENDED -> {
                started = false
                if (listener != null) finish { it.lost() }
            }
        }
    }

    private fun setTouchable(touchable: Boolean) = window?.update {
        flags = if (touchable) OVERLAY_FLAGS else OVERLAY_FLAGS or LayoutParams.FLAG_NOT_TOUCHABLE
        // Android blocks touches through another app's window unless it is see-through enough
        alpha = if (touchable) 1f else PASS_THROUGH_ALPHA
    }

    private fun finish(report: (Listener) -> Unit) {
        if (closed) return
        closed = true
        listener?.let(report)
        handler.post { shut() }
    }

    private fun stopTimers() = listOf(addWindow, nothing, ready, giveUp).forEach(handler::removeCallbacks)

    private fun shut() {
        closed = true
        stopTimers()
        window?.remove()
        window = null
    }

    private companion object {
        const val PASS_THROUGH_ALPHA = 0.5f
        const val INPUT_SETTLE_MS = 150L
    }
}
