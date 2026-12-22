package de.openwx.sdr

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.Color
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.webkit.WebChromeClient
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat

/**
 * The app window: the gateway's own web UI (the same pages as on the Pi) in
 * a WebView. USB permission is asked here; the gateway itself runs in
 * GatewayService and keeps running when the window is closed.
 */
class MainActivity : Activity() {

    companion object {
        /** The web UI header (.navbar background in templates/index.html). */
        private val HEADER_COLOR = Color.parseColor("#222222")
    }

    private lateinit var web: WebView
    private val handler = Handler(Looper.getMainLooper())
    private var loaded = false

    private val usbReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            // Permission answered, or an SDR plugged in / out: the service re-opens.
            if (intent.action == UsbManager.ACTION_USB_DEVICE_ATTACHED) UsbSdrs.requestPermissions(this@MainActivity)
            GatewayService.start(this@MainActivity, GatewayService.ACTION_USB)
        }
    }

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        web = WebView(this)
        web.settings.javaScriptEnabled = true
        web.settings.domStorageEnabled = true
        web.settings.useWideViewPort = true
        web.settings.loadWithOverviewMode = true
        // JavaScript alert() / confirm() / prompt() (Reset statistics, service
        // restart, config editor): without a WebChromeClient the WebView drops
        // them and confirm() returns false.
        web.webChromeClient = WebChromeClient()
        web.webViewClient = object : WebViewClient() {
            override fun onReceivedError(view: WebView, request: WebResourceRequest, error: WebResourceError) {
                if (request.isForMainFrame) {
                    loaded = false
                    showWaiting()
                    handler.postDelayed({ tryLoad() }, 2000)
                }
            }

            override fun onPageFinished(view: WebView, url: String) {
                if (url.startsWith("http")) loaded = true
            }
        }
        setContentView(darkSystemBars(web))
        showWaiting()

        val filter = IntentFilter(UsbSdrs.ACTION_PERMISSION).apply {
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(usbReceiver, filter, RECEIVER_EXPORTED)
        else registerReceiver(usbReceiver, filter)

        if (Build.VERSION.SDK_INT >= 33) requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 1)
        UsbSdrs.requestPermissions(this)
        GatewayService.start(this)
        handler.postDelayed({ tryLoad() }, 3000)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        if (intent.action == UsbManager.ACTION_USB_DEVICE_ATTACHED) {
            UsbSdrs.requestPermissions(this)
            GatewayService.start(this, GatewayService.ACTION_USB)
        }
    }

    /**
     * Status and navigation bar in the web UI header's colour (#222222,
     * templates/index.html .navbar) with light icons. Android 15 draws the
     * app edge-to-edge (targetSdk 35): the WebView then sits inside the
     * system-bar insets on a dark root; Android 9-14 colour the bars.
     */
    @Suppress("DEPRECATION")
    private fun darkSystemBars(content: android.view.View): android.view.View {
        val root = FrameLayout(this)
        root.setBackgroundColor(HEADER_COLOR)
        root.addView(content, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        window.decorView.setBackgroundColor(HEADER_COLOR)
        if (Build.VERSION.SDK_INT < 35) {
            window.statusBarColor = HEADER_COLOR
            window.navigationBarColor = HEADER_COLOR
        }
        WindowCompat.getInsetsController(window, window.decorView).apply {
            isAppearanceLightStatusBars = false
            isAppearanceLightNavigationBars = false
        }
        ViewCompat.setOnApplyWindowInsetsListener(root) { v, insets ->
            val bars = insets.getInsets(WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout())
            v.setPadding(bars.left, bars.top, bars.right, bars.bottom)
            WindowInsetsCompat.CONSUMED
        }
        return root
    }

    private fun tryLoad() {
        if (loaded) return
        val s = GatewayService.status
        if (s.startsWith("Failed")) {
            showWaiting()
            return
        }
        web.loadUrl("http://127.0.0.1:${GatewayService.port}/")
    }

    private fun showWaiting() {
        val html = """<html><body style="font-family:sans-serif;background:#10161e;color:#dde;padding:2em">
            <h2>OpenWXSDR</h2><p>Gateway: ${GatewayService.status}</p>
            <p>The web UI opens as soon as the gateway is up.</p></body></html>"""
        web.loadDataWithBaseURL(null, html, "text/html", "utf-8", null)
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        if (web.canGoBack()) web.goBack() else super.onBackPressed()
    }

    override fun onDestroy() {
        unregisterReceiver(usbReceiver)
        handler.removeCallbacksAndMessages(null)
        web.destroy()
        super.onDestroy()
    }
}
