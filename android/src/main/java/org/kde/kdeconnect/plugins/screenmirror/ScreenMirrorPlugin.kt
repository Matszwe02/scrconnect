/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.app.Activity
import android.content.BroadcastReceiver
import android.content.ClipData
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.PowerManager
import android.os.SystemClock
import android.util.Base64
import android.util.Log
import android.view.Display
import androidx.core.content.ContextCompat
import io.github.muntashirakon.adb.AdbStream
import java.io.FilterInputStream
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.concurrent.thread
import org.kde.kdeconnect.NetworkPacket
import org.kde.kdeconnect.plugins.PluginFactory.LoadablePlugin
import org.kde.kdeconnect.scrcpy.AppAudioCapture
import org.kde.kdeconnect.scrcpy.ControlSplitter
import org.kde.kdeconnect.scrcpy.ScrcpyControl
import org.kde.kdeconnect.scrcpy.ScrcpyPlugin
import org.kde.kdeconnect.scrcpy.ScrcpySession
import org.kde.kdeconnect.scrcpy.SelfAdb
import org.kde.kdeconnect.ui.PluginSettingsFragment
import org.kde.kdeconnect_tp.R

/**
 * Shows the phone's screen, or single apps on virtual displays, on the computer. The phone relays the scrcpy sockets as
 * packet payloads and decodes nothing.
 *
 *   computer -> phone
 *     mirror.apps.request {icons?: [package]}
 *     mirror.request  {sessionId, mode: "screen"|"app", package?, width?, height?, codec?, screenOff?, lockOnClose?, audio?,
 *                      notificationId? (Open on PC), handoff?, handoffTaskId?}
 *     mirror.control  {sessionId, data}  base64 scrcpy control messages
 *     mirror.stop     {sessionId}
 *     mirror.open     {sessionId, notificationId, package}  open a notification's target in an existing window
 *     mirror.handoff.return {sessionId}  the window's app goes back to the phone
 *     mirror.drag     {sessionId, action: "begin", kind: "text"|"file", text? | name, mime? + payload}  something is being dragged over
 *                     the window: the phone puts a transparent window over the mirrored display and answers mirror.drag.state ready;
 *                     the computer then injects the touch (control) that drags it onto the app below
 *     mirror.drag     {sessionId, action: "cancel"}  the pointer left the window without dropping
 *     mirror.drag     {sessionId, action: "out"}  the pointer left the window with the button held: if an app is dragging
 *                     something, answer mirror.drag.state out_ready; the computer then releases the touch, and gets what was
 *                     dragged as mirror.drag.item. "cancel" withdraws this too.
 *   phone -> computer
 *     mirror.status   {sessionId, state: "needs_setup"|"stopped"|"error"|"screen_off"|"screen_on"|"moved_to_phone", message?}
 *                     moved_to_phone: the window's app was opened on the phone, which took it off the window's display: the
 *                     window closes, and stops the session the usual way (the session goes on until then, so that the stream
 *                     cannot end before the window got this, and show that mirroring ended)
 *     mirror.apps     {apps: [{label, package, system}]}
 *     mirror.icons    {icons: [{package, icon (base64 PNG)}]}
 *     mirror.drag.state {sessionId, state: "ready"|"failed"|"ended"|"out_ready"|"out_none"|"out_failed", accepted? (ended)}
 *     mirror.drag.item {sessionId, index, count, text | filename + payload}  dragged out of an app; sessionId "leap" when Phone
 *                     Leap's pointer dragged it out, with no mirror window involved. mirror.drag and drag.state take it too, for Phone
 *                     Leap's pointer dragging onto the phone's own screen
 *     mirror.video / mirror.audio  {sessionId} + endless payload
 */
@LoadablePlugin
class ScreenMirrorPlugin : ScrcpyPlugin() {
    override val displayName: String get() = context.getString(R.string.pref_plugin_screenmirror)
    override val description: String get() = context.getString(R.string.pref_plugin_screenmirror_desc)
    override val isCompatible: Boolean get() = super.isCompatible && SelfAdb.isSupported()
    override val supportedPacketTypes = arrayOf(APPS_REQUEST, REQUEST, CONTROL, STOP, OPEN, HANDOFF_RETURN, DRAG)
    override val outgoingPacketTypes = arrayOf(STATUS, APPS, ICONS, VIDEO, AUDIO, DRAG_STATE, DRAG_ITEM)
    override val hasSettings = true
    override val settingsScope = SettingsScope.PER_DEVICE
    override val idKey = "sessionId"
    override val statusType = STATUS

