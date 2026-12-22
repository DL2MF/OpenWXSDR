package de.openwx.sdr

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build
import org.json.JSONArray
import org.json.JSONObject

/**
 * The SDRs on the USB-OTG port: RTL2832U sticks and Airspy R2 / Mini.
 *
 * An app cannot open /dev/bus/usb itself. UsbManager grants permission and
 * hands over a file descriptor; libowxcore wraps it with
 * libusb_wrap_sys_device() (RTL-SDR, native/owxrx/src/android/usb_adopt.c)
 * or airspy_open_fd() (Airspy). The gateway gets {driver, serial, fd} per
 * device and passes the fd to the receiver as owxrx --fd.
 */
object UsbSdrs {
    const val ACTION_PERMISSION = "de.openwx.sdr.USB_PERMISSION"

    private const val REALTEK = 0x0BDA
    private val RTL_PRODUCTS = setOf(0x2832, 0x2838, 0x2835, 0x2836, 0x2837, 0x2814, 0x2821)
    private const val AIRSPY_VENDOR = 0x1D50
    private const val AIRSPY_PRODUCT = 0x60A1

    data class Opened(val driver: String, val serial: String, val name: String, val connection: UsbDeviceConnection)

    fun driverOf(d: UsbDevice): String? = when {
        d.vendorId == REALTEK && d.productId in RTL_PRODUCTS -> "rtlsdr"
        d.vendorId == AIRSPY_VENDOR && d.productId == AIRSPY_PRODUCT -> "airspy"
        else -> null
    }

    fun find(context: Context): List<UsbDevice> {
        val usb = context.getSystemService(UsbManager::class.java) ?: return emptyList()
        return usb.deviceList.values.filter { driverOf(it) != null }.sortedBy { it.deviceName }
    }

    /** Asks for permission for every SDR that does not have it yet. True when all have it. */
    fun requestPermissions(context: Context): Boolean {
        val usb = context.getSystemService(UsbManager::class.java) ?: return true
        var all = true
        for (d in find(context)) {
            if (usb.hasPermission(d)) continue
            all = false
            val intent = Intent(ACTION_PERMISSION).setPackage(context.packageName)
            val flags = if (Build.VERSION.SDK_INT >= 31) PendingIntent.FLAG_MUTABLE else 0
            usb.requestPermission(d, PendingIntent.getBroadcast(context, d.deviceId, intent, flags))
        }
        return all
    }

    /** Opens every permitted SDR. The caller keeps the connections open while the receiver runs. */
    fun openAll(context: Context): List<Opened> {
        val usb = context.getSystemService(UsbManager::class.java) ?: return emptyList()
        val out = mutableListOf<Opened>()
        for (d in find(context)) {
            if (!usb.hasPermission(d)) continue
            val driver = driverOf(d) ?: continue
            val c = usb.openDevice(d) ?: continue
            // RTL-SDR: the EEPROM serial (rtl_eeprom -s) as config.yaml names it;
            // Airspy: owxrx --list prints 0x + 16 hex digits.
            var serial = (c.serial ?: runCatching { d.serialNumber }.getOrNull() ?: "").trim()
            if (driver == "airspy" && serial.isNotEmpty() && !serial.startsWith("0x")) {
                serial = "0x" + serial.removePrefix("AIRSPY SN:").trim().uppercase()
            }
            val name = listOfNotNull(d.manufacturerName, d.productName).joinToString(" ").ifBlank { driver }
            out += Opened(driver, serial, name, c)
        }
        return out
    }

    fun toJson(devices: List<Opened>): String = JSONArray().apply {
        devices.forEach {
            put(JSONObject().put("driver", it.driver).put("serial", it.serial).put("name", it.name)
                .put("fd", it.connection.fileDescriptor))
        }
    }.toString()
}
