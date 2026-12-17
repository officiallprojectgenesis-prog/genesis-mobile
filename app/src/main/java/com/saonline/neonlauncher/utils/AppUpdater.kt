package com.saonline.neonlauncher.utils

import android.content.Intent
import android.net.Uri
import android.os.Build
import android.provider.Settings
import android.util.Log
import android.view.Gravity
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.FileProvider
import androidx.lifecycle.lifecycleScope
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.saonline.neonlauncher.BuildConfig
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL

object AppUpdater {
    private const val TAG = "AppUpdater"
    private const val VERSION_URL =
        "https://github.com/officiallprojectgenesis-prog/genesis-mobile/releases/latest/download/version.json"
    private const val DEFAULT_APK_URL =
        "https://github.com/officiallprojectgenesis-prog/genesis-mobile/releases/latest/download/Project-Genesis-Mobile.apk"

    private var checkedThisSession = false
    private var pendingInstallApk: File? = null

    private data class ReleaseInfo(
        val versionCode: Int,
        val versionName: String,
        val apkUrl: String
    )

    fun checkForUpdates(activity: AppCompatActivity) {
        if (checkedThisSession) return
        checkedThisSession = true
        activity.lifecycleScope.launch {
            val release = withContext(Dispatchers.IO) { fetchLatestRelease() } ?: return@launch
            if (release.versionCode <= BuildConfig.VERSION_CODE) return@launch
            if (activity.isFinishing || activity.isDestroyed) return@launch
            promptUpdate(activity, release)
        }
    }

