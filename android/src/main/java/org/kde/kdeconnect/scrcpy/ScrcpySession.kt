/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.scrcpy

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.util.Log
import io.github.muntashirakon.adb.AdbStream
import java.io.Closeable
import java.io.DataInputStream
import java.io.IOException
import java.io.InputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.SecureRandom
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.ThreadFactory
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.concurrent.thread
import org.kde.kdeconnect.Device
import org.kde.kdeconnect.NetworkPacket
import org.kde.kdeconnect.plugins.Plugin
import org.kde.kdeconnect_tp.R

/** A scrcpy server running as the shell user. Pass only non-default options: some phones abort on command lines over ~175 chars. */
class ScrcpySession(
    private val context: Context,
    options: List<String>,
    val video: Boolean = true,
    val audio: Boolean = false,
    val control: Boolean = true,
) : Closeable {
    private val scid = "%s%06x".format(SCID_PREFIX, SecureRandom().nextInt(0x1000000))

    private val remotePath = "/data/local/tmp/kdeconnect-scrcpy-$scid.jar"
    private val args = buildList {
        add("scid=$scid")
        add("tunnel_forward=true")
        // Without video, the device name would end up in the next socket
        if (!video) addAll(listOf("video=false", "send_device_meta=false"))
        if (!audio) add("audio=false")
        if (!control) add("control=false")
        addAll(options)
    }
    private val streams = CopyOnWriteArrayList<AdbStream>()
    @Volatile private var controlStream: AdbStream? = null
    @Volatile private var serverStream: AdbStream? = null
    private val displayCreated = CountDownLatch(1)
    private val exited = CountDownLatch(1)
    private val output = StringBuilder()
    private val closed = AtomicBoolean()

    // ADB reconnected during start: the server's output (and displayId) is lost, so the caller retries
    var reconnected = false
        private set
    lateinit var videoInput: InputStream
        private set
    lateinit var audioInput: InputStream
        private set
    lateinit var controlInput: InputStream
        private set
    @Volatile var displayId: Int? = null
        private set
    val log: String get() = synchronized(output) { output.toString() }

    fun start() {
        live += scid
        startReaper(context)
        val resets = SelfAdb.resets
        try {
            pushServer(context, remotePath)
            val server = track(SelfAdb.open(context, "shell:CLASSPATH=$remotePath app_process / com.genymobile.scrcpy.Server $VERSION ${args.joinToString(" ")} 2>&1"))
            serverStream = server
            thread(isDaemon = true, name = "scrcpy-server") { readOutput(server.openInputStream()) }
            // The server accepts the enabled sockets in this order; the first one starts with a dummy byte
            val opened = List(listOf(video, audio, control).count { it }) { i -> openSocket(expectDummyByte = i == 0) }.iterator()
            if (video) videoInput = opened.next().openInputStream()
            if (audio) audioInput = opened.next().openInputStream()
            if (control) controlInput = opened.next().also { controlStream = it }.openInputStream()
        } catch (e: Exception) {
            close()
            if (e is InterruptedException) Thread.currentThread().interrupt()
            throw e as? IOException ?: IOException(e)
        } finally {
            reconnected = SelfAdb.resets != resets
        }
    }

    private fun track(stream: AdbStream): AdbStream {
        streams += stream
        if (closed.get()) {
            stream.close()
            throw IOException("Session closed")
        }
        return stream
    }

    private fun openSocket(expectDummyByte: Boolean): AdbStream {
        repeat(50) {
            if (closed.get()) throw IOException("Session closed")
            if (exited.count == 0L) throw IOException("The scrcpy server exited: $log")
            val stream = runCatching { SelfAdb.open(context, "localabstract:scrcpy_$scid") }.getOrNull()
            if (stream != null && (!expectDummyByte || runCatching { SelfAdb.within(stream, 10_000) { stream.openInputStream().read() >= 0 } }.getOrDefault(false))) {
                return track(stream)
            }
            stream?.close()
            Thread.sleep(100)
        }
        throw IOException("The scrcpy server did not start: $log")
    }

    private fun readOutput(input: InputStream) {
        try {
            input.bufferedReader().lineSequence().forEach { line ->
                DISPLAY_ID.find(line)?.let {
                    displayId = it.groupValues[1].toInt()
                    displayCreated.countDown()
                }
                synchronized(output) {
                    output.append(line).append('\n')
                    if (output.length > 4096) output.delete(0, output.length - 4096)
                }
            }
        } catch (_: IOException) {
        } finally {
            exited.countDown()
            displayCreated.countDown()
        }
    }

    fun awaitDisplayId(): Int? = displayCreated.await(3, TimeUnit.SECONDS).let { displayId }

    fun awaitExit(timeoutMs: Long = 3000): Boolean = exited.await(timeoutMs, TimeUnit.MILLISECONDS)

    fun discardDeviceMessages() = thread(isDaemon = true) {
        runCatching { ByteArray(4096).let { while (controlInput.read(it) >= 0) Unit } }
    }

    fun send(message: ByteArray) {
        val stream = controlStream?.takeIf { !closed.get() } ?: throw IOException("No control socket")
        synchronized(stream) {
            stream.write(message, 0, message.size)
            stream.flush()
        }
    }

    override fun close() {
        if (closed.getAndSet(true)) return
        streams.filter { it !== serverStream }.forEach { runCatching { it.close() } }
        thread(isDaemon = true) {
            if (!awaitExit(1000)) {
                // The brackets keep pkill from matching the shell that runs it
                runCatching { SelfAdb.shell(context, "pkill -f 'scid=${scid.dropLast(1)}[${scid.last()}]'") }
                awaitExit(2000)
            }
            runCatching { serverStream?.close() }
            live -= scid
            reapOrphans(context)
        }
    }

    companion object {
        private val live: MutableSet<String> = ConcurrentHashMap.newKeySet()
        private val reaperStarted = AtomicBoolean()
        private val SERVER_PROCESS = Regex("\\s*(\\d+)\\s+app_process / com\\.genymobile\\.scrcpy\\.Server \\S+ scid=($SCID_PREFIX[0-9a-f]{6})\\b")

        // Kills servers this process doesn't track: an orphan would keep its display and the phone awake forever
        private fun startReaper(context: Context) {
            if (!reaperStarted.compareAndSet(false, true)) return
            val app = context.applicationContext
            thread(isDaemon = true, name = "scrcpy-reaper") {
                reapOrphans(app)
                while (true) {
                    Thread.sleep(60_000)
                    if (live.isNotEmpty()) reapOrphans(app)
                }
            }
        }

        @Synchronized
        private fun reapOrphans(context: Context) {
            if (!SelfAdb.isSetUp(context)) return
            runCatching {
                val orphans = SelfAdb.shell(context, "ps -A -o PID,ARGS | grep scrcpy.Server").lineSequence()
                    .mapNotNull { SERVER_PROCESS.find(it)?.destructured }
                    .filter { (_, scid) -> scid !in live }
                    .joinToString(" ") { (pid, _) -> pid }
                if (orphans.isNotEmpty()) SelfAdb.shell(context, "kill $orphans")
            }.onFailure { Log.w("ScrcpySession", "Cannot reap orphaned scrcpy servers", it) }
        }

        private const val VERSION = "5.0.1"
        private val DISPLAY_ID = Regex("New display: .* \\(id=(\\d+)\\)")
        private const val SCID_PREFIX = "4b"
        private val PACKAGE_NAME = Regex("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+")

        fun codecOption(codec: String?): String? = codec?.takeIf { it == "h265" || it == "av1" }?.let { "video_codec=$it" }

        fun isValidPackageName(name: String?): Boolean = name != null && name.length <= 255 && PACKAGE_NAME.matches(name)

        private fun pushServer(context: Context, path: String) {
            val jar = context.assets.open("scrcpy-server-v$VERSION.jar").use { it.readBytes() }
            SelfAdb.open(context, "sync:").use { stream ->
                SelfAdb.within(stream, 20_000) {
                    fun header(id: String, value: Int) =
                        ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).put(id.toByteArray()).putInt(value).array()
                    val out = stream.openOutputStream()
                    val target = "$path,420".toByteArray()
                    out.write(header("SEND", target.size) + target)
                    for (offset in jar.indices step 65536) {
                        val n = minOf(65536, jar.size - offset)
                        out.write(header("DATA", n))
                        out.write(jar, offset, n)
                    }
                    out.write(header("DONE", 0))
                    out.flush()
                    val reply = ByteArray(8)
                    DataInputStream(stream.openInputStream()).readFully(reply)
                    if (String(reply, 0, 4) != "OKAY") throw IOException("Could not copy the scrcpy server to the phone")
                }
            }
        }
    }
}

