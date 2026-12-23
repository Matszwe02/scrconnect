/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import android.app.Activity
import android.app.ActivityOptions
import android.app.Notification
import android.content.BroadcastReceiver
import android.content.ClipData
import android.content.ContentResolver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ApplicationInfo
import android.graphics.Bitmap
import android.graphics.Canvas
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.PowerManager
import android.os.SystemClock
import android.util.Base64
import android.view.Display
import androidx.core.content.ContextCompat
import io.github.muntashirakon.adb.AdbStream
import java.io.ByteArrayOutputStream
import java.io.FilterInputStream
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.concurrent.thread
import kotlinx.serialization.json.JsonObjectBuilder
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import org.kde.kdeconnect.NetworkPacket
import org.kde.kdeconnect.helpers.FilesHelper
import org.kde.kdeconnect.plugins.PluginFactory.LoadablePlugin
import org.kde.kdeconnect.plugins.notifications.NotificationReceiver
import org.kde.kdeconnect.plugins.notifications.NotificationsPlugin
import org.kde.kdeconnect.scrcpy.AppAudioCapture
import org.kde.kdeconnect.scrcpy.ControlSplitter
import org.kde.kdeconnect.scrcpy.ScrcpyControl
import org.kde.kdeconnect.scrcpy.ScrcpyPlugin
import org.kde.kdeconnect.scrcpy.ScrcpySession
import org.kde.kdeconnect.scrcpy.SelfAdb
import org.kde.kdeconnect.ui.PluginSettingsFragment
import org.kde.kdeconnect_tp.R

