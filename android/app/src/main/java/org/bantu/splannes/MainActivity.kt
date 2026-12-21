package org.bantu.splannes

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.provider.OpenableColumns
import android.util.Log
import android.webkit.JavascriptInterface
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebSettings
import android.webkit.WebChromeClient
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.TextView
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.Executors

/**
 * SplannesAI on Android: starts the Bantu engine (libbantu.so, shipped as a native library so it
 * can run), waits for it to answer, and shows the SplannesAI web interface in a WebView.
 * Models are picked with the system file picker and copied into the app's storage.
 */
class MainActivity : Activity() {
    companion object {
        const val TAG = "SplannesAI"
        const val PORT = 17878
        const val PICK_MODEL = 4711
    }

    private lateinit var webView: WebView
    private lateinit var status: TextView
    private val ui = Handler(Looper.getMainLooper())
    private val io = Executors.newSingleThreadExecutor()
    private var engine: Process? = null
    private val dir: File by lazy { filesDir }

    inner class Bridge {
        /** called by the page's Browse button */
        @JavascriptInterface
        fun pickModel() { ui.post { startPicker() } }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        status = TextView(this).apply { textSize = 14f; setPadding(40, 120, 40, 40); setTextIsSelectable(true) }
        setContentView(status)
        status.text = "Preparing SplannesAI…"
        io.execute {
            try {
                installAssets()
                startEngine()
                val token = waitForToken()
                waitForServer(token)
                ui.post { showWeb(token) }
            } catch (e: Exception) {
                Log.e(TAG, "start failed", e)
                val report = "SplannesAI could not start.\n\n${e.message}\n\n--- engine log (last lines) ---\n${tailOf(File(dir, "server.log"))}"
                ui.post { status.text = report }
            }
        }
    }

    private var pageToken: String = ""
    private var retries = 0

    private fun showWeb(token: String) {
        pageToken = token
        webView = WebView(this)
        webView.settings.javaScriptEnabled = true
        webView.settings.domStorageEnabled = true
        webView.settings.cacheMode = WebSettings.LOAD_NO_CACHE
        webView.webViewClient = object : WebViewClient() {
            override fun onReceivedError(view: WebView, request: WebResourceRequest, error: WebResourceError) {
                // The engine can take a moment to start answering; try again a few times before giving up.
                if (request.isForMainFrame && retries < 15) {
                    retries++
                    ui.postDelayed({ view.loadUrl(pageUrl()) }, 1000)
                }
            }
        }
        webView.webChromeClient = WebChromeClient()
        webView.addJavascriptInterface(Bridge(), "Android")
        setContentView(webView)
        webView.loadUrl(pageUrl())
    }

    private fun pageUrl(): String = "http://127.0.0.1:$PORT/#t=$pageToken"

    /** The token file appears before the server listens: wait until the server really answers. */
    private var lastPingError = "no attempt made"

    private fun waitForServer(token: String) {
        val until = System.currentTimeMillis() + 60_000
        while (System.currentTimeMillis() < until) {
            try {
                val c = URL("http://127.0.0.1:$PORT/api/ping").openConnection() as HttpURLConnection
                c.connectTimeout = 1500
                c.readTimeout = 3000
                c.setRequestProperty("X-Splannes-Token", token)
                val code = c.responseCode
                c.disconnect()
                if (code == 200) return
                lastPingError = "HTTP $code"
            } catch (e: Exception) {
                lastPingError = "${e.javaClass.simpleName}: ${e.message}"
            }
            Thread.sleep(300)
        }
        throw IllegalStateException("the engine is running but does not answer on port $PORT.\nLast error: $lastPingError")
    }

    /** Copies gui/, btext/, btorch/, numba/ from the app's assets into storage (once per app version). */
    private fun installAssets() {
        val marker = File(dir, "assets-version")
        val want = packageManager.getPackageInfo(packageName, 0).versionName ?: "0"
        if (marker.exists() && marker.readText() == want) return
        copyTree("bantu", dir)
        marker.writeText(want)
    }

