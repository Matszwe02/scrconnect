/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.content.ClipData
import android.content.Context
import android.graphics.PixelFormat
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.util.Log
import android.view.Display
import android.view.DragEvent
import android.view.View
import android.view.WindowManager
import org.kde.kdeconnect.KdeConnectAccessibilityService

/**
 * The way out of [DragOverlay]: when the computer's pointer leaves a mirror window, or Phone Leap's pointer leaves the phone,
 * with the button held, a transparent window over the display finds out whether the phone is dragging something, and is then
 * where it gets dropped.
 *
 * Android only drops on windows that were told the drag started, and one added during a drag may not be told (seen on
 * Android 16: it gets ENTERED, never STARTED). So the window is added while the press is still held, before an app starts a
 * drag, and lets touches through until [take].
 *
 * While something is dragged, the system's own drop target (split screen on Samsung phones) lies above app overlays and takes
 * the drop, so on the phone's screen the window is an accessibility overlay, which is above it, where that service runs.
 *
 * Every method may be called from any thread.
 */
class DragCatcher(context: Context, private val displayId: Int) {
    /** Called on the main thread, and not after [release] or [close]. */
    interface Listener {
        /** A drag runs and can be released on the window. */
        fun ready()

        /** Nothing is dragged, or the window cannot be shown. */
        fun none()

        /** What was dropped. Its content URIs can be read without a drop permission, which only activities can ask for. */
        fun dropped(clip: ClipData)

        /** The drag ended without a drop on the window. */
        fun lost()
    }

    private val app = context.applicationContext
    private val handler = Handler(Looper.getMainLooper())

    // Main thread only
    private var closed = false
    private var window: Window? = null
    private var listener: Listener? = null
    /** An app has started a drag that this window knows of. */
    @Volatile
    var started = false
        private set

    private class Window(val manager: WindowManager, val view: View, val layout: WindowManager.LayoutParams)

    private val addWindow = Runnable { attach() }
    private val nothing = Runnable { finish { it.none() } }
    private val ready = Runnable { listener?.ready() }
    private val giveUp = Runnable { finish { it.lost() } }

    /** A press began: be there for a drag it may start. Not at once, so that clicks and swipes add no window. */
    fun arm() {
        handler.postDelayed(addWindow, ARM_DELAY_MS)
    }

    /** The pointer left: take the drop, if something is dragged, or is within [noDragMs]. */
    fun take(listener: Listener, noDragMs: Long = NO_DRAG_MS) {
        handler.post {
            if (closed) return@post listener.none()
            this.listener = listener
            handler.removeCallbacks(addWindow)
            if (window == null && !attach()) return@post finish { it.none() }
            setTouchable(true)
            handler.postDelayed(giveUp, MAX_MS)
            // A window that was there when the drag started knows of it by now; a new one is still to be told
            handler.postDelayed(if (started) ready else nothing, if (started) INPUT_SETTLE_MS else noDragMs)
        }
    }

    /** The pointer is back: let touches through again, and stay for the next time it leaves. */
    fun release() {
        handler.post {
            if (closed) return@post
            listener = null
            stopTimers()
            setTouchable(false)
        }
    }

    /** The press is over. A drop on its way to a window that is taking it still arrives. */
    fun disarm() {
        handler.post { if (listener == null) shut() }
    }

    fun close() {
        handler.post { shut() }
    }

    private fun attach(): Boolean {
        if (closed || Build.VERSION.SDK_INT < 24) return false
        val service = KdeConnectAccessibilityService.instance?.takeIf { displayId == Display.DEFAULT_DISPLAY }
        if (service == null && !Settings.canDrawOverlays(app)) return false
        val display = app.getSystemService(DisplayManager::class.java).getDisplay(displayId) ?: return false
        val context = when {
            service != null -> service // only its own context has the token for an accessibility overlay
            displayId == Display.DEFAULT_DISPLAY -> app
            Build.VERSION.SDK_INT >= 30 -> app.createDisplayContext(display).createWindowContext(WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY, null)
            else -> return false
        }
        val layout = WindowManager.LayoutParams(
            WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT,
            if (service != null) WindowManager.LayoutParams.TYPE_ACCESSIBILITY_OVERLAY else WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
            FLAGS or WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE,
            PixelFormat.TRANSLUCENT,
        ).apply {
            alpha = PASS_THROUGH_ALPHA
            // Up to the very edges, under the system bars and the cutout too: Phone Leap drops at an edge
            if (Build.VERSION.SDK_INT >= 30) {
                fitInsetsTypes = 0
                layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            }
        }
        val view = View(context)
        view.setOnDragListener { _, event ->
            if (!closed) onDrag(event)
            true
        }
        val manager = context.getSystemService(WindowManager::class.java)
        try {
            manager.addView(view, layout)
        } catch (e: RuntimeException) {
            Log.w(TAG, "Cannot add the catcher window to display $displayId", e)
            return false
        }
        window = Window(manager, view, layout)
        return true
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

            DragEvent.ACTION_DROP -> event.clipData?.let { clip ->
                finish { it.dropped(clip) }
            }

            DragEvent.ACTION_DRAG_ENDED -> {
                started = false
                if (listener != null) finish { it.lost() }
            }
        }
    }

    private fun setTouchable(touchable: Boolean) {
        val w = window ?: return
        w.layout.flags = if (touchable) FLAGS else FLAGS or WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
        // Android blocks touches that pass through another app's window unless it is see-through enough
        w.layout.alpha = if (touchable) 1f else PASS_THROUGH_ALPHA
        runCatching { w.manager.updateViewLayout(w.view, w.layout) }
    }

    private fun finish(report: (Listener) -> Unit) {
        if (closed) return
        closed = true
        listener?.let(report)
        // Not from within a drag event of the window itself
        handler.post { shut() }
    }

    private fun stopTimers() {
        handler.removeCallbacks(addWindow)
        handler.removeCallbacks(nothing)
        handler.removeCallbacks(ready)
        handler.removeCallbacks(giveUp)
    }

    private fun shut() {
        closed = true
        stopTimers()
        window?.let { runCatching { it.manager.removeView(it.view) } }
        window = null
    }

    private companion object {
        const val TAG = "KDE/DragCatcher"
        const val FLAGS = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or
            WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
        const val PASS_THROUGH_ALPHA = 0.5f
        const val ARM_DELAY_MS = 150L // well within the long press that starts a drag
        const val INPUT_SETTLE_MS = 150L
        const val NO_DRAG_MS = 400L
        const val MAX_MS = 15_000L
    }
}
