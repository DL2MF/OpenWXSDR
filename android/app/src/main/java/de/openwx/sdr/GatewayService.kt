package de.openwx.sdr

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import android.util.Log
import com.chaquo.python.Python
import com.chaquo.python.android.AndroidPlatform
import java.io.File
import kotlin.concurrent.thread

/**
 * The OpenWXSDR gateway as a foreground service: the shared Python gateway
 * (openwxsdr.py, src/) on Chaquopy, its receivers as libowxcore sessions in
 * this process, the web UI on http://127.0.0.1:<port> (and the LAN when
 * webui.host is 0.0.0.0, as in config.yaml.example).
 *
 * Python runs once per process; new USB devices are handed to the running
 * gateway (update_usb), which restarts its receivers.
 */
class GatewayService : Service() {

    companion object {
        const val ACTION_START = "de.openwx.sdr.START"
        const val ACTION_USB = "de.openwx.sdr.USB"
        const val ACTION_STOP = "de.openwx.sdr.STOP"
        private const val CHANNEL = "gateway"
        private const val NOTIFICATION_ID = 1
        private const val TAG = "OpenWXSDR"

        @Volatile var port: Int = 5000
        @Volatile var started = false
        @Volatile var status: String = "Starting"

        fun start(context: Context, action: String = ACTION_START) {
            val i = Intent(context, GatewayService::class.java).setAction(action)
            if (Build.VERSION.SDK_INT >= 26) context.startForegroundService(i) else context.startService(i)
        }
    }

    private val opened = mutableListOf<UsbSdrs.Opened>()
    private var wakeLock: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopGateway()
            stopSelf()
            return START_NOT_STICKY
        }
        openDevices()
        goForeground()
        if (!started) {
            started = true
            startGateway()
        } else if (intent?.action == ACTION_USB) {
            val json = UsbSdrs.toJson(opened)
            thread(name = "owx-usb") {
                runCatching { python().getModule("openwxsdr_android").callAttr("update_usb", json) }
                    .onFailure { Log.e(TAG, "update_usb", it) }
            }
        }
        return START_STICKY
    }

    private fun openDevices() {
        // Keep connections of devices still attached; open the new ones.
        val attached = UsbSdrs.find(this).map { it.deviceName }.toSet()
        opened.removeAll { o -> (o.connection.fileDescriptor < 0).also { if (it) o.connection.close() } }
        if (opened.isNotEmpty() && attached.size == opened.size) return
        opened.forEach { it.connection.close() }
        opened.clear()
        opened += UsbSdrs.openAll(this)
        Log.i(TAG, "SDRs: " + opened.joinToString { "${it.driver} ${it.serial} fd ${it.connection.fileDescriptor}" })
    }

    private fun python(): Python {
        if (!Python.isStarted()) Python.start(AndroidPlatform(this))
        return Python.getInstance()
    }

    private fun startGateway() {
        val owx = AssetInstaller.install(this)
        val home = File(filesDir, "home").apply { mkdirs() }
        val nativeDir = applicationInfo.nativeLibraryDir
        val json = UsbSdrs.toJson(opened)
        status = "Starting"
        thread(name = "owx-gateway-start") {
            try {
                // libowxcore first through the app's loader, then Python's ctypes finds it.
                System.loadLibrary("owxcore")
                val p = python().getModule("openwxsdr_android")
                    .callAttr("start", owx.absolutePath, home.absolutePath, nativeDir, json)
                port = p.toInt()
                status = "Running"
            } catch (e: Throwable) {
                status = "Failed: ${e.message}"
                Log.e(TAG, "gateway start failed", e)
            }
            updateNotification()
        }
        if (wakeLock == null) {
            wakeLock = getSystemService(PowerManager::class.java)
                .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "OpenWXSDR:gateway").apply { acquire() }
        }
    }

    private fun stopGateway() {
        if (started) {
            runCatching { python().getModule("openwxsdr_android").callAttr("stop") }
        }
        opened.forEach { it.connection.close() }
        opened.clear()
        wakeLock?.let { if (it.isHeld) it.release() }
        wakeLock = null
    }

    override fun onDestroy() {
        stopGateway()
        super.onDestroy()
    }

    private fun notification(): Notification {
        val nm = getSystemService(NotificationManager::class.java)
        if (Build.VERSION.SDK_INT >= 26 && nm.getNotificationChannel(CHANNEL) == null) {
            nm.createNotificationChannel(NotificationChannel(CHANNEL, "Gateway", NotificationManager.IMPORTANCE_LOW))
        }
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val sdrs = if (opened.isEmpty()) "no SDR" else opened.joinToString { "${it.driver} ${it.serial}".trim() }
        return Notification.Builder(this, CHANNEL)
            .setSmallIcon(android.R.drawable.stat_sys_download_done)
            .setContentTitle("OpenWXSDR gateway: $status")
            .setContentText(sdrs)
            .setContentIntent(open)
            .setOngoing(true)
            .build()
    }

    private fun updateNotification() {
        getSystemService(NotificationManager::class.java).notify(NOTIFICATION_ID, notification())
    }

    private fun goForeground() {
        val n = notification()
        if (Build.VERSION.SDK_INT >= 29) {
            // Android 14+: connectedDevice needs a USB device we hold; without
            // one the gateway still runs (web UI, uploads queue) as dataSync.
            val type = if (opened.isNotEmpty()) ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE
                       else ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC
            try {
                startForeground(NOTIFICATION_ID, n, type)
            } catch (e: Exception) {
                Log.w(TAG, "foreground type $type refused, using dataSync", e)
                startForeground(NOTIFICATION_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
            }
        } else {
            startForeground(NOTIFICATION_ID, n)
        }
    }
}