    fun resumePendingInstall(activity: AppCompatActivity) {
        val apk = pendingInstallApk ?: return
        if (!apk.exists()) {
            pendingInstallApk = null
            return
        }
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O || activity.packageManager.canRequestPackageInstalls()) {
            pendingInstallApk = null
            launchPackageInstaller(activity, apk)
        }
    }

    private fun fetchLatestRelease(): ReleaseInfo? {
        return try {
            val conn = (URL(VERSION_URL).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = true
                connectTimeout = 8_000
                readTimeout = 8_000
                setRequestProperty("Accept", "application/json")
                setRequestProperty("User-Agent", "ProjectGenesisMobile/${BuildConfig.VERSION_NAME}")
            }
            conn.useDisconnect {
                if (conn.responseCode !in 200..299) return null
                val body = conn.inputStream.bufferedReader().use { it.readText() }
                val json = JSONObject(body)
                val code = json.optInt("versionCode", 0)
                val name = json.optString("versionName", "")
                val url = json.optString("apkUrl", DEFAULT_APK_URL).ifBlank { DEFAULT_APK_URL }
                if (code <= 0 || name.isBlank()) null else ReleaseInfo(code, name, url)
            }
        } catch (e: Exception) {
            Log.d(TAG, "Update check skipped: ${e.message}")
            null
        }
    }

    private fun promptUpdate(activity: AppCompatActivity, release: ReleaseInfo) {
        MaterialAlertDialogBuilder(activity)
            .setTitle("განახლება ხელმისაწვდომია (${release.versionName})")
            .setMessage(
                "Project Genesis Mobile-ის ახალი ვერსია გამოვიდა (მიმდინარე: ${BuildConfig.VERSION_NAME}).\n\n" +
                    "განახლება დაინსტალირდება არსებულ აპლიკაციაზე და თამაშის ფაილები არ წაიშლება."
            )
            .setPositiveButton("განახლება") { _, _ -> downloadAndInstall(activity, release) }
            .setNegativeButton("მოგვიანებით", null)
            .show()
    }

    private fun downloadAndInstall(activity: AppCompatActivity, release: ReleaseInfo) {
        val density = activity.resources.displayMetrics.density
        val pad = (20 * density).toInt()
        val container = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }
        val statusText = TextView(activity).apply {
            text = "იტვირთება განახლება... 0%"
            textSize = 14f
        }
        val progressBar = ProgressBar(activity, null, android.R.attr.progressBarStyleHorizontal).apply {
            isIndeterminate = false
            max = 100
            progress = 0
            val lp = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = (12 * density).toInt() }
            layoutParams = lp
        }
        container.addView(statusText)
        container.addView(progressBar)

        val dialog: AlertDialog = MaterialAlertDialogBuilder(activity)
            .setTitle("აპლიკაციის განახლება")
            .setView(container)
            .setCancelable(false)
            .create()
        dialog.show()

        activity.lifecycleScope.launch {
            val apkFile = withContext(Dispatchers.IO) {
                downloadApk(activity, release.apkUrl) { pct ->
                    activity.runOnUiThread {
                        if (pct in 0..100) {
                            progressBar.isIndeterminate = false
                            progressBar.progress = pct
                            statusText.text = "იტვირთება განახლება... $pct%"
                        } else {
                            progressBar.isIndeterminate = true
                            statusText.text = "იტვირთება განახლება..."
                        }
                    }
                }
            }
            if (dialog.isShowing) dialog.dismiss()
            if (apkFile == null) {
                Toast.makeText(activity, "განახლების გადმოწერა ვერ მოხერხდა.", Toast.LENGTH_LONG).show()
                return@launch
            }
            installApk(activity, apkFile)
        }
    }

    private fun downloadApk(
        activity: AppCompatActivity,
        apkUrl: String,
        onProgress: (Int) -> Unit
    ): File? {
        return try {
            val dir = File(activity.cacheDir, "updates").apply { mkdirs() }
            val outFile = File(dir, "Project-Genesis-Mobile.apk")
            val tmpFile = File(dir, "Project-Genesis-Mobile.apk.part")
            val conn = (URL(apkUrl).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = true
                connectTimeout = 15_000
                readTimeout = 30_000
                setRequestProperty("User-Agent", "ProjectGenesisMobile/${BuildConfig.VERSION_NAME}")
            }
            conn.useDisconnect {
                if (conn.responseCode !in 200..299) return null
                val total = conn.contentLengthLong
                var downloaded = 0L
                var lastPct = -1
                conn.inputStream.use { input ->
                    FileOutputStream(tmpFile).use { output ->
                        val buf = ByteArray(16 * 1024)
                        while (true) {
                            val read = input.read(buf)
                            if (read <= 0) break
                            output.write(buf, 0, read)
                            downloaded += read
                            val pct = if (total > 0) ((downloaded * 100) / total).toInt() else -1
                            if (pct != lastPct) {
                                lastPct = pct
                                onProgress(pct)
                            }
                        }
                    }
                }
                if (outFile.exists()) outFile.delete()
                if (!tmpFile.renameTo(outFile)) return null
                outFile
            }
        } catch (e: Exception) {
            Log.e(TAG, "APK download failed", e)
            null
        }
    }

    private fun installApk(activity: AppCompatActivity, apkFile: File) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && !activity.packageManager.canRequestPackageInstalls()) {
            pendingInstallApk = apkFile
            Toast.makeText(
                activity,
                "გთხოვთ ჩართოთ აპლიკაციების ინსტალაციის უფლება Project Genesis-ისთვის.",
                Toast.LENGTH_LONG
            ).show()
            val permIntent = Intent(
                Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                Uri.parse("package:${BuildConfig.APPLICATION_ID}")
            )
            activity.startActivity(permIntent)
            return
        }
        launchPackageInstaller(activity, apkFile)
    }

    private fun launchPackageInstaller(activity: AppCompatActivity, apkFile: File) {
        val uri = FileProvider.getUriForFile(
            activity,
            "${BuildConfig.APPLICATION_ID}.fileprovider",
            apkFile
        )
        val installIntent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, "application/vnd.android.package-archive")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        activity.startActivity(installIntent)
    }

    private inline fun <T> HttpURLConnection.useDisconnect(block: () -> T): T =
        try {
            block()
        } finally {
            disconnect()
        }
}
