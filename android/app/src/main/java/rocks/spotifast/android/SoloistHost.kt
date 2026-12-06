package rocks.spotifast.android

import android.content.Context
import android.net.wifi.WifiManager
import android.net.LocalSocket
import android.os.Process
import android.system.Os
import android.util.Base64
import android.util.Log
import java.io.File
import java.security.KeyStore
import java.security.cert.X509Certificate

/**
 * Everything soloist (a glibc program, run by the Rust side as a child process) needs from
 * the Android side of the app. Idempotent; call it before the native thread starts.
 *
 * Layout, relative to Context.getFilesDir():
 *   rt/            symlinks soname -> lib*.so in the native library directory; pass as
 *                  `ld.so --library-path`, and rt/libsolcompat.so as `--preload`
 *   cacert.pem     Android's trusted roots, as PEM (mapped over /etc/ssl/certs/ca-certificates.crt)
 *   tmp/           stands in for /tmp
 *   soloist/       soloist's data directory (-D), owned by the Rust side
 * Abstract sockets served here: [AUDIO_SOCKET], [RESOLVER_SOCKET].
 */
object SoloistHost {
    const val AUDIO_SOCKET = "spotifast.soloist.audio"
    const val RESOLVER_SOCKET = "spotifast.soloist.resolver"

    private const val TAG = "SoloistHost"
    private const val CA_MAX_AGE_MS = 7L * 24 * 3600 * 1000

    // glibc finds its libraries by soname; Android only extracts files named lib*.so.
    private val links = mapOf(
        "libc.so.6" to "libglibc_c.so",
        "libm.so.6" to "libglibc_m.so",
        "libpthread.so.0" to "libglibc_pthread.so",
        "libdl.so.2" to "libglibc_dl.so",
        "librt.so.1" to "libglibc_rt.so",
        "libgcc_s.so.1" to "libglibc_gcc_s.so",
        "libatomic.so.1" to "libglibc_atomic.so",
        "ld-linux-aarch64.so.1" to "libglibc_ld.so",
        "libpulse.so.0" to "libsolpulse.so",
        "libsolcompat.so" to "libsolcompat.so",
    )

    private var started = false
    private var sink: AudioSink? = null
    private var resolver: ResolverServer? = null

    @Synchronized
    fun ensureStarted(ctx: Context) {
        if (started) return
        val app = ctx.applicationContext
        try {
            prepareFiles(app)
            sink = AudioSink(AUDIO_SOCKET).also { it.start() }
            resolver = ResolverServer(RESOLVER_SOCKET).also { it.start() }
            // Spotify apps find Soloist over mDNS, and many phones drop the multicast queries
            // before they reach an app that holds no multicast lock: Soloist never answers and
            // never appears in Spotify's device list.
            (app.getSystemService(Context.WIFI_SERVICE) as WifiManager)
                .createMulticastLock("spotifast-soloist")
                .apply { setReferenceCounted(false); acquire() }
            started = true
        } catch (e: Exception) {
            // Without it only soloist is lost, not the UI.
            Log.e(TAG, "cannot start soloist support", e)
            sink?.stop(); sink = null
            resolver?.stop(); resolver = null
        }
    }

    private fun prepareFiles(ctx: Context) {
        File(ctx.filesDir, "tmp").mkdirs()
        File(ctx.filesDir, "soloist").mkdirs()
        val native = ctx.applicationInfo.nativeLibraryDir
        val rt = File(ctx.filesDir, "rt").apply { mkdirs() }
        // Updated in place, never wiped: a running soloist may still resolve libraries here.
        for ((soname, file) in links) {
            val link = File(rt, soname)
            val target = "$native/$file"
            val current = try { Os.readlink(link.path) } catch (e: Exception) { null }
            if (current == target) continue
            link.delete()
            Os.symlink(target, link.path)
        }
        writeCaBundle(File(ctx.filesDir, "cacert.pem"))
    }

    /** soloist's HTTP stack wants a PEM bundle; export Android's trusted roots into one. */
    private fun writeCaBundle(out: File) {
        if (out.length() > 0 && System.currentTimeMillis() - out.lastModified() < CA_MAX_AGE_MS) return
        val ks = KeyStore.getInstance("AndroidCAStore").apply { load(null) }
        val sb = StringBuilder()
        for (alias in ks.aliases()) {
            val cert = ks.getCertificate(alias) as? X509Certificate ?: continue
            sb.append("-----BEGIN CERTIFICATE-----\n")
            sb.append(Base64.encodeToString(cert.encoded, Base64.DEFAULT)) // wraps at 76 columns
            sb.append("-----END CERTIFICATE-----\n")
        }
        if (sb.isEmpty()) return
        val tmp = File(out.path + ".tmp")
        tmp.writeText(sb.toString())
        if (!tmp.renameTo(out)) tmp.delete()
    }

    /**
     * Abstract sockets are visible to every app on the device; only accept our own uid.
     * Returns false (and closes the socket) for anyone else.
     */
    fun acceptPeer(sock: LocalSocket): Boolean {
        val ok = try { sock.peerCredentials.uid == Process.myUid() } catch (e: Exception) { false }
        if (!ok) try { sock.close() } catch (_: Exception) {}
        return ok
    }
}
