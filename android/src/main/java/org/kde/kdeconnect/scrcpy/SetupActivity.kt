/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.scrcpy

import android.Manifest
import android.annotation.SuppressLint
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import androidx.core.app.RemoteInput
import kotlin.concurrent.thread
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.kde.kdeconnect.KdeConnect
import org.kde.kdeconnect.helpers.NotificationHelper
import org.kde.kdeconnect.scrcpy.SelfAdb.Step
import org.kde.kdeconnect.ui.compose.KdeTheme
import org.kde.kdeconnect_tp.R

class SetupActivity : AppCompatActivity() {
    override fun onStop() {
        super.onStop()
        KdeConnect.getInstance().reloadAllDevicePlugins()
    }

    override fun onDestroy() {
        super.onDestroy()
        if (isFinishing) PairingNotification.cancel(this)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        setContent { KdeTheme(this) { Scaffold { padding -> Content(Modifier.padding(padding)) } } }
    }

    @Composable
    private fun Content(modifier: Modifier) {
        var step by remember { mutableStateOf<Step?>(null) }
        var code by remember { mutableStateOf("") }
        var error by remember { mutableStateOf<String?>(null) }
        var busy by remember { mutableStateOf(false) }
        val scope = rememberCoroutineScope()
        val notificationPermission = rememberLauncherForActivityResult(ActivityResultContracts.RequestPermission()) {}

        LaunchedEffect(Unit) {
            if (Build.VERSION.SDK_INT >= 33) notificationPermission.launch(Manifest.permission.POST_NOTIFICATIONS)
            while (true) {
                val next = withContext(Dispatchers.IO) { SelfAdb.step(this@SetupActivity) }
                when (next) {
                    Step.PAIR -> PairingNotification.show(this@SetupActivity)
                    Step.DONE, Step.UNSUPPORTED -> PairingNotification.cancel(this@SetupActivity)
                    else -> {}
                }
                step = next
                if (next == Step.DONE) error = null
                delay(2000)
            }
        }

        Column(modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(16.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
            Text(stringResource(R.string.mirror_setup_title), style = MaterialTheme.typography.headlineSmall)
            val current = step ?: return@Column Text(stringResource(R.string.mirror_setup_checking))
            Text(stringResource(R.string.mirror_setup_intro))
            val checks = listOf(R.string.mirror_check_android, R.string.mirror_check_wifi, R.string.mirror_check_developer, R.string.mirror_check_wireless, R.string.mirror_check_paired)
            checks.forEachIndexed { i, label ->
                val done = current.ordinal > i
                Text((if (done) "✓  " else "○  ") + stringResource(label), color = if (done) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.outline)
            }
            Text(stringResource(current.text))
            val (button, settings) = when (current) {
                Step.CONNECT_WIFI -> R.string.mirror_open_wifi to Settings.ACTION_WIFI_SETTINGS
                Step.ENABLE_DEVELOPER_OPTIONS -> R.string.mirror_open_about to Settings.ACTION_DEVICE_INFO_SETTINGS
                Step.ENABLE_WIRELESS_DEBUGGING, Step.PAIR -> R.string.mirror_open_developer to Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS
                else -> null to null
            }
            if (button != null) Button(onClick = { runCatching { startActivity(Intent(settings)) } }) { Text(stringResource(button)) }
            if (current == Step.DONE) when (Build.MANUFACTURER.lowercase()) {
                "xiaomi", "redmi", "poco" -> R.string.mirror_hint_xiaomi
                "oppo", "realme", "oneplus" -> R.string.mirror_hint_oppo
                else -> null
            }?.let { Text(stringResource(it), style = MaterialTheme.typography.bodySmall) }
            if (current == Step.PAIR) {
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    OutlinedTextField(
                        value = code,
                        onValueChange = { code = it.filter(Char::isDigit).take(6) },
                        label = { Text(stringResource(R.string.mirror_pairing_code_hint)) },
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.NumberPassword),
                        singleLine = true,
                        modifier = Modifier.weight(1f),
                    )
                    Button(enabled = code.length == 6 && !busy, onClick = {
                        busy = true
                        scope.launch {
                            error = withContext(Dispatchers.IO) { SelfAdb.pair(this@SetupActivity, code) }
                            busy = false
                        }
                    }) { Text(stringResource(R.string.mirror_pair)) }
                }
            }
            error?.let { Text(it, color = MaterialTheme.colorScheme.error) }
        }
    }
}

// Android closes the pairing dialog when another app comes to the front, so the code is typed into a notification reply
object PairingNotification {
    private const val ID = 0x4d49
    private const val KEY_CODE = "code"

    @SuppressLint("MissingPermission")
    fun show(context: Context, error: String? = null) {
        if (error == null && context.getSystemService(NotificationManager::class.java).activeNotifications.any { it.id == ID }) return
        val hint = context.getString(R.string.mirror_pairing_code_hint)
        val intent = PendingIntent.getBroadcast(context, 0, Intent(context, Receiver::class.java), PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_MUTABLE)
        val action = NotificationCompat.Action.Builder(R.drawable.ic_phonelink_36dp, hint, intent)
            .addRemoteInput(RemoteInput.Builder(KEY_CODE).setLabel(hint).build()).build()
        NotificationManagerCompat.from(context).notify(ID, NotificationCompat.Builder(context, NotificationHelper.Channels.HIGHPRIORITY)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(context.getString(R.string.mirror_setup_title))
            .setContentText(error ?: context.getString(R.string.mirror_notification_enter_code))
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .addAction(action)
            .build())
    }

    fun cancel(context: Context) = NotificationManagerCompat.from(context).cancel(ID)

    class Receiver : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val code = RemoteInput.getResultsFromIntent(intent)?.getCharSequence(KEY_CODE)?.toString()?.trim().orEmpty()
            val app = context.applicationContext
            val pending = goAsync()
            thread {
                try {
                    val error = SelfAdb.pair(app, code)
                    if (error == null) cancel(app) else show(app, error)
                } finally {
                    pending.finish()
                }
            }
        }
    }
}