    override fun getSettingsFragment(activity: Activity): PluginSettingsFragment =
        PluginSettingsFragment.newInstance(pluginKey, device.deviceId, R.xml.screenmirrorplugin_preferences)

    fun openOnPcEnabled(): Boolean = preferences.getBoolean(PREF_OPEN_ON_PC, true) && SelfAdb.isSetUp(context)

    /**
     * [handoff]: the task that moved from the phone into this window, to bring it back. Null once the task is gone (an app
     * that closes itself when moved to another display).
     */
    private class Live(val session: ScrcpySession, val packageName: String?, @Volatile var handoff: Handoff.Task?, val app: Boolean) {
        @Volatile
        var appAudio: AdbStream? = null

        @Volatile
        var lastWake = 0L

        /** The task last seen in front on the window's display. */
        @Volatile
        var shown: Handoff.Task? = null

        /** Reported as moved to the phone's screen: the computer stops the session. */
        @Volatile
        var moved = false

        val controlSplitter = ControlSplitter()

        fun close() {
            session.close()
            runCatching { appAudio?.close() }
        }
    }

    @Volatile
    private var lastForeground: Handoff.Task? = null

    private val sessions = ConcurrentHashMap<String, Live>()

    private val controlSender = Executors.newSingleThreadExecutor()

    // Lazy: the plugin's context is set after its constructor ran
    private val drags by lazy { DragHandler(context, ::reportDrag) }

    private val catchers = ConcurrentHashMap<String, DragCatcher>()

    private val watchingApps = AtomicBoolean()

