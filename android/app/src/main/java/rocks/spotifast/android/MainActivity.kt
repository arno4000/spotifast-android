package rocks.spotifast.android

import android.Manifest
import android.app.NativeActivity
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Bundle
import android.util.Log
import android.view.WindowInsets
import android.window.OnBackInvokedDispatcher

/**
 * Hosts the Rust UI (libspotifast.so, named in the manifest's android.app.lib_name).
 *
 * The Soloist support (audio sink, resolver, file layout) is brought up before the native
 * thread exists, so the Rust side can spawn soloist right away and find everything in place.
 */
class MainActivity : NativeActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        // NativeActivity dlopens the library itself; this registers it for the native methods below.
        System.loadLibrary("spotifast")
        SoloistHost.ensureStarted(this)
        nativeInitMedia()
        super.onCreate(savedInstanceState)
        if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            // Without it the foreground service still runs, its notification is just hidden.
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 0)
        }
        // Android 15+ draws edge to edge: the bars, the cutout and the keyboard become
        // the Rust UI's safe area. Light icons: the app is dark.
        window.decorView.setOnApplyWindowInsetsListener { view, insets ->
            val i = insets.getInsets(
                WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout() or WindowInsets.Type.ime()
            )
            nativeInsets(i.left, i.top, i.right, i.bottom)
            view.onApplyWindowInsets(insets)
        }
        window.insetsController?.setSystemBarsAppearance(
            0,
            android.view.WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS or
                android.view.WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS
        )
        addContentView(ImeView(this), android.view.ViewGroup.LayoutParams(1, 1))
        // Back closes or goes back inside the UI; with nothing left it only hides the task,
        // so playback goes on.
        onBackInvokedDispatcher.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT) {
            if (!nativeBack()) moveTaskToBack(true)
        }
        try {
            startForegroundService(Intent(this, PlaybackService::class.java))
        } catch (e: Exception) {
            Log.w("Spotifast", "cannot start playback service: $e")
        }
    }

    /** Called by the Rust side (`src/android/now_playing.rs`) when what plays changes. */
    @Suppress("unused")
    fun updateNowPlaying(
        title: String, artist: String, album: String, art: String,
        durationMs: Long, positionMs: Long, state: Int, canNext: Boolean, canPrevious: Boolean,
    ) = PlaybackService.update(this, title, artist, album, art, durationMs, positionMs, state, canNext, canPrevious)

    private external fun nativeInitMedia()

    private external fun nativeInsets(left: Int, top: Int, right: Int, bottom: Int)

    private external fun nativeBack(): Boolean
}
