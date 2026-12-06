package rocks.spotifast.android

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.net.LocalServerSocket
import android.net.LocalSocket
import android.util.Log
import java.io.DataInputStream
import java.io.EOFException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.concurrent.thread
import kotlin.math.pow

/**
 * Receives the PCM that soloist hands to its (shimmed) PulseAudio backend and plays it with
 * AudioTrack. The wire protocol is documented in android/soloist/shim/pulse_shim.c.
 *
 * Volume: soloist's Connect volume arrives as a PulseAudio sink-input volume, which is cubic
 * in amplitude. It is applied to the AudioTrack, on top of Android's own media volume.
 */
class AudioSink(private val socketName: String) {
    private var server: LocalServerSocket? = null
    @Volatile private var closed = false

    fun start() {
        val srv = LocalServerSocket(socketName)
        server = srv
        thread(name = "audio-accept", isDaemon = true) {
            while (!closed) {
                val sock = try { srv.accept() } catch (e: Exception) { break }
                if (!SoloistHost.acceptPeer(sock)) continue
                thread(name = "audio-stream", isDaemon = true) {
                    try {
                        Stream(sock).run()
                    } catch (e: EOFException) { // soloist went away
                    } catch (e: Exception) {
                        Log.w(TAG, "stream ended: $e")
                    } finally {
                        try { sock.close() } catch (_: Exception) {}
                    }
                }
            }
        }
    }

    fun stop() {
        closed = true
        try { server?.close() } catch (_: Exception) {}
    }

    /** One soloist connection = one AudioTrack. */
    private class Stream(sock: LocalSocket) {
        private val inp = DataInputStream(sock.inputStream.buffered(65536))
        private val out = sock.outputStream
        private var track: AudioTrack? = null
        private var paFormat = 3
        private var corked = false
        private var acked = 0L
        private val pending = ArrayDeque<ByteArray>()
        private val ackBuf = ByteBuffer.allocate(9).order(ByteOrder.LITTLE_ENDIAN)

        fun run() {
            try {
                while (true) {
                    val type = inp.read()
                    if (type < 0) break
                    val len = Integer.reverseBytes(inp.readInt())
                    if (len < 0 || len > MAX_PAYLOAD) throw IllegalStateException("bad message length $len")
                    val payload = ByteArray(len)
                    inp.readFully(payload)
                    when (type) {
                        1 -> open(payload)
                        2 -> if (corked) pending.addLast(payload) else play(payload)
                        3 -> if (payload.isNotEmpty()) cork(payload[0].toInt() != 0)
                        4 -> flush()
                        5 -> if (payload.size >= 4) volume(payload)
                    }
                }
            } finally {
                track?.let { runCatching { it.pause(); it.flush(); it.release() } }
                track = null
            }
        }

        private fun open(p: ByteArray) {
            if (track != null || p.size < 6) throw IllegalStateException("bad format message")
            val bb = ByteBuffer.wrap(p).order(ByteOrder.LITTLE_ENDIAN)
            val rate = bb.int
            val channels = bb.get().toInt()
            paFormat = bb.get().toInt()
            // pa_sample_format_t: 0 U8, 3 S16LE, 5 FLOAT32LE, 7 S32LE, 9 S24LE, 11 S24_32LE
            val (encoding, bytes) = when (paFormat) {
                0 -> AudioFormat.ENCODING_PCM_8BIT to 1
                3 -> AudioFormat.ENCODING_PCM_16BIT to 2
                5 -> AudioFormat.ENCODING_PCM_FLOAT to 4
                7, 11 -> AudioFormat.ENCODING_PCM_32BIT to 4
                9 -> AudioFormat.ENCODING_PCM_24BIT_PACKED to 3
                else -> throw IllegalStateException("unsupported sample format $paFormat")
            }
            if (channels !in 1..2 || rate !in 8000..384000) throw IllegalStateException("unsupported $rate Hz x $channels")
            val mask = if (channels == 1) AudioFormat.CHANNEL_OUT_MONO else AudioFormat.CHANNEL_OUT_STEREO
            val bytesPerFrame = channels * bytes
            val min = AudioTrack.getMinBufferSize(rate, mask, encoding)
            val want = rate * bytesPerFrame * 150 / 1000
            track = AudioTrack.Builder()
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build()
                )
                .setAudioFormat(AudioFormat.Builder().setSampleRate(rate).setEncoding(encoding).setChannelMask(mask).build())
                .setBufferSizeInBytes(maxOf(min, want) / bytesPerFrame * bytesPerFrame)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .build()
            Log.i(TAG, "stream opened: $rate Hz, $channels ch, pa format $paFormat")
        }

        private fun volume(p: ByteArray) {
            val v = ByteBuffer.wrap(p).order(ByteOrder.LITTLE_ENDIAN).int.toLong() and 0xffffffffL
            val linear = (v / 65536.0).coerceIn(0.0, 1.0).pow(3).toFloat()
            track?.setVolume(linear)
        }

        private fun play(data: ByteArray) {
            val t = track
            if (t == null) { // data before a format: discard, but keep the sender's credit flowing
                ack(data.size)
                return
            }
            if (t.playState != AudioTrack.PLAYSTATE_PLAYING) t.play()
            if (paFormat == 11) {
                // S24_32LE keeps the sample in the low 24 bits; AudioTrack wants it left-justified
                val b = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
                var i = 0
                while (i + 4 <= data.size) { b.putInt(i, b.getInt(i) shl 8); i += 4 }
            }
            // The ByteBuffer overload is the only one that accepts every encoding (float included).
            val buf = ByteBuffer.wrap(data)
            var stalls = 0
            while (buf.hasRemaining()) {
                val n = t.write(buf, buf.remaining(), AudioTrack.WRITE_BLOCKING)
                if (n < 0) throw IllegalStateException("AudioTrack.write failed: $n")
                if (n == 0 && ++stalls > 200) throw IllegalStateException("AudioTrack accepts no data")
                if (n == 0) Thread.sleep(5) else stalls = 0
            }
            ack(data.size)
        }

        private fun ack(n: Int) {
            acked += n
            ackBuf.clear()
            ackBuf.put(1).putLong(acked)
            out.write(ackBuf.array())
            out.flush()
        }

        private fun cork(c: Boolean) {
            corked = c
            val t = track ?: return
            if (c) {
                if (t.playState == AudioTrack.PLAYSTATE_PLAYING) t.pause()
            } else {
                t.play()
                while (pending.isNotEmpty()) play(pending.removeFirst())
            }
        }

        private fun flush() {
            var dropped = 0
            while (pending.isNotEmpty()) dropped += pending.removeFirst().size
            track?.let {
                it.pause()
                it.flush()
                if (!corked) it.play()
            }
            if (dropped > 0) ack(dropped)
        }
    }

    private companion object {
        const val TAG = "SoloAudio"
        const val MAX_PAYLOAD = 1 shl 20
    }
}