/** A shared control-only scrcpy server for features that need the shell user without a mirror window. */
object ShellBridge {
    private val users = HashSet<String>()
    private var worker: Thread? = null
    private val writer = Executors.newSingleThreadExecutor { r -> Thread(r, "shell-bridge-writer").apply { isDaemon = true } }

    @Volatile private var session: ScrcpySession? = null
    @Volatile var onClipboard: ((String) -> Unit)? = null
    @Volatile var generation = 0
        private set

    fun acquire(context: Context, user: String) = synchronized(users) {
        if (users.add(user) && worker == null) {
            val app = context.applicationContext
            worker = thread(isDaemon = true, name = "shell-bridge") { run(app) }
        }
    }

    fun release(user: String) = synchronized(users) {
        if (users.remove(user) && users.isEmpty()) {
            worker?.interrupt()
            worker = null
            session?.close()
        }
    }

    val isReady: Boolean get() = session != null

    fun isServing(prefix: String): Boolean = session != null && synchronized(users) { users.any { it.startsWith(prefix) } }

    fun send(message: ByteArray): Boolean {
        val s = session ?: return false
        writer.execute { runCatching { s.send(message) } }
        return true
    }

    private fun run(context: Context) {
        var backoff = MIN_BACKOFF_MS
        try {
            while (!Thread.interrupted()) {
                val started = System.currentTimeMillis()
                if (SelfAdb.isSetUp(context)) {
                    val s = ScrcpySession(context, listOf("power_on=false"), video = false)
                    try {
                        s.start()
                        if (!publish(s)) return
                        readClipboardMessages(s.controlInput) { onClipboard?.invoke(it) }
                    } catch (e: Exception) {
                        Log.w("ShellBridge", "The control server ended", e)
                    } finally {
                        unpublish(s)
                        s.close()
                    }
                }
                if (!isCurrentWorker()) return
                backoff = if (System.currentTimeMillis() - started > 10_000) MIN_BACKOFF_MS else minOf(backoff * 2, 60_000L)
                Thread.sleep(backoff)
            }
        } catch (_: InterruptedException) {
        }
    }