/** Mirrors the phone's screen, or single apps on virtual displays, by relaying scrcpy's sockets as packet payloads. */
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

    fun openOnPcEnabled(): Boolean = preferences.getBoolean("mirror_open_on_pc", true) && SelfAdb.isSetUp(context)

    // handoff: the task moved from the phone into this window, to bring back on close
    private class Live(val session: ScrcpySession, val packageName: String?, @Volatile var handoff: Handoff.Task?, val app: Boolean) {
        @Volatile var appAudio: AdbStream? = null
        @Volatile var lastWake = 0L
        @Volatile var shown: Handoff.Task? = null
        @Volatile var moved = false
        val controlSplitter = ControlSplitter()

        fun close() {
            session.close()
            runCatching { appAudio?.close() }
        }
    }

    @Volatile private var lastForeground: Handoff.Task? = null
    private val sessions = ConcurrentHashMap<String, Live>()
    private val starting = ConcurrentHashMap.newKeySet<String>()
    private val controlSender = Executors.newSingleThreadExecutor()
    private val drags by lazy { DragHandler(context, ::reportDrag) } // the plugin's context is set after its constructor ran
    private val catchers = ConcurrentHashMap<String, DragCatcher>()
    private val watchingApps = AtomicBoolean()

    private val screenReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val off = intent.action == Intent.ACTION_SCREEN_OFF
            sessions.filterValues { !it.app }.keys.forEach { status(it, if (off) "screen_off" else "screen_on") }
            val apps = sessions.filterValues { it.app }.keys
            if (off && apps.isNotEmpty() && !OWN_DISPLAY_POWER) {
                // Before Android 13 app displays go off with the phone's: wake it, keeping it dark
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

    // Android 13+: app displays stay off until a press in the window, so the phone must not time out meanwhile
    @Suppress("DEPRECATION")
    private val awake: PowerManager.WakeLock by lazy {
        context.getSystemService(PowerManager::class.java).newWakeLock(PowerManager.SCREEN_DIM_WAKE_LOCK, "scrconnect:app windows")
            .apply { setReferenceCounted(false) }
    }

    private fun updateAwake() {
        if (!OWN_DISPLAY_POWER) return
        synchronized(awake) { if (sessions.values.any { it.app }) awake.acquire() else awake.release() }
    }

    private fun displayOff(displayId: Int) =
        context.getSystemService(DisplayManager::class.java).getDisplay(displayId)?.state == Display.STATE_OFF

    /** Input for a dark app window is dropped; a press wakes it instead. */
    private fun control(id: String, data: ByteArray) {
        val live = sessions[id] ?: return
        val messages = live.controlSplitter.push(data)
        messages.forEach { watchPress(id, live, it) }
        val display = live.session.displayId
        val dark = live.app && OWN_DISPLAY_POWER && live.controlSplitter.splitting && display != null && displayOff(display)
        messages.filter { !dark || !ScrcpyControl.isInput(it) }.forEach { send(id, it) }
        if (dark && messages.any(ScrcpyControl::isPress)) wake(id, live)
    }

    private fun watchPress(id: String, live: Live, message: ByteArray) {
        when (ScrcpyControl.touchAction(message)) {
            ScrcpyControl.ACTION_DOWN -> {
                catchers.remove(id)?.close()
                catcher(id, live)?.arm()
            }
            ScrcpyControl.ACTION_UP -> catchers[id]?.disarm()
        }
    }

    private fun catcher(id: String, live: Live): DragCatcher? =
        (if (live.app) live.session.displayId else Display.DEFAULT_DISPLAY)?.let { DragCatcher(context, it).also { c -> catchers[id] = c } }

    private fun wake(id: String, live: Live) {
        val now = SystemClock.uptimeMillis()
        // On a display that is already on, BACK_OR_SCREEN_ON presses BACK
        if (now - live.lastWake < 1500) return
        live.lastWake = now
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
        starting.clear() // a start still running closes its own session
        sessions.values.forEach { it.close() }
        sessions.clear()
        updateAwake()
        controlSender.shutdownNow()
        super.onDestroy()
    }

    override fun onPacketReceived(np: NetworkPacket): Boolean {
        val id = np.getString("sessionId", "")
        when (np.type) {
            APPS_REQUEST -> executor.execute { sendApps(np.getStringList("icons")) }
            REQUEST -> if (starting.add(id)) executor.execute {
                runCatching { start(id, np) }.onFailure { stop(id); status(id, STATE_ERROR, it.message) }
                starting.remove(id)
            }
            CONTROL -> runCatching { Base64.decode(np.getString("data", ""), Base64.DEFAULT) }.getOrNull()?.let { control(id, it) }
            STOP -> stop(id)
            OPEN -> executor.execute { sessions[id]?.let { openNotification(id, it, np.getString("notificationId", ""), np.getStringOrNull("package")) } }
            HANDOFF_RETURN -> executor.execute { handoffReturn(id) }
            DRAG -> drag(id, np)
        }
        return true
    }

    // Icons are slow to draw, so they are sent only for the apps asked for
    private fun sendApps(iconsFor: List<String>?) {
        val pm = context.packageManager
        val apps = pm.queryIntentActivities(Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER), 0)
            .map { it.activityInfo.applicationInfo }
            .distinctBy { it.packageName }
            .filter { it.packageName != context.packageName }
        fun reply(type: String, key: String, list: List<ApplicationInfo>, entry: JsonObjectBuilder.(ApplicationInfo) -> Unit) = device.sendPacket(
            NetworkPacket(type).apply { this[key] = buildJsonArray { list.forEach { add(buildJsonObject { put("package", it.packageName); entry(it) }) } } }
        )
        if (iconsFor == null) {
            return reply(APPS, "apps", apps) {
                put("label", it.loadLabel(pm).toString())
                put("system", it.flags and ApplicationInfo.FLAG_SYSTEM != 0)
            }
        }
        apps.filter { it.packageName in iconsFor }.chunked(20).forEach { batch ->
            reply(ICONS, "icons", batch) {
                val bitmap = Bitmap.createBitmap(64, 64, Bitmap.Config.ARGB_8888)
                it.loadIcon(pm).apply { setBounds(0, 0, 64, 64) }.draw(Canvas(bitmap))
                val png = ByteArrayOutputStream()
                bitmap.compress(Bitmap.CompressFormat.PNG, 100, png)
                bitmap.recycle()
                put("icon", Base64.encodeToString(png.toByteArray(), Base64.NO_WRAP))
            }
        }
    }

    private fun reportDrag(id: String, state: String, accepted: Boolean? = null) = device.sendPacket(
        NetworkPacket(DRAG_STATE).apply {
            this["sessionId"] = id
            this["state"] = state
            accepted?.let { this["accepted"] = it }
        }
    )

    private fun drag(id: String, np: NetworkPacket) {
        val action = np.getString("action", "")
        if (action == "out") return dragOut(id)
        if (action != "begin") {
            catchers[id]?.release()
            return drags.cancel(id)
        }
        catchers.remove(id)?.close()
        val live = sessions[id]
        if (live == null && id != SHARED_DRAG_ID) {
            np.payload?.close()
            return
        }
        val generation = drags.next(id)
        executor.execute {
            try {
                val display = if (live?.app == true) live.session.awaitDisplayId() else Display.DEFAULT_DISPLAY
                drags.run(id, generation, display, np)
            } finally {
                np.payload?.close()
            }
        }
    }

    private fun dragOut(id: String) {
        drags.cancel(id)
        val live = sessions[id] ?: return
        val catcher = catchers[id] ?: catcher(id, live) ?: return reportDrag(id, "out_none")
        catcher.take(object : DragCatcher.Listener {
            override fun ready() = reportDrag(id, "out_ready")
            override fun none() = reportDrag(id, "out_none")
            override fun lost() = reportDrag(id, "out_failed")
            override fun dropped(clip: ClipData) {
                thread(name = "drag-out") { sendDragged(id, clip) }
            }
        })
    }

    fun sendSharedDrag(clip: ClipData) = thread(name = "shared-drag-out") { sendDragged(SHARED_DRAG_ID, clip) }

    private fun sendDragged(id: String, clip: ClipData) {
        val items = (0 until clip.itemCount).map(clip::getItemAt)
        val packets = items.mapNotNull { it.uri }
            // Never our own files
            .filter { it.scheme == ContentResolver.SCHEME_CONTENT && it.authority?.startsWith(context.packageName) == false }
            .take(20)
            .mapNotNull { uri ->
                runCatching { FilesHelper.uriToNetworkPacket(context, uri, DRAG_ITEM) }.getOrNull()
                    ?.takeIf { (it.payloadSize <= DragRequest.MAX_FILE_BYTES).also { fits -> if (!fits) it.payload?.close() } }
            }.ifEmpty {
            val text = items.mapNotNull { item ->
                item.text?.toString() ?: item.uri?.takeIf { it.scheme == "http" || it.scheme == "https" }?.toString()
            }.joinToString("\n")
            listOfNotNull(DragRequest.text(text)?.let { NetworkPacket(DRAG_ITEM).apply { this["text"] = it } })
        }
        if (packets.isEmpty()) return reportDrag(id, "out_failed")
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
        // Android 13+ app windows capture only their own app's sound
        val audio = np.getBoolean("audio", false)
        val ownAppAudio = audio && app && Build.VERSION.SDK_INT >= 33
        val interactive = context.getSystemService(PowerManager::class.java).isInteractive
        val keepDark = app && !interactive && !OWN_DISPLAY_POWER
        val options = buildList {
            ScrcpySession.codecOption(np.getStringOrNull("codec"))?.let { add(it) }
            add("keep_active=true")
            if (keepDark) add("power_off_on_close=true")
            if (app && OWN_DISPLAY_POWER) add("power_on=false")
            if (audio && !ownAppAudio) add("audio_codec=raw")
            if (app) {
                val w = np.getInt("width", 0).coerceIn(0, 0xFFFF)
                val h = np.getInt("height", 0).coerceIn(0, 0xFFFF)
                // Fixed for the whole session; without it a flex display has 160 dpi, whatever the computer's scale
                val dpi = np.getInt("dpi", 0).coerceIn(0, 960)
                add("new_display=" + (if (w > 0 && h > 0) "${w}x$h" else "") + if (dpi > 0) "/$dpi" else "")
                add("vd_system_decorations=false")
                add("flex_display=true")
                add("vd_destroy_content=false")
            }
        }
        // A dark phone drops input
        if (app && OWN_DISPLAY_POWER && !interactive) wakePhone()
        val session = runCatching { startSession(options, audio && !ownAppAudio) }.getOrElse { return status(id, STATE_ERROR, it.message) }
        val handoffTask = lastForeground?.takeIf { handoff && it.id == np.getInt("handoffTaskId", -1) }
        val live = Live(session, pkg, handoffTask, app)
        sessions.put(id, live)?.close()
        if (id !in starting) return stop(id) // closed on the computer meanwhile
        updateAwake()
        if (app) watchApps()
        // The server turns the screen on: turn it off once video flows
        val video = object : FilterInputStream(session.videoInput) {
            private var first = keepDark

            override fun read(b: ByteArray, off: Int, len: Int): Int = super.read(b, off, len).also {
                if (first && it > 0) {
                    first = false
                    send(id, ScrcpyControl.displayPower(false))
                }
            }
        }
        relay(VIDEO, id, video) {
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
                relay(AUDIO, id, capture.openInputStream()) { runCatching { capture.close() } }
            }
        }
        if (app && OWN_DISPLAY_POWER) executor.execute { wakeIfDark(id, live) }
        when {
            handoff && handoffTask != null && Handoff.move(context, handoffTask, session.awaitDisplayId() ?: -1) ->
                checkHandoffSurvived(id, live, handoffTask)
            !handoff && notificationId != null -> openNotification(id, live, notificationId, pkg)
            app || handoff -> pkg?.let { send(id, ScrcpyControl.startApp(it)) }
        }
    }

    // Retries when ADB reconnected mid-start
    private fun startSession(options: List<String>, audio: Boolean, retries: Int = 2): ScrcpySession {
        val session = ScrcpySession(context, options, audio = audio)
        val failure = runCatching { session.start() }.exceptionOrNull()
        if (session.reconnected && retries > 0 && !Thread.currentThread().isInterrupted) {
            session.close()
            return startSession(options, audio, retries - 1)
        }
        return session.also { failure?.let { throw it } }
    }

    // A new app display may turn off a moment after it appears when the phone dozes
    private fun wakeIfDark(id: String, live: Live) {
        val display = live.session.awaitDisplayId() ?: return
        repeat(15) {
            if (sessions[id] !== live) return
            if (displayOff(display)) return wake(id, live)
            Thread.sleep(200)
        }
    }

    // Polls tasks to end a session whose app was opened on the phone (only system apps get told about task changes)
    private fun watchApps() {
        if (!watchingApps.compareAndSet(false, true)) return
        runCatching {
            executor.execute {
                try {
                    while (sessions.values.any { it.app }) {
                        Thread.sleep(1000)
                        checkMovedToPhone()
                    }
                } catch (_: InterruptedException) {
                    return@execute
                } finally {
                    watchingApps.set(false)
                }
                if (sessions.values.any { it.app }) watchApps()
            }
        }.onFailure { watchingApps.set(false) }
    }

    private fun checkMovedToPhone() {
        val apps = sessions.filterValues { it.app && !it.moved && it.session.displayId != null }
        if (apps.isEmpty()) return
        val stacks = Handoff.stacks(context) ?: return
        for ((id, live) in apps) {
            val display = live.session.displayId ?: continue
            val top = Handoff.top(context, stacks, display)
            if (top != null) {
                live.shown = top
                continue
            }
            val shown = live.shown ?: continue
            if (Handoff.displayOf(stacks, shown.id) != Display.DEFAULT_DISPLAY || sessions[id] !== live) continue
            live.moved = true
            status(id, "moved_to_phone")
            stopUnlessStopped(id, live)
        }
    }

    // For older desktops that don't know moved_to_phone
    private fun stopUnlessStopped(id: String, live: Live) = runCatching {
        executor.execute {
            if (runCatching { Thread.sleep(5000) }.isFailure || sessions[id] !== live) return@execute
            stop(id)
            status(id, STATE_STOPPED)
        }
    }

    // Some apps close themselves when moved to another display
    private fun checkHandoffSurvived(id: String, live: Live, task: Handoff.Task) = executor.execute {
        Thread.sleep(2000)
        if (sessions[id] !== live || Handoff.exists(context, task.id)) return@execute
        live.handoff = null
        send(id, ScrcpyControl.startApp(task.packageName))
    }

    private fun openNotification(id: String, live: Live, notificationId: String, packageName: String?) {
        val display = live.session.awaitDisplayId() ?: return
        val pkg = packageName?.takeIf(ScrcpySession::isValidPackageName) ?: live.packageName
        pkg?.let { Handoff.find(context, it) }?.let { Handoff.move(context, it, display) }
        if (!sendNotificationIntent(notificationId, display) && pkg != null) send(id, ScrcpyControl.startApp(pkg))
    }

    private fun sendNotificationIntent(notificationId: String, displayId: Int): Boolean {
        val sent = ArrayBlockingQueue<Boolean>(1)
        NotificationReceiver.RunCommand(context) { service ->
            sent.offer(runCatching {
                val sbn = service.activeNotifications.firstOrNull { NotificationsPlugin.getNotificationKeyCompat(it) == notificationId }
                val intent = sbn?.notification?.contentIntent ?: return@runCatching false
                val options = ActivityOptions.makeBasic().setLaunchDisplayId(displayId)
                if (Build.VERSION.SDK_INT >= 36) {
                    options.setPendingIntentBackgroundActivityStartMode(ActivityOptions.MODE_BACKGROUND_ACTIVITY_START_ALLOW_ALWAYS)
                } else if (Build.VERSION.SDK_INT >= 34) {
                    @Suppress("DEPRECATION")
                    options.setPendingIntentBackgroundActivityStartMode(ActivityOptions.MODE_BACKGROUND_ACTIVITY_START_ALLOWED)
                }
                intent.send(context, 0, null, null, null, null, options.toBundle())
                if (sbn.notification.flags and Notification.FLAG_AUTO_CANCEL != 0) service.cancelNotification(sbn.key)
                true
            }.getOrDefault(false))
        }
        return sent.poll(3, TimeUnit.SECONDS) == true
    }

    // Share input devices left the phone with the button held: offer the foreground app (package, task, label)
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
        val live = sessions[id] ?: return stop(id)
        val task = live.handoff ?: live.session.displayId?.let { Handoff.top(context, it) }
        val moved = task != null && Handoff.move(context, task, 0)
        stop(id)
        status(id, STATE_STOPPED)
        live.session.awaitExit()
        wakePhone()
        val pkg = task?.packageName ?: live.packageName
        if (!moved && pkg != null) Handoff.bringToFront(context, pkg, task?.component)
    }

    private fun wakePhone() = runCatching { SelfAdb.shell(context, "input keyevent 224") }

    private fun stop(id: String) {
        starting.remove(id)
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
        private const val SHARED_DRAG_ID = "shared"
        private const val STATUS = "kdeconnect.mirror.status"
        private const val APPS = "kdeconnect.mirror.apps"
        private const val ICONS = "kdeconnect.mirror.icons"
        private const val VIDEO = "kdeconnect.mirror.video"
        private const val AUDIO = "kdeconnect.mirror.audio"

        // Android 13+: virtual displays have their own power state
        private val OWN_DISPLAY_POWER = Build.VERSION.SDK_INT >= 33
    }
}
