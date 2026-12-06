package rocks.spotifast.android

import android.net.LocalServerSocket
import android.net.LocalSocket
import android.util.Log
import java.io.ByteArrayOutputStream
import java.net.Inet6Address
import java.net.InetAddress
import java.util.concurrent.Executors
import kotlin.concurrent.thread

/**
 * Answers DNS lookups for soloist. glibc has no usable resolver configuration on Android, so
 * the compat shim forwards getaddrinfo() here: one hostname per connection ("name\n"), reply
 * is one address per line. Going through InetAddress keeps Private DNS, VPNs and network
 * switches working.
 */
class ResolverServer(private val socketName: String) {
    private var server: LocalServerSocket? = null
    private val pool = Executors.newFixedThreadPool(4) { r -> Thread(r, "resolver").apply { isDaemon = true } }
    @Volatile private var closed = false

    fun start() {
        val srv = LocalServerSocket(socketName)
        server = srv
        thread(name = "resolver-accept", isDaemon = true) {
            while (!closed) {
                val sock = try { srv.accept() } catch (e: Exception) { break }
                if (!SoloistHost.acceptPeer(sock)) continue
                try {
                    pool.execute { serve(sock) }
                } catch (e: Exception) { // pool shut down
                    try { sock.close() } catch (_: Exception) {}
                }
            }
        }
    }

    fun stop() {
        closed = true
        try { server?.close() } catch (_: Exception) {}
        pool.shutdownNow()
    }

    private fun serve(sock: LocalSocket) {
        try {
            sock.soTimeout = 15_000
            val host = readLine(sock)
            val reply = StringBuilder()
            if (host.isNotEmpty()) {
                try {
                    // IPv4 first: plenty of Wi-Fi networks advertise broken IPv6
                    for (a in InetAddress.getAllByName(host).sortedBy { it is Inet6Address }.take(MAX_ADDRS)) {
                        reply.append(a.hostAddress?.substringBefore('%')).append('\n')
                    }
                } catch (e: Exception) {
                    Log.w(TAG, "lookup failed for $host: $e")
                }
            }
            sock.outputStream.write(reply.toString().toByteArray())
            sock.outputStream.flush()
        } catch (_: Exception) {
        } finally {
            try { sock.close() } catch (_: Exception) {}
        }
    }

    /** First line of the request, at most [MAX_HOST] bytes; empty if it is longer or malformed. */
    private fun readLine(sock: LocalSocket): String {
        val buf = ByteArrayOutputStream()
        val inp = sock.inputStream
        while (buf.size() <= MAX_HOST) {
            val b = inp.read()
            if (b < 0) return ""
            if (b == '\n'.code) return buf.toString(Charsets.US_ASCII.name()).trim()
            buf.write(b)
        }
        return ""
    }

    private companion object {
        const val TAG = "SoloResolver"
        const val MAX_HOST = 255
        const val MAX_ADDRS = 32
    }
}
