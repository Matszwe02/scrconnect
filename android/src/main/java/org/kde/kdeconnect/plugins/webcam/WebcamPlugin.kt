/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.webcam

import android.content.Context
import android.content.pm.PackageManager
import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.os.Build
import android.util.Log
import androidx.core.content.edit
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.DataInputStream
import java.io.IOException
import java.io.InputStream
import java.io.SequenceInputStream
import java.nio.ByteBuffer
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.ExecutionException
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import org.kde.kdeconnect.NetworkPacket
import org.kde.kdeconnect.plugins.PluginFactory.LoadablePlugin
import org.kde.kdeconnect.scrcpy.ScrcpyPlugin
import org.kde.kdeconnect.scrcpy.ScrcpySession
import org.kde.kdeconnect.scrcpy.SelfAdb
import org.kde.kdeconnect_tp.R

/** The phone's cameras as webcams on the computer (scrcpy camera capture, Android 12+), running only while in use. */
@LoadablePlugin
class WebcamPlugin : ScrcpyPlugin() {
    override val displayName: String get() = context.getString(R.string.pref_plugin_webcam)
    override val description: String get() = context.getString(R.string.pref_plugin_webcam_desc)
    override val isCompatible: Boolean
        get() = super.isCompatible && Build.VERSION.SDK_INT >= 31 && context.packageManager.hasSystemFeature(PackageManager.FEATURE_CAMERA_ANY)
    override val isEnabledByDefault = false
    override val supportedPacketTypes = arrayOf(CAMERAS_REQUEST, START, STOP)
    override val outgoingPacketTypes = arrayOf(CAMERAS, VIDEO, STATUS)
    override val idKey = "streamId"
    override val statusType = STATUS

    private class Stream(val session: ScrcpySession, val camera: String)

    private val cameras get() = context.getSystemService(CameraManager::class.java)
    private val streams = ConcurrentHashMap<String, Stream>()
    private val pending = ConcurrentHashMap.newKeySet<String>()

    // One start at a time: two starts would take each other's camera
    private val starter = Executors.newSingleThreadExecutor(threads)

    // Remembers what worked: a failing camera is slow and may drop all cameras
    private val prefs get() = context.getSharedPreferences("webcam", Context.MODE_PRIVATE)

    private fun working(camera: String): Pair<String, Boolean>? =
        prefs.getString("working_$camera", null)?.split(',')?.takeIf { it.size == 2 }?.let { it[0] to (it[1] == "size") }

    private fun setWorking(camera: String, value: Pair<String, Boolean>?) = prefs.edit {
        if (value == null) remove("working_$camera") else putString("working_$camera", value.first + if (value.second) ",size" else ",default")
    }

    override fun onDestroy() {
        streams.values.forEach { it.session.close() }
        streams.clear()
        starter.shutdownNow()
        super.onDestroy()
    }

    override fun onPacketReceived(np: NetworkPacket): Boolean {
        val id = np.getString("streamId", "")
        when (np.type) {
            CAMERAS_REQUEST -> executor.execute { sendCameras() }
            START -> if (pending.add(id)) starter.execute {
                runCatching { start(id, np) }.onFailure { streams.remove(id)?.session?.close(); status(id, STATE_ERROR, it.message) }
                pending.remove(id)
            }
            STOP -> streams.remove(id)?.session?.close() ?: pending.remove(id)
        }
        return true
    }

