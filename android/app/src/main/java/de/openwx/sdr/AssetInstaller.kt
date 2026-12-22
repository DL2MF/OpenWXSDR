package de.openwx.sdr

import android.content.Context
import android.content.res.AssetManager
import java.io.File

/**
 * Unpacks the shared OpenWXSDR files (assets/owx: src/, templates/, static/,
 * assets/, openwxsdr.py, config.yaml.example) to filesDir/owx once per app
 * version, so the gateway runs from real files like on the Pi.
 */
object AssetInstaller {
    fun install(context: Context): File {
        val target = File(context.filesDir, "owx")
        val stamp = File(target, ".installed")
        val info = context.packageManager.getPackageInfo(context.packageName, 0)
        val version = "${info.lastUpdateTime}"
        if (stamp.isFile && stamp.readText() == version) return target
        target.deleteRecursively()
        copy(context.assets, "owx", target)
        stamp.writeText(version)
        return target
    }

    private fun copy(assets: AssetManager, path: String, to: File) {
        val children = assets.list(path) ?: emptyArray()
        if (children.isEmpty()) {
            to.parentFile?.mkdirs()
            assets.open(path).use { input -> to.outputStream().use { input.copyTo(it) } }
            return
        }
        to.mkdirs()
        for (c in children) copy(assets, "$path/$c", File(to, c))
    }
}
