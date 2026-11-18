/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.content.ClipData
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
import android.os.SystemClock
import android.provider.Settings
import android.util.Log
import android.view.Display
import android.view.DragEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewTreeObserver
import android.view.WindowManager

/**
 * What lets the computer drag something onto an app of the phone, the way Samsung's drag and drop between windows does: a
 * transparent window over a display, which only starts a global drag on the first touch it gets. The window then stops being
 * touchable, so the rest of the touch (injected by the mirror) drags over the app below, and that app receives the drop.
 *
 * It has to be an overlay: with an activity in front, the app below is paused and takes no drop. The app is not focused
 * either, so the keyboard stays where it was. Needs "draw over other apps" (the setup grants it) and Android 7.
 *
 * Every method may be called from any thread.
 */
class DragOverlay(
    context: Context,
    private val displayId: Int,
    private val clip: ClipData,
    private val flags: Int,
    private val label: String,
    /** The drag is over: whether an app accepted the drop. Not called after [cancel]. */
    private val onEnded: (accepted: Boolean) -> Unit,
) {
    private val app = context.applicationContext
    private val handler = Handler(Looper.getMainLooper())
    private val flow = DragFlow()

    @Volatile
    private var closed = false
    private var cancelled = false
    private var attached: Attached? = null
    private var dragging = false
    private var dragStart = 0L
    private val giveUp = Runnable { detach() }

    /**
     * [done] runs on the main thread: whether the window is up and takes the touch. Only once it has drawn its first frame does
     * it: a window gets input after that, and a touch sooner would go to the app below, together with the rest of its gesture.
     */
    fun show(done: (Boolean) -> Unit) {
        handler.post {
            val shown = !closed && attach { done(true) }
            if (!shown) done(false)
        }
    }

    /** The computer's pointer left without dropping. */
    fun cancel() {
        closed = true
        handler.post {
            cancelled = true
            val v = attached?.view
            if (v != null && dragging && Build.VERSION.SDK_INT >= 24) v.cancelDragAndDrop() else detach()
        }
    }

    fun close() {
        closed = true
        handler.post { detach() }
    }

    private fun attach(ready: () -> Unit): Boolean {
        if (Build.VERSION.SDK_INT < 24 || !Settings.canDrawOverlays(app)) return false
        val display = app.getSystemService(DisplayManager::class.java).getDisplay(displayId) ?: return false
        // An app window lives on a virtual display of its own, which only a window context of that display can draw on
        val context = when {
            displayId == Display.DEFAULT_DISPLAY -> app
            Build.VERSION.SDK_INT >= 30 -> app.createDisplayContext(display).createWindowContext(WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY, null)
            else -> return false
        }
        val layout = WindowManager.LayoutParams(
            WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT,
            WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
            PixelFormat.TRANSLUCENT,
        )
        val overlay = View(context)
        overlay.setOnTouchListener { v, event ->
            if (event.actionMasked == MotionEvent.ACTION_DOWN && flow.onDown()) {
                Log.i(TAG, "Touch on the window of display $displayId: starting the drag")
                startDrag(v)
            }
            true
        }
        overlay.setOnDragListener { _, event ->
            when (event.action) {
                DragEvent.ACTION_DRAG_STARTED -> true
                DragEvent.ACTION_DRAG_ENDED -> {
                    Log.i(TAG, "Drag ended after ${SystemClock.elapsedRealtime() - dragStart} ms: accepted ${event.result}, cancelled $cancelled")
                    if (flow.onEnded() && !cancelled) onEnded(event.result)
                    handler.post { detach() }
                    true
                }
                else -> false
            }
        }
        val manager = context.getSystemService(WindowManager::class.java)
        try {
            manager.addView(overlay, layout)
        } catch (e: RuntimeException) {
            Log.w(TAG, "Cannot add the drag window to display $displayId", e)
            return false
        }
        attached = Attached(manager, overlay, layout)
        var reported = false
        val report = Runnable {
            if (!reported && !closed) {
                reported = true
                Log.i(TAG, "The window of display $displayId takes touches")
                ready()
            }
        }
        overlay.viewTreeObserver.addOnPreDrawListener(object : ViewTreeObserver.OnPreDrawListener {
            override fun onPreDraw(): Boolean {
                overlay.viewTreeObserver.removeOnPreDrawListener(this)
                handler.postDelayed(report, INPUT_SETTLE_MS)
                return true
            }
        })
        handler.postDelayed(report, INPUT_FALLBACK_MS) // a window that is never drawn (hidden display): carry on
        // The computer's pointer is expected right away; without it the window must not stay in the way of the phone's screen
        handler.postDelayed(giveUp, WAIT_MS)
        return true
    }

    private fun startDrag(v: View) {
        handler.removeCallbacks(giveUp)
        val started = Build.VERSION.SDK_INT >= 24 && v.startDragAndDrop(clip, Shadow(v, label), null, flags)
        if (!started) {
            Log.w(TAG, "startDragAndDrop refused")
            onEnded(false)
            return detach()
        }
        dragging = true
        dragStart = SystemClock.elapsedRealtime()
        // The window must not be the drop target itself
        attached?.let {
            it.params.flags = it.params.flags or WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
            runCatching { it.manager.updateViewLayout(it.view, it.params) }
        }
        handler.postDelayed(giveUp, DRAG_MAX_MS)
    }

    private fun detach() {
        closed = true
        handler.removeCallbacks(giveUp)
        attached?.let { runCatching { it.manager.removeView(it.view) } }
        attached = null
    }

    /** The window as it was added. */
    private class Attached(val manager: WindowManager, val view: View, val params: WindowManager.LayoutParams)

    /** A small rounded label under the pointer. */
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

    private companion object {
        const val TAG = "KDE/DragOverlay"
        const val INPUT_SETTLE_MS = 120L
        const val INPUT_FALLBACK_MS = 600L
        const val WAIT_MS = 15_000L
        const val DRAG_MAX_MS = 60_000L
    }
}