    private fun facing(id: String) = when (cameras.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING)) {
        CameraCharacteristics.LENS_FACING_FRONT -> "front"
        CameraCharacteristics.LENS_FACING_BACK -> "back"
        else -> "external"
    }

    private fun sendCameras() = device.sendPacket(NetworkPacket(CAMERAS).apply {
        this["cameras"] = buildJsonArray {
            for (id in cameras.cameraIdList) {
                val sizes = cameras.getCameraCharacteristics(id).get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
                    ?.getOutputSizes(SurfaceTexture::class.java).orEmpty().filter { it.width * it.height >= 320 * 240 }
                add(buildJsonObject {
                    put("id", id)
                    put("facing", facing(id))
                    put("sizes", JsonArray(sizes.map { JsonArray(listOf(JsonPrimitive(it.width), JsonPrimitive(it.height))) }))
                })
            }
        }
    })

    private fun start(id: String, np: NetworkPacket) {
        val camera = np.getString("cameraId", "")
        if (id.isEmpty() || id !in pending) return
        if (camera !in cameras.cameraIdList) return status(id, STATE_ERROR, context.getString(R.string.webcam_camera_missing, camera))
        if (!SelfAdb.isSetUp(context)) return status(id, STATE_NEEDS_SETUP)
        val (width, height) = np.getInt("width", 0).coerceIn(0, 8192) to np.getInt("height", 0).coerceIn(0, 8192)
        val size = "camera_size=${width}x$height".takeIf { width > 0 && height > 0 }
        // Fallbacks: default size, then other cameras facing the same way (Galaxy S22 quirks)
        val facing = facing(camera)
        val candidates = (listOfNotNull(working(camera), (camera to true).takeIf { size != null }, camera to false) +
            cameras.cameraIdList.filter { it != camera && facing(it) == facing }.map { it to false }).distinct()
        streams.entries.filter { it.value.camera == camera }.forEach { (other, s) ->
            if (streams.remove(other, s)) {
                s.session.close()
                s.session.awaitExit()
                status(other, STATE_STOPPED)
            }
        }
        // Opening another camera would disconnect the running one
        if (streams.isNotEmpty()) return status(id, "busy")
        runCatching { SelfAdb.shell(context, FREE_CAMERAS) }
        var error: String? = null
        val dropped = HashSet<String>()
        var retries = 0
        val queue = ArrayDeque(candidates)
        while (queue.isNotEmpty()) {
            val (candidate, withSize) = queue.removeFirst()
            if (candidate in dropped) continue
            val options = listOfNotNull("video_source=camera", "camera_id=$candidate", "video_bit_rate=4000000", ScrcpySession.codecOption(np.getStringOrNull("codec"))) +
                if (withSize && size != null) listOf(size, "camera_fps=30") else listOf("max_size=1280")
            val session = ScrcpySession(context, options, control = false)
            val attempt = executor.submit<ByteArray?> {
                session.start()
                readUntilPictures(session.videoInput)
            }
            val begin = try {
                attempt.get(12, TimeUnit.SECONDS)
            } catch (e: ExecutionException) {
                val cause = e.cause as? IOException ?: run { session.close(); throw e }
                error = error ?: "camera $candidate: ${cause.message}"
                null
            } catch (_: TimeoutException) {
                null
            } catch (e: Exception) {
                attempt.cancel(true)
                session.close()
                throw e
            }
            attempt.cancel(true)
            if (id !in pending) return session.close()
            if (begin != null) {
                setWorking(camera, candidate to withSize)
                val stream = Stream(session, camera)
                streams.put(id, stream)?.session?.close()
                relay(VIDEO, id, SequenceInputStream(ByteArrayInputStream(begin), session.videoInput)) {
                    if (streams.remove(id, stream)) {
                        session.close()
                        status(id, STATE_STOPPED)
                    }
                }
                return
            }
            session.close()
            session.awaitExit()
            val log = session.log
            Log.w("WebcamPlugin", "Camera $candidate did not stream:\n$log")
            if (working(camera) == candidate to withSize) setWorking(camera, null)
            val said = log.lines().filter { it.startsWith("[server] ERROR") || it.startsWith("[server] WARN") }.take(2)
            error = error ?: ("camera $candidate: " + said.joinToString(" | ") { it.removePrefix("[server] ") }.ifEmpty { context.getString(R.string.webcam_no_picture) })
            if ("Camera disconnected" in log) dropped += candidate
            // After such a drop the S22 takes all its cameras away for about 3 s
            val retry = "not found" in log && retries++ < 4
            if (retry) queue.addFirst(candidate to withSize)
            Thread.sleep(if (retry || candidate in dropped) 1500 else 300)
        }
        status(id, STATE_ERROR, error)
    }

    companion object {
        private const val CAMERAS_REQUEST = "kdeconnect.webcam.cameras.request"
        private const val START = "kdeconnect.webcam.start"
        private const val STOP = "kdeconnect.webcam.stop"
        private const val CAMERAS = "kdeconnect.webcam.cameras"
        private const val VIDEO = "kdeconnect.webcam.video"
        private const val STATUS = "kdeconnect.webcam.status"
        private const val FREE_CAMERAS = "pkill -f 'video_source=[c]amera'; " +
            "for i in 1 2 3 4 5 6 7 8 9 10; do pgrep -f 'video_source=[c]amera' >/dev/null || break; sleep 0.2; done"

        // Reads until pictures flowed for forMs; null if the server could not capture
        internal fun readUntilPictures(stream: InputStream, forMs: Long = 1000, clock: () -> Long = System::currentTimeMillis): ByteArray? {
            val read = ByteArrayOutputStream()
            val input = DataInputStream(stream)
            fun next(n: Int): ByteBuffer = ByteBuffer.wrap(ByteArray(n).also { input.readFully(it); read.write(it) })
            try {
                next(64)
                if (next(4).int in 0..1) return null
                var firstPicture: Long? = null
                while (firstPicture == null || clock() - firstPicture < forMs) {
                    val header = next(12)
                    val flags = header.long
                    if (flags < 0) continue
                    val length = header.int
                    if (length !in 0..(32 shl 20)) return null
                    next(length)
                    if ((flags and (1L shl 62)) == 0L && firstPicture == null) firstPicture = clock() // not a config packet
                }
            } catch (_: IOException) {
                return null
            }
            return read.toByteArray()
        }
    }
}