    // Locked sections live outside run(): synchronized{} with return inside try/finally fails Android 11's verifier

    private fun publish(s: ScrcpySession): Boolean = synchronized(users) {
        isCurrentWorker().also { if (it) session = s.also { generation++ } }
    }

    private fun unpublish(s: ScrcpySession) = synchronized(users) { if (session === s) session = null }

    private fun isCurrentWorker(): Boolean = synchronized(users) { worker == Thread.currentThread() }

    private fun readClipboardMessages(input: InputStream, onClipboard: (String) -> Unit) {
        val data = DataInputStream(input)
        while (true) {
            when (val type = data.read()) {
                -1 -> return
                0 -> {
                    val length = data.readInt()
                    if (length !in 0..ScrcpyControl.MAX_MESSAGE) throw IOException("Corrupt device message")
                    onClipboard(String(ByteArray(length).also { data.readFully(it) }, Charsets.UTF_8))
                }
                1 -> data.readLong()
                2 -> {
                    data.readUnsignedShort()
                    data.readFully(ByteArray(data.readUnsignedShort()))
                }
                else -> throw IOException("Unknown device message $type")
            }
        }
    }

    private const val MIN_BACKOFF_MS = 2_000L
}

abstract class ScrcpyPlugin : Plugin() {
    protected abstract val idKey: String
    protected abstract val statusType: String

    // An exception leaving a pool thread would end the whole app
    protected val threads = ThreadFactory { task ->
        Thread(task).apply { setUncaughtExceptionHandler { _, e -> Log.w("ScrcpyPlugin", "A task ended with an exception", e) } }
    }
    protected val executor: ExecutorService = Executors.newCachedThreadPool(threads)

    override fun checkRequiredPermissions(): Boolean = SelfAdb.isSetUp(context)
    override fun loadPluginWhenRequiredPermissionsMissing(): Boolean = true
    override val permissionLabel: String get() = context.getString(R.string.adb_permission)
    override fun openPermissionsSetup(activity: Activity): Boolean = true.also { activity.startActivity(Intent(activity, SetupActivity::class.java)) }

    override fun onDestroy() { executor.shutdownNow() }

    protected fun status(id: String, state: String, message: String? = null) = device.sendPacket(NetworkPacket(statusType).apply {
        this[idKey] = id
        this["state"] = state
        message?.let { this["message"] = it }
    })

    protected fun relay(type: String, id: String, input: InputStream, onEnd: () -> Unit = {}) {
        val np = NetworkPacket(type).apply { this[idKey] = id }
        np.payload = NetworkPacket.Payload(input, -1)
        executor.execute { try { device.sendPacketBlocking(np, IGNORE, true) } finally { onEnd() } }
    }

    companion object {
        const val STATE_NEEDS_SETUP = "needs_setup"
        const val STATE_STOPPED = "stopped"
        const val STATE_ERROR = "error"

        private val IGNORE = object : Device.SendPacketStatusCallback() {
            override fun onSuccess() {}
            override fun onFailure(e: Throwable) {}
        }
    }
}