    private val screenReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val off = intent.action == Intent.ACTION_SCREEN_OFF
            sessions.filterValues { !it.app }.keys.forEach { status(it, if (off) STATE_SCREEN_OFF else STATE_SCREEN_ON) }
            val apps = sessions.filterValues { it.app }.keys
            if (off && apps.isNotEmpty() && !OWN_DISPLAY_POWER) {
                // Before Android 13 an app window's display is off whenever the phone's is: wake the phone again, dark
                runCatching {
                    executor.execute {
                        wakePhone()
                        Thread.sleep(300)
                        apps.forEach { send(it, ScrcpyControl.displayPower(false)) }
                    }
                }
            }
        }
    }

    /*
     * Android 13+: locking the phone turns app windows' displays off, and turning one on turns the phone's screen on too, so
     * it is left off until a press in the window. Meanwhile the phone's screen must not time out.
     */
    @Suppress("DEPRECATION")
    private val awake: PowerManager.WakeLock by lazy {
        context.getSystemService(PowerManager::class.java).newWakeLock(PowerManager.SCREEN_DIM_WAKE_LOCK, "scrconnect:app windows")
            .apply { setReferenceCounted(false) }
    }

    private fun updateAwake() {
        if (!OWN_DISPLAY_POWER) return
        synchronized(awake) {
            if (sessions.values.any { it.app }) {
                if (!awake.isHeld) awake.acquire()
            } else if (awake.isHeld) {
                awake.release()
            }
        }
    }

    private fun displayOff(displayId: Int) =
        context.getSystemService(DisplayManager::class.java).getDisplay(displayId)?.state == Display.STATE_OFF

    /** Input for a dark app window is dropped; a press wakes it instead. */
    private fun control(id: String, data: ByteArray) {
        val live = sessions[id] ?: return
        val messages = live.controlSplitter.push(data)
        messages.forEach { watchPress(id, live, it) }
        if (!live.app || !OWN_DISPLAY_POWER) return messages.forEach { send(id, it) }
        val display = live.session.displayId
        if (!live.controlSplitter.splitting || display == null || !displayOff(display)) return messages.forEach { send(id, it) }
        var pressed = false
        for (message in messages) {
            if (!ScrcpyControl.isInput(message)) {
                send(id, message)
            } else if (ScrcpyControl.isPress(message)) {
                pressed = true
            }
        }
        if (pressed) wake(id, live)
    }

    /** A drag out needs its catcher there before an app starts dragging: see [DragCatcher]. */
    private fun watchPress(id: String, live: Live, message: ByteArray) {
        when (ScrcpyControl.touchAction(message)) {
            ScrcpyControl.ACTION_DOWN -> {
                catchers.remove(id)?.close()
                catcher(id, live)?.arm()
            }
            ScrcpyControl.ACTION_UP -> catchers[id]?.disarm()
        }
    }

    private fun catcher(id: String, live: Live): DragCatcher? {
        val display = (if (live.app) live.session.displayId else Display.DEFAULT_DISPLAY) ?: return null
        return DragCatcher(context, display).also { catchers[id] = it }
    }

    private fun wake(id: String, live: Live) {
        val now = SystemClock.uptimeMillis()
        // On a display that is already on, BACK_OR_SCREEN_ON presses BACK
        if (now - live.lastWake < WAKE_INTERVAL_MS) return
        live.lastWake = now
        Log.i(TAG, "Waking the display of app window $id")
        send(id, ScrcpyControl.backOrScreenOn(ScrcpyControl.ACTION_DOWN))
    }

    override fun onCreate() {
        val filter = IntentFilter(Intent.ACTION_SCREEN_OFF).apply { addAction(Intent.ACTION_SCREEN_ON) }
        ContextCompat.registerReceiver(context, screenReceiver, filter, ContextCompat.RECEIVER_NOT_EXPORTED)
    }

    override fun onDestroy() {
        context.unregisterReceiver(screenReceiver)
        drags.closeAll()
        catchers.values.forEach { it.close() }
        catchers.clear()
        sessions.values.forEach { it.close() }
        sessions.clear()
        updateAwake()
        controlSender.shutdownNow()
        super.onDestroy()
    }

    override fun onPacketReceived(np: NetworkPacket): Boolean {
        val id = np.getString("sessionId", "")
        when (np.type) {
            APPS_REQUEST -> executor.execute { AppCatalog.packets(context, np.getStringList("icons"), APPS, ICONS).forEach(device::sendPacket) }
            REQUEST -> executor.execute { start(id, np) }
            CONTROL -> runCatching { Base64.decode(np.getString("data", ""), Base64.DEFAULT) }.getOrNull()?.let { control(id, it) }
            STOP -> stop(id)
            OPEN -> executor.execute { sessions[id]?.let { openNotification(id, it, np.getString("notificationId", ""), np.getStringOrNull("package")) } }
            HANDOFF_RETURN -> executor.execute { handoffReturn(id) }
            DRAG -> drag(id, np)
        }
        return true
    }

    private fun reportDrag(id: String, state: String, accepted: Boolean?) {
        val np = NetworkPacket(DRAG_STATE)
        np["sessionId"] = id
        np["state"] = state
        accepted?.let { np["accepted"] = it }
        device.sendPacket(np)
    }

    private fun drag(id: String, np: NetworkPacket) {
        val action = np.getString("action", "")
        if (action == "out") return dragOut(id)
        if (action != "begin") {
            catchers[id]?.release()
            return drags.cancel(id)
        }
        catchers.remove(id)?.close()
        val live = sessions[id]
        if (live == null && id != LEAP_DRAG_ID) {
            np.payload?.close()
            return
        }
        val generation = drags.next(id)
        executor.execute {
            try {
                // An app window is a display of its own, and so is where the drop has to happen; Phone Leap's is the phone's
                val display = if (live?.app == true) live.session.awaitDisplayId() else Display.DEFAULT_DISPLAY
                drags.run(id, generation, display, np)
            } finally {
                np.payload?.close() // whatever the way out: the computer is waiting on it
            }
        }
    }

    private fun dragOut(id: String) {
        drags.cancel(id)
        val live = sessions[id] ?: return
        val catcher = catchers[id] ?: catcher(id, live) ?: return reportDrag(id, "out_none", null)
        catcher.take(object : DragCatcher.Listener {
            override fun ready() = reportDrag(id, "out_ready", null)
            override fun none() = reportDrag(id, "out_none", null)
            override fun lost() = reportDrag(id, "out_failed", null)
            override fun dropped(clip: ClipData) {
                // Reading and sending block: not on the main thread
                thread(name = "drag-out") { sendDragged(id, clip) }
            }
        })
    }

    /** What Phone Leap's pointer dragged out of the phone. Reads and sends: not on the main thread. */
    fun sendLeapDrag(clip: ClipData) = thread(name = "leap-drag-out") { sendDragged(LEAP_DRAG_ID, clip) }

    private fun sendDragged(id: String, clip: ClipData) {
        val packets = DragOutContent.packets(context, clip, DRAG_ITEM)
        if (packets.isEmpty()) return reportDrag(id, "out_failed", null)
        packets.forEachIndexed { index, packet ->
            packet["sessionId"] = id
            packet["index"] = index
            packet["count"] = packets.size
            device.sendPacket(packet)
        }
    }

    private fun send(id: String, message: ByteArray) {
        val live = sessions[id] ?: return
        runCatching { controlSender.execute { runCatching { live.session.send(message) } } }
    }

    private fun start(id: String, np: NetworkPacket) {
        if (id.isEmpty()) return
        val step = SelfAdb.step(context)
        if (step != SelfAdb.Step.DONE) return status(id, STATE_NEEDS_SETUP, context.getString(step.text))
        val app = np.getString("mode", "screen") == "app"
        val pkg = np.getStringOrNull("package")?.takeIf(ScrcpySession::isValidPackageName)
        val notificationId = np.getStringOrNull("notificationId")?.takeIf { it.isNotEmpty() }
        val handoff = np.getBoolean("handoff", false)
        if (app && pkg == null && notificationId == null) return status(id, STATE_ERROR, context.getString(R.string.mirror_invalid_app))
        // Android 13+ app windows capture only their own app's sound; otherwise the phone's whole output
        val audio = np.getBoolean("audio", false)
        val ownAppAudio = audio && app && Build.VERSION.SDK_INT >= 33
        val interactive = context.getSystemService(PowerManager::class.java).isInteractive
        // Before Android 13 an app opened with the phone's screen off needs the phone awake: it stays dark
        val keepDark = app && !interactive && !OWN_DISPLAY_POWER
        val options = buildList {
            ScrcpySession.codecOption(np.getStringOrNull("codec"))?.let { add(it) }
            add("keep_active=true")
            if (np.getBoolean("lockOnClose", false) || keepDark) add("power_off_on_close=true")
            if (app && OWN_DISPLAY_POWER) add("power_on=false")
            if (audio && !ownAppAudio) add("audio_codec=raw")
            if (app) {
                val w = np.getInt("width", 0).coerceIn(0, 0xFFFF)
                val h = np.getInt("height", 0).coerceIn(0, 0xFFFF)
                add("new_display=" + if (w > 0 && h > 0) "${w}x$h" else "")
                add("vd_system_decorations=false")
                add("flex_display=true")
                add("vd_destroy_content=false")
            }
        }
        stop(id)
        // A dark phone drops input: wake it so the app is interactive from the start (the wake lock then holds it on)
        if (app && OWN_DISPLAY_POWER && !interactive) wakePhone()
        val session = try {
            startSession(options, audio && !ownAppAudio)
        } catch (e: Exception) {
            return status(id, STATE_ERROR, e.message)
        }
        val handoffTask = lastForeground?.takeIf { handoff && it.id == np.getInt("handoffTaskId", -1) }
        val live = Live(session, pkg, handoffTask, app)
        sessions[id] = live
        updateAwake()
        if (app) watchApps()
        // The server turns the screen on as it starts: turn it off once the video flows
        val screenOff = keepDark || (np.getBoolean("screenOff", false) && interactive)
        val video = object : FilterInputStream(session.videoInput) {
            private var first = true

            override fun read(b: ByteArray, off: Int, len: Int): Int = super.read(b, off, len).also {
                if (first && it > 0) {
                    first = false
                    if (screenOff) send(id, ScrcpyControl.displayPower(false))
                }
            }
        }
        relay(VIDEO, id, video) {
            // A new request may have replaced it under the same id
            if (sessions.remove(id, live)) {
                live.close()
                updateAwake()
                status(id, STATE_STOPPED)
            }
        }
        session.discardDeviceMessages()
        if (session.audio) relay(AUDIO, id, session.audioInput)
        if (ownAppAudio && pkg != null) {
            runCatching {
                val uid = context.packageManager.getApplicationInfo(pkg, 0).uid
                val capture = SelfAdb.open(context, "exec:" + AppAudioCapture.command(context, uid))
                live.appAudio = capture
                // Also when a stop came in between: the capture would go on, keeping the app silent on the phone
                relay(AUDIO, id, capture.openInputStream()) { runCatching { capture.close() } }
            }
        }
        if (app && OWN_DISPLAY_POWER) executor.execute { wakeIfDark(id, live) }
        when {
            // Move the task with its state; where that is not possible, start the app there
            handoff -> if (handoffTask != null && Handoff.move(context, handoffTask, session.awaitDisplayId() ?: -1)) {
                checkHandoffSurvived(id, live, handoffTask)
            } else {
                pkg?.let { send(id, ScrcpyControl.startApp(it)) }
            }
            notificationId != null -> openNotification(id, live, notificationId, pkg)
            app -> pkg?.let { send(id, ScrcpyControl.startApp(it)) }
        }
    }

    /** Starts over where the ADB connection was dropped on the way: see [ScrcpySession.reconnected]. */
    private fun startSession(options: List<String>, audio: Boolean): ScrcpySession {
        var retries = START_RETRIES
        while (true) {
            val session = ScrcpySession(context, options, audio = audio)
            val failure = runCatching { session.start() }.exceptionOrNull()
            if (session.reconnected && retries-- > 0 && !Thread.currentThread().isInterrupted) {
                Log.w(TAG, "ADB reconnected while a session started, starting it again", failure)
                session.close()
                continue
            }
            if (failure != null) throw failure
            return session
        }
    }

    /** A new app window's display may turn off only a moment after it appears, when the phone dozes: watch it for a while. */
    private fun wakeIfDark(id: String, live: Live) {
        val display = live.session.awaitDisplayId() ?: return
        repeat(DARK_CHECKS) {
            if (sessions[id] !== live) return
            if (displayOff(display)) return wake(id, live)
            Thread.sleep(DARK_CHECK_MS)
        }
    }

    /**
     * Opening a window's app on the phone (launcher, recents, a notification) moves its task to the phone's screen, and the
     * window's display is left empty and black: end the session then, which closes the window. Android tells only system
     * apps about task changes, so the task list is polled while there are app windows.
     */
    private fun watchApps() {
        if (!watchingApps.compareAndSet(false, true)) return
        val started = runCatching {
            executor.execute {
                try {
                    while (sessions.values.any { it.app }) {
                        Thread.sleep(MOVED_CHECK_MS)
                        checkMovedToPhone()
                    }
                } catch (_: InterruptedException) {
                    return@execute // the plugin is going away
                } finally {
                    watchingApps.set(false)
                }
                // A window may have opened after the last look
                if (sessions.values.any { it.app }) watchApps()
            }
        }
        if (started.isFailure) watchingApps.set(false)
    }

    private fun checkMovedToPhone() {
        val apps = sessions.filterValues { it.app && !it.moved && it.session.displayId != null }
        if (apps.isEmpty()) return
        val stacks = Handoff.stacks(context) ?: return // no answer: nothing is known to have moved
        for ((id, live) in apps) {
            val display = live.session.displayId ?: continue
            val top = Handoff.top(context, stacks, display)
            if (top != null) {
                live.shown = top
                continue
            }
            // Gone from the window's display: closed (the window stays, to start it again), or moved to the phone's screen
            val shown = live.shown ?: continue
            if (Handoff.displayOf(stacks, shown.id) != Display.DEFAULT_DISPLAY || sessions[id] !== live) continue
            Log.i(TAG, "${shown.packageName} (task ${shown.id}) went from app window $id to the phone's screen, closing the window")
            live.moved = true
            status(id, STATE_MOVED_TO_PHONE)
            stopUnlessStopped(id, live)
        }
    }

    /** A computer that does not know moved_to_phone (an older version) leaves the session running: stop it here then. */
    private fun stopUnlessStopped(id: String, live: Live) = runCatching {
        executor.execute {
            try {
                Thread.sleep(MOVED_STOP_MS)
            } catch (_: InterruptedException) {
                return@execute
            }
            if (sessions[id] !== live) return@execute
            stop(id)
            status(id, STATE_STOPPED)
        }
    }

    /** Some apps close themselves when moved to another display: start them afresh in the window then. */
    private fun checkHandoffSurvived(id: String, live: Live, task: Handoff.Task) = executor.execute {
        Thread.sleep(HANDOFF_CHECK_MS)
        if (sessions[id] !== live) return@execute
        val exists = Handoff.exists(context, task.id)
        Log.i(TAG, "Hand-off of ${task.packageName} (task ${task.id}) to app window $id: task ${if (exists) "kept" else "gone, starting the app there"}")
        if (exists) return@execute
        live.handoff = null
        send(id, ScrcpyControl.startApp(task.packageName))
    }

    /** Opens the notification's target in the window; where it is gone, the app's own start screen. */
    private fun openNotification(id: String, live: Live, notificationId: String, packageName: String?) {
        val display = live.session.awaitDisplayId() ?: return
        val pkg = packageName?.takeIf(ScrcpySession::isValidPackageName) ?: live.packageName
        // A running app would only come to the front on the phone's screen
        pkg?.let { Handoff.find(context, it) }?.let { Handoff.move(context, it, display) }
        if (!NotificationOpener.open(context, notificationId, display) && pkg != null) send(id, ScrcpyControl.startApp(pkg))
    }

    /** Phone Leap's pointer left the phone with the button held: passes the app in front to [offer] (package, task, label), or calls [onNone] when there is none. */
    fun offerHandoff(onNone: () -> Unit, offer: (String, Int, String) -> Unit) = runCatching {
        executor.execute {
            val task = Handoff.foreground(context) ?: return@execute onNone()
            lastForeground = task
            val label = runCatching {
                context.packageManager.run { getApplicationLabel(getApplicationInfo(task.packageName, 0)).toString() }
            }.getOrDefault(task.packageName)
            offer(task.packageName, task.id, label)
        }
    }

    private fun handoffReturn(id: String) {
        val live = sessions[id] ?: return
        val task = live.handoff ?: live.session.displayId?.let { Handoff.top(context, it) }
        val moved = task != null && Handoff.move(context, task, 0)
        stop(id)
        status(id, STATE_STOPPED)
        // The display hands its apps to the phone's screen as the server exits
        live.session.awaitExit()
        wakePhone()
        val pkg = task?.packageName ?: live.packageName
        if (!moved && pkg != null) Handoff.bringToFront(context, pkg, task?.component)
    }

    /** KEYCODE_WAKEUP, on the phone's own screen. */
    private fun wakePhone() {
        runCatching { SelfAdb.shell(context, "input keyevent 224") }
    }

    private fun stop(id: String) {
        drags.cancel(id)
        catchers.remove(id)?.close()
        sessions.remove(id)?.close()
        updateAwake()
    }

    companion object {
        private const val APPS_REQUEST = "kdeconnect.mirror.apps.request"
        private const val REQUEST = "kdeconnect.mirror.request"
        private const val CONTROL = "kdeconnect.mirror.control"
        private const val STOP = "kdeconnect.mirror.stop"
        private const val OPEN = "kdeconnect.mirror.open"
        private const val HANDOFF_RETURN = "kdeconnect.mirror.handoff.return"
        private const val DRAG = "kdeconnect.mirror.drag"
        private const val DRAG_STATE = "kdeconnect.mirror.drag.state"
        private const val DRAG_ITEM = "kdeconnect.mirror.drag.item"
        private const val LEAP_DRAG_ID = "leap"
        private const val HANDOFF_CHECK_MS = 2000L
        private const val PREF_OPEN_ON_PC = "mirror_open_on_pc"
        private const val STATUS = "kdeconnect.mirror.status"
        private const val APPS = "kdeconnect.mirror.apps"
        private const val ICONS = "kdeconnect.mirror.icons"
        private const val VIDEO = "kdeconnect.mirror.video"
        private const val AUDIO = "kdeconnect.mirror.audio"
        private const val STATE_SCREEN_OFF = "screen_off"
        private const val STATE_SCREEN_ON = "screen_on"
        private const val STATE_MOVED_TO_PHONE = "moved_to_phone"
        private const val MOVED_CHECK_MS = 1000L
        private const val MOVED_STOP_MS = 5000L

        /** scrcpy puts virtual displays in their own display group, with their own power state, from Android 13. */
        private val OWN_DISPLAY_POWER = Build.VERSION.SDK_INT >= 33

        private const val TAG = "KDE/ScreenMirror"

        private const val WAKE_INTERVAL_MS = 1500L

        private const val START_RETRIES = 2
        private const val DARK_CHECKS = 15
        private const val DARK_CHECK_MS = 200L
    }
}