    private fun copyTree(assetPath: String, dest: File) {
        val kids = assets.list(assetPath) ?: emptyArray()
        if (kids.isEmpty()) {
            dest.parentFile?.mkdirs()
            assets.open(assetPath).use { input -> FileOutputStream(dest).use { input.copyTo(it) } }
            return
        }
        dest.mkdirs()
        for (k in kids) copyTree("$assetPath/$k", File(dest, k))
    }

    private fun startEngine() {
        val binary = File(applicationInfo.nativeLibraryDir, "libbantu.so")
        if (!binary.exists()) throw IllegalStateException("the engine is missing from this app (libbantu.so)")
        File(dir, "data").mkdirs()
        File(dir, "data/token.txt").delete()
        val pb = ProcessBuilder(binary.path, "run", "gui/server.b", "--quiet")
        pb.directory(dir)
        pb.environment()["SPLANNES_PORT"] = PORT.toString()
        pb.environment()["BANTU_BIND_HOST"] = "127.0.0.1"
        pb.environment()["BTEXT_THREADS"] = "0"
        pb.environment()["HOME"] = dir.path
        pb.redirectErrorStream(true)
        pb.redirectOutput(File(dir, "server.log"))
        engine = pb.start()
    }

    private fun waitForToken(): String {
        val f = File(dir, "data/token.txt")
        val until = System.currentTimeMillis() + 90_000
        while (System.currentTimeMillis() < until) {
            if (f.exists() && f.length() > 0) return f.readText().trim()
            if (engine?.isAlive == false) throw IllegalStateException("the engine stopped (see server.log)")
            Thread.sleep(250)
        }
        throw IllegalStateException("the engine did not start in time (see server.log)")
    }

    private fun startPicker() {
        val i = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }
        startActivityForResult(i, PICK_MODEL)
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != PICK_MODEL || resultCode != RESULT_OK) return
        val uri: Uri = data?.data ?: return
        io.execute {
            try {
                val name = displayName(uri)
                val expected = sizeOf(uri)
                val models = File(dir, "models").apply { mkdirs() }
                val out = File(models, name)
                contentResolver.openInputStream(uri)!!.use { input -> FileOutputStream(out).use { input.copyTo(it, 1 shl 20) } }
                // verify the copy: the same size as the original, and a GGUF file
                val header = ByteArray(4)
                out.inputStream().use { it.read(header) }
                val isGguf = String(header, Charsets.US_ASCII) == "GGUF"
                if (expected > 0 && out.length() != expected) {
                    throw IllegalStateException("the copy is ${out.length()} bytes but the original is $expected bytes")
                }
                if (!isGguf) throw IllegalStateException("this is not a GGUF model file")
                val js = "if (window.onAndroidModel) window.onAndroidModel(${jsString(out.path)});"
                ui.post { webView.evaluateJavascript(js, null) }
            } catch (e: Exception) {
                Log.e(TAG, "copy failed", e)
                ui.post { webView.evaluateJavascript("alert(${jsString("Could not copy that file: " + e.message)});", null) }
            }
        }
    }

    private fun sizeOf(uri: Uri): Long {
        contentResolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)?.use { c ->
            if (c.moveToFirst() && !c.isNull(0)) return c.getLong(0)
        }
        return -1
    }

    private fun displayName(uri: Uri): String {
        contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) return c.getString(0).replace(Regex("[\\\\/:*?\"<>|]"), "_")
        }
        return "model-${System.currentTimeMillis()}.gguf"
    }

    private fun tailOf(f: File, lines: Int = 40): String {
        if (!f.exists()) return "(no log was written: the engine did not start)"
        val all = f.readLines()
        return if (all.isEmpty()) "(the log is empty)" else all.takeLast(lines).joinToString("\n")
    }

    private fun jsString(s: String): String = "\"" + s.replace("\\", "\\\\").replace("\"", "\\\"") + "\""

    override fun onDestroy() {
        engine?.destroy()
        super.onDestroy()
    }
}
