/*
 * SPDX-FileCopyrightText: 2026 Youssef Al-Bor3y <youssefelbor3y@protonmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.inputdevicesreceiver

import android.content.ClipData
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.DisplayMetrics
import android.view.Display
import androidx.annotation.RequiresApi
import androidx.core.content.getSystemService
import org.kde.kdeconnect.KdeConnectAccessibilityService
import org.kde.kdeconnect.NetworkPacket
import org.kde.kdeconnect.plugins.Plugin
import org.kde.kdeconnect.plugins.PluginFactory.LoadablePlugin
import org.kde.kdeconnect.plugins.mousereceiver.MouseReceiverPlugin
import org.kde.kdeconnect.plugins.screenmirror.DragCatcher
import org.kde.kdeconnect.plugins.screenmirror.ScreenMirrorPlugin
import org.kde.kdeconnect.scrcpy.SelfAdb
import org.kde.kdeconnect.scrcpy.ShellBridge
import org.kde.kdeconnect_tp.R

@LoadablePlugin
class InputDevicesReceiverPlugin : Plugin() {
    // Depends on MouseReceiverPlugin, which requires API 24
    override val minSdk: Int = Build.VERSION_CODES.N

    override val displayName: String
        get() = context.resources.getString(R.string.pref_plugin_inputdevicesreceiver)

    override val description: String
        get() = context.resources.getString(R.string.pref_plugin_inputdevicesreceiver_desc)

    object Cursor {
        var enterEdge = NONE_EDGE

        // Trying to track cursor position here leads to unexpected behavior that makes our values don't match the actual position,
        // so as a workaround, we let `MouseReceiverPlugin` set them for us.
        var x = 0
        var y = 0
    }

    @Volatile private var shellInput: ShellInput? = null
    @Volatile private var catcher: DragCatcher? = null
    private var armed: DragCatcher? = null
    private var nudge: Runnable? = null
    private var lastAlong = 0.5
    private var lastReleaseAt = 0L
    private var bridgeReadyAt = 0L

    private fun straySharedInput(np: NetworkPacket) =
        np.type == PACKET_TYPE_MOUSEPAD_REQUEST && np.getBoolean("sharedInput", false) && Cursor.enterEdge == NONE_EDGE

    // Share input devices owns input while it has the pointer and briefly after (late input); other input plugins stay out
    fun isSharedInput(np: NetworkPacket): Boolean =
        shellInput != null || (straySharedInput(np) && SystemClock.elapsedRealtime() - lastReleaseAt <= RECLAIM_AFTER_MS)

    private fun send(body: NetworkPacket.() -> Unit) = device.sendPacket(NetworkPacket(PACKET_TYPE_SHAREINPUTDEVICES).apply(body))

    // Heartbeat to the computer; gives the pointer back if the shell server doesn't start in time
    private val heartbeatHandler = Handler(Looper.getMainLooper())
    private val heartbeat = object : Runnable {
        override fun run() {
            if (shellInput == null && Cursor.enterEdge == NONE_EDGE) return
            if (shellInput != null) {
                val now = SystemClock.elapsedRealtime()
                if (ShellBridge.isReady) bridgeReadyAt = now
                else if (now - bridgeReadyAt > 8000) { release(0, 0, "needs_setup", lastAlong); endShellInput(); return }
            }
            send { this["alive"] = true }
            heartbeatHandler.postDelayed(this, 1000)
        }
    }

    private fun startHeartbeat() {
        heartbeatHandler.removeCallbacks(heartbeat)
        heartbeat.run()
    }

    private val metrics = DisplayMetrics()
    private lateinit var displayManager: DisplayManager
    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) {}
        override fun onDisplayRemoved(displayId: Int) {}
        override fun onDisplayChanged(displayId: Int) { resolveDisplaySize() }
    }

    override fun onCreate() {
        // We need to listen to display rotation changes, otherwise unintended behavior will happen
        // if the display rotates while we have the cursor.
        displayManager = context.getSystemService<DisplayManager>()!!
        resolveDisplaySize()
        displayManager.registerDisplayListener(displayListener, null)
    }

    override fun onDestroy() {
        displayManager.unregisterDisplayListener(displayListener)
        heartbeatHandler.removeCallbacks(heartbeat)
        endShellInput()
    }

    @Synchronized
    private fun endShellInput() {
        stopNudging()
        catcher?.close()
        catcher = null
        armed?.close()
        armed = null
        shellInput?.end()
        shellInput = null
    }

    private fun startShellInput(np: NetworkPacket): Boolean {
        if (!np.getBoolean("modded", false)) return false
        if (!SelfAdb.isSetUp(context)) {
            if (device.getPlugin<MouseReceiverPlugin>() != null) return false
            release(0, 0, "needs_setup")
            return true
        }
        endShellInput()
        lastAlong = np.getDouble("along", 0.5)
        shellInput = ShellInput(context, np.getInt("exitEdge"), lastAlong.toFloat(), "input/${device.deviceId}")
        send { this["shellInput"] = true }
        bridgeReadyAt = SystemClock.elapsedRealtime()
        startHeartbeat()
        return true
    }

    // Left with the button held: either an app's drag is caught and sent over, or the app itself is handed off
    private fun leaveDragging(input: ShellInput) {
        val next = armed ?: DragCatcher(context, Display.DEFAULT_DISPLAY)
        armed = null
        catcher = next
        if (!next.started) send { this["handoffGhost"] = true }
        startNudging(input)
        next.take(object : DragCatcher.Listener {
            override fun ready() {
                if (shellInput !== input) return
                declineHandoff()
                stopNudging()
                input.move(0f, 0f)
                heartbeatHandler.postDelayed({ if (shellInput === input) input.button(ShellInput.BTN_LEFT, false) }, 100)
                heartbeatHandler.postDelayed({ end(input) }, 1000)
            }

            override fun none() {
                if (shellInput !== input) return
                device.getPlugin<ScreenMirrorPlugin>()?.offerHandoff(onNone = ::declineHandoff) { packageName, taskId, label ->
                    send {
                        this["handoffPackage"] = packageName
                        this["handoffTaskId"] = taskId
                        this["handoffLabel"] = label
                    }
                }
                end(input)
            }

            override fun dropped(clip: ClipData) {
                declineHandoff()
                device.getPlugin<ScreenMirrorPlugin>()?.sendSharedDrag(clip)
                end(input)
            }

            override fun lost() {
                declineHandoff()
                end(input)
            }
        }, 800)
    }

    // Apps start a drag only on movement: keep the held pointer wiggling until the catcher answers
    private fun startNudging(input: ShellInput) {
        var step = 12f
        val next = object : Runnable {
            override fun run() {
                if (shellInput !== input) return
                input.nudge(step)
                step = -step
                heartbeatHandler.postDelayed(this, NUDGE_MS)
            }
        }
        nudge = next
        heartbeatHandler.postDelayed(next, NUDGE_MS)
    }

    private fun stopNudging() {
        nudge?.let(heartbeatHandler::removeCallbacks)
        nudge = null
    }

    private fun button(input: ShellInput, code: Int, down: Boolean) {
        if (code == ShellInput.BTN_LEFT) {
            armed?.close()
            armed = if (down) DragCatcher(context, Display.DEFAULT_DISPLAY).also { it.arm() } else null
        }
        input.button(code, down)
    }

    @Synchronized
    private fun end(input: ShellInput) {
        if (shellInput === input) endShellInput()
    }

    private fun declineHandoff() = send { this["handoffNone"] = true }

    private fun handleShellInput(input: ShellInput, np: NetworkPacket) {
        if (catcher != null) return
        when {
            np.getBoolean("scroll", false) -> input.scroll(
                np.getDouble("wheelX", np.getDouble("dx", 0.0) * 8).toFloat(),
                np.getDouble("wheelY", -np.getDouble("dy", 0.0) * 8).toFloat(),
            )
            np.has("button") -> button(input, np.getInt("button"), np.getBoolean("pressed", true))
            np.has("evdev") -> input.evdevKey(np.getInt("evdev"), np.getBoolean("pressed", true))
            np.has("dx") -> input.move(np.getDouble("dx").toFloat(), np.getDouble("dy", 0.0).toFloat())?.let { along ->
                lastAlong = along.toDouble()
                release(0, 0, along = lastAlong)
                if (input.dragging) leaveDragging(input) else endShellInput()
            }
        }
    }

    private fun resolveDisplaySize() {
        @Suppress("DEPRECATION")
        displayManager.getDisplay(Display.DEFAULT_DISPLAY)
            .getRealMetrics(metrics)
    }

    private fun release(dx: Int, dy: Int, reason: String? = null, along: Double? = null) {
        lastReleaseAt = SystemClock.elapsedRealtime()
        send {
            reason?.let { this["reason"] = it }
            along?.let { this["releaseAlong"] = it }
            this["releaseDeltax"] = dx
            this["releaseDeltay"] = dy
        }
        dropPointer()
    }

    private fun dropPointer() {
        Cursor.enterEdge = NONE_EDGE
        heartbeatHandler.removeCallbacks(heartbeat)
        KdeConnectAccessibilityService.instance?.hideCursorNow()
    }

    @RequiresApi(api = Build.VERSION_CODES.N)
    override fun onPacketReceived(np: NetworkPacket): Boolean {
        if (np.type == PACKET_TYPE_SHAREINPUTDEVICES_LEAVE) {
            endShellInput()
            dropPointer()
            return true
        }
        if (np.type == PACKET_TYPE_SHAREINPUTDEVICES_REQUEST && startShellInput(np)) return true
        shellInput?.let {
            if (np.type == PACKET_TYPE_MOUSEPAD_REQUEST) handleShellInput(it, np)
            return true
        }
        if (straySharedInput(np)) {
            // Lost release: hand the pointer back again, unless we just released it
            if (SystemClock.elapsedRealtime() - lastReleaseAt > RECLAIM_AFTER_MS) release(0, 0, along = lastAlong)
            return true
        }

        val mouseReceiverPlugin = device.getPlugin<MouseReceiverPlugin>()

        // If we do not have the permission or the MouseReceiverPlugin is disabled (either from the beginning or the user disabled it while the cursor was in our possession),
        // we must hand over control to the other end.
        if (mouseReceiverPlugin == null) {
            Cursor.x = np.getInt("deltax", Cursor.x)
            Cursor.y = np.getInt("deltay", Cursor.y)

            val shared = np.type == PACKET_TYPE_SHAREINPUTDEVICES_REQUEST || np.getBoolean("sharedInput", false)
            release(Cursor.x, Cursor.y, "needs_setup".takeIf { shared })
            return false
        }

        if (np.type == PACKET_TYPE_SHAREINPUTDEVICES_REQUEST) {
            Cursor.enterEdge = np.getInt("exitEdge")
            val dx = np.getInt("deltax")
            val dy = np.getInt("deltay")

            val packet = NetworkPacket(PACKET_TYPE_MOUSEPAD_REQUEST)

            when (Cursor.enterEdge) {
                TOP_EDGE -> {
                    packet["x"] = dx
                    packet["y"] = 1
                }
                LEFT_EDGE -> {
                    packet["x"] = 1
                    packet["y"] = dy
                }
                RIGHT_EDGE -> {
                    packet["x"] = metrics.widthPixels - 1
                    packet["y"] = dy
                }
                BOTTOM_EDGE -> {
                    packet["x"] = dx
                    packet["y"] = metrics.heightPixels - 1
                }
            }
            mouseReceiverPlugin.onPacketReceived(packet)
            startHeartbeat()
        } else if (np.type == PACKET_TYPE_MOUSEPAD_REQUEST && np.has("dx") && Cursor.enterEdge != NONE_EDGE) {
            when (Cursor.enterEdge) {
                TOP_EDGE -> if (Cursor.y == 0) release(Cursor.x, 0)
                LEFT_EDGE -> if (Cursor.x == 0) release(0, Cursor.y)
                RIGHT_EDGE -> if (Cursor.x == metrics.widthPixels) release(0, Cursor.y)
                BOTTOM_EDGE -> if (Cursor.y == metrics.heightPixels) release(Cursor.x, 0)
            }
        }
        return true
    }

    override val supportedPacketTypes: Array<String> =
        arrayOf(PACKET_TYPE_MOUSEPAD_REQUEST, PACKET_TYPE_SHAREINPUTDEVICES_REQUEST, PACKET_TYPE_SHAREINPUTDEVICES_LEAVE)
    override val outgoingPacketTypes: Array<String> = arrayOf(PACKET_TYPE_SHAREINPUTDEVICES)

    companion object {
        // Those are Qt edges but inverted, so TOP_EDGE is actually Qt::BottomEdge.
        private const val TOP_EDGE = 0x00008
        private const val LEFT_EDGE = 0x00004
        private const val RIGHT_EDGE = 0x00002
        private const val BOTTOM_EDGE = 0x00001
        private const val NONE_EDGE = 0
        private const val RECLAIM_AFTER_MS = 1000L
        private const val NUDGE_MS = 60L

        private const val PACKET_TYPE_MOUSEPAD_REQUEST = "kdeconnect.mousepad.request"
        private const val PACKET_TYPE_SHAREINPUTDEVICES = "kdeconnect.shareinputdevices"
        private const val PACKET_TYPE_SHAREINPUTDEVICES_REQUEST = "kdeconnect.shareinputdevices.request"
        private const val PACKET_TYPE_SHAREINPUTDEVICES_LEAVE = "kdeconnect.shareinputdevices.leave"
    }
}
