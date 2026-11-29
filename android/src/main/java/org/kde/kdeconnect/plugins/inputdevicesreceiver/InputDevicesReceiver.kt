/*
 * SPDX-FileCopyrightText: 2026 Youssef Al-Bor3y <youssefelbor3y@protonmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.inputdevicesreceiver

import android.hardware.display.DisplayManager
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.DisplayMetrics
import android.view.Display
import org.kde.kdeconnect.KdeConnectAccessibilityService
import org.kde.kdeconnect.NetworkPacket
import org.kde.kdeconnect.plugins.Plugin
import org.kde.kdeconnect.plugins.PluginFactory.LoadablePlugin
import org.kde.kdeconnect.plugins.mousereceiver.MouseReceiverPlugin
import org.kde.kdeconnect.plugins.screenmirror.ScreenMirrorPlugin
import org.kde.kdeconnect.scrcpy.SelfAdb
import org.kde.kdeconnect.scrcpy.ShellBridge
import org.kde.kdeconnect_tp.R

@LoadablePlugin
class InputDevicesReceiverPlugin : Plugin() {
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

    /** Set while input is injected through the shell; the other input plugins then stay out. */
    @Volatile
    var shellInput: ShellInput? = null
        private set

    private var lastAlong = 0.5
    private var lastReleaseAt = 0L
    private var bridgeReadyAt = 0L

    /** A computer running this fork marks Phone Leap's input "leap", which tells it from the remote control's and keyboard's. */
    private fun strayLeapInput(np: NetworkPacket) =
        np.type == PACKET_TYPE_MOUSEPAD_REQUEST && np.getBoolean("leap", false) && Cursor.enterEdge == NONE_EDGE

    /**
     * Input belongs to Phone Leap while the phone has the pointer, and for a moment after giving it back (input sent before
     * the computer got the release is still arriving). The mouse receiver and the remote keyboard stay out then.
     */
    fun isLeapInput(np: NetworkPacket): Boolean =
        shellInput != null || (strayLeapInput(np) && SystemClock.elapsedRealtime() - lastReleaseAt <= RECLAIM_AFTER_MS)

    /**
     * While the phone holds the pointer it tells the computer every second. The computer gives up on a phone that falls
     * silent (link lost, app hung) and takes the pointer back, instead of leaving the user without one. It starts only
     * once the phone has taken the pointer, so a phone stuck on the way never sends it.
     *
     * Without a shell server the cursor would move but nothing could be clicked or typed (ADB refuses the app, the server
     * does not start): after [BRIDGE_TIMEOUT_MS] of that the phone gives the pointer back and the computer says why.
     */
    private val heartbeatHandler = Handler(Looper.getMainLooper())
    private val heartbeat = object : Runnable {
        override fun run() {
            if (shellInput == null && Cursor.enterEdge == NONE_EDGE) return
            if (shellInput != null) {
                val now = SystemClock.elapsedRealtime()
                if (ShellBridge.isReady) {
                    bridgeReadyAt = now
                } else if (now - bridgeReadyAt > BRIDGE_TIMEOUT_MS) {
                    release(0, 0, "needs_setup", lastAlong)
                    endShellInput()
                    return
                }
            }
            val np = NetworkPacket(PACKET_TYPE_SHAREINPUTDEVICES)
            np["alive"] = true
            device.sendPacket(np)
            heartbeatHandler.postDelayed(this, HEARTBEAT_MS)
        }
    }

    private fun startHeartbeat() {
        heartbeatHandler.removeCallbacks(heartbeat)
        heartbeat.run()
    }

    private fun stopHeartbeat() = heartbeatHandler.removeCallbacks(heartbeat)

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
        displayManager = context.getSystemService(DisplayManager::class.java)
        resolveDisplaySize()
        displayManager.registerDisplayListener(displayListener, null)
    }

    override fun onDestroy() {
        displayManager.unregisterDisplayListener(displayListener)
        stopHeartbeat()
        endShellInput()
    }

    @Synchronized
    private fun endShellInput() {
        shellInput?.end()
        shellInput = null
    }

    /** A computer running this fork marks its requests "modded": with the ADB setup done, input goes through the shell. */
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
        // From now on the computer sends exact events (buttons, key codes)
        val reply = NetworkPacket(PACKET_TYPE_SHAREINPUTDEVICES)
        reply["shellInput"] = true
        device.sendPacket(reply)
        bridgeReadyAt = SystemClock.elapsedRealtime() // the server has this long to start
        startHeartbeat()
        return true
    }

    private fun handleShellInput(input: ShellInput, np: NetworkPacket) {
        when {
            np.getBoolean("scroll", false) -> input.scroll(
                np.getDouble("wheelX", np.getDouble("dx", 0.0) * 8).toFloat(),
                np.getDouble("wheelY", -np.getDouble("dy", 0.0) * 8).toFloat(),
            )
            np.has("button") -> input.button(np.getInt("button"), np.getBoolean("pressed", true))
            np.has("evdev") -> input.evdevKey(np.getInt("evdev"), np.getBoolean("pressed", true))
            np.has("dx") -> input.move(np.getDouble("dx").toFloat(), np.getDouble("dy", 0.0).toFloat())?.let { along ->
                // Pushed back out through the entry edge: return the pointer at once
                lastAlong = along.toDouble()
                release(0, 0, along = lastAlong)
                // Finding the app takes shell commands, which must not hold up this thread: it handles every packet
                if (input.dragging) {
                    device.getPlugin<ScreenMirrorPlugin>()?.offerHandoff { packageName, taskId, label ->
                        val packet = NetworkPacket(PACKET_TYPE_SHAREINPUTDEVICES)
                        packet["handoffPackage"] = packageName
                        packet["handoffTaskId"] = taskId
                        packet["handoffLabel"] = label
                        device.sendPacket(packet)
                    }
                }
                endShellInput()
            }
        }
    }

    private fun resolveDisplaySize() {
        @Suppress("DEPRECATION")
        displayManager.getDisplay(Display.DEFAULT_DISPLAY)
            .getRealMetrics(metrics)
    }

    /** With [along], the pointer goes back there along the computer's edge, independent of the screen sizes. */
    private fun release(dx: Int, dy: Int, reason: String? = null, along: Double? = null) {
        val np = NetworkPacket(PACKET_TYPE_SHAREINPUTDEVICES)
        reason?.let { np["reason"] = it }
        along?.let { np["releaseAlong"] = it }

        np["releaseDeltax"] = dx
        np["releaseDeltay"] = dy

        lastReleaseAt = SystemClock.elapsedRealtime()
        device.sendPacket(np)
        Cursor.enterEdge = NONE_EDGE
        stopHeartbeat()
        KdeConnectAccessibilityService.instance?.hideCursorNow()
    }

    override fun onPacketReceived(np: NetworkPacket): Boolean {
        if (np.type == PACKET_TYPE_SHAREINPUTDEVICES_LEAVE) {
            // The computer took the pointer back (hotkey, or it lost track of the phone): drop every way of holding it
            endShellInput()
            Cursor.enterEdge = NONE_EDGE
            stopHeartbeat()
            KdeConnectAccessibilityService.instance?.hideCursorNow()
            return true
        }
        if (np.type == PACKET_TYPE_SHAREINPUTDEVICES_REQUEST && startShellInput(np)) return true
        shellInput?.let {
            if (np.type == PACKET_TYPE_MOUSEPAD_REQUEST) handleShellInput(it, np)
            return true
        }
        if (strayLeapInput(np)) {
            // The computer may still hold the pointer captured (a lost release): hand it back again, but not right after a
            // release, while earlier input is still on its way
            if (SystemClock.elapsedRealtime() - lastReleaseAt > RECLAIM_AFTER_MS) release(0, 0, along = lastAlong)
            return true
        }

        val mouseReceiverPlugin = device.getPlugin<MouseReceiverPlugin>()

        // If we do not have the permission or the MouseReceiverPlugin is disabled (either from the beginning or the user disabled it while the cursor was in our possession),
        // we must hand over control to the other end.
        if (mouseReceiverPlugin == null) {
            Cursor.x = np.getInt("deltax", Cursor.x)
            Cursor.y = np.getInt("deltay", Cursor.y)

            // Not for the remote control's or keyboard's input: the computer would tell the user to set up Phone Leap
            val leap = np.type == PACKET_TYPE_SHAREINPUTDEVICES_REQUEST || np.getBoolean("leap", false)
            release(Cursor.x, Cursor.y, "needs_setup".takeIf { leap })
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
        private const val HEARTBEAT_MS = 1000L
        private const val BRIDGE_TIMEOUT_MS = 8000L

        private const val PACKET_TYPE_MOUSEPAD_REQUEST = "kdeconnect.mousepad.request"
        private const val PACKET_TYPE_SHAREINPUTDEVICES = "kdeconnect.shareinputdevices"
        private const val PACKET_TYPE_SHAREINPUTDEVICES_REQUEST = "kdeconnect.shareinputdevices.request"
        private const val PACKET_TYPE_SHAREINPUTDEVICES_LEAVE = "kdeconnect.shareinputdevices.leave"
    }
}
