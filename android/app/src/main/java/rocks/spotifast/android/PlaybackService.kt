package rocks.spotifast.android

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.drawable.Icon
import android.media.MediaMetadata
import android.media.session.MediaSession
import android.media.session.PlaybackState
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import android.util.Log

/**
 * Keeps the process alive and running at foreground priority while soloist plays, which the
 * Rust side runs as a child process of this app, and shows what plays: a MediaSession (lock
 * screen, quick settings, headset buttons) and the media notification that goes with it.
 *
 * Rust pushes the state in through [MainActivity.updateNowPlaying] and [update]; the session's
 * commands go back through [nativeCommand] into the same queue the desktop's media controls
 * use (`src/android/now_playing.rs`). The sockets soloist talks to live in [SoloistHost].
 */
class PlaybackService : Service() {
    /** What Rust last said is playing. */
    private class Now(
        val title: String,
        val artist: String,
        val album: String,
        val art: String,
        val durationMs: Long,
        val positionMs: Long,
        val state: Int,
        val canNext: Boolean,
        val canPrevious: Boolean,
        val at: Long = SystemClock.elapsedRealtime(),
    )

    private var wake: PowerManager.WakeLock? = null
    private val session get() = session(this)
    private val main = Handler(Looper.getMainLooper())
    private var now: Now? = null
    private var cover: Bitmap? = null
    private var coverPath = ""
    private var foreground = false
    private val giveUp = Runnable {
        // Paused for long enough: let go of the wake lock and the notification. The next
        // play from the app starts this service again.
        stopForeground(STOP_FOREGROUND_REMOVE)
        // Detached when paused, the notification no longer goes with the service.
        getSystemService(NotificationManager::class.java).cancel(NOTIF_ID)
        stopSelf()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        SoloistHost.ensureStarted(this)
        getSystemService(NotificationManager::class.java)
            .createNotificationChannel(NotificationChannel(CHANNEL, "Playback", NotificationManager.IMPORTANCE_LOW))
        wake = getSystemService(PowerManager::class.java)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "spotifast:playback")
            .apply { setReferenceCounted(false); acquire() }
        instance = this
        pending?.let { now = it }
        pending = null
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_PLAY_PAUSE -> nativeCommand(PLAY_PAUSE, 0)
            ACTION_NEXT -> nativeCommand(NEXT, 0)
            ACTION_PREVIOUS -> nativeCommand(PREVIOUS, 0)
        }
        render()
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        instance = null
        main.removeCallbacks(giveUp)
        // The session stays: Android stops this service a minute or two into a pause, and a
        // media button or the lock screen must still reach Spotifast to play again.
        wake?.release()
        super.onDestroy()
    }


    private fun action(icon: Int, title: String, action: String): Notification.Action {
        val intent = PendingIntent.getService(
            this, action.hashCode(), Intent(this, PlaybackService::class.java).setAction(action),
            PendingIntent.FLAG_IMMUTABLE
        )
        return Notification.Action.Builder(Icon.createWithResource(this, icon), title, intent).build()
    }

    /** Applies [now] to the session and the notification. Main thread. */
    private fun render() {
        val now = now
        val playing = now?.state == STATE_PLAYING
        // The CPU stays up for the music only: paused, the app's background ticks may sleep
        // with the phone, and a media button wakes it.
        if (playing || now == null) wake?.acquire() else wake?.release()
        if (now != null && now.art != coverPath) {
            coverPath = now.art
            cover = if (now.art.isEmpty()) null else BitmapFactory.decodeFile(now.art)
        }
        val playback = PlaybackState.Builder()
            .setActions(
                PlaybackState.ACTION_PLAY or PlaybackState.ACTION_PAUSE or PlaybackState.ACTION_PLAY_PAUSE or
                    PlaybackState.ACTION_STOP or PlaybackState.ACTION_SEEK_TO or
                    (if (now?.canNext == true) PlaybackState.ACTION_SKIP_TO_NEXT else 0) or
                    (if (now?.canPrevious == true) PlaybackState.ACTION_SKIP_TO_PREVIOUS else 0)
            )
            .setState(
                when (now?.state) {
                    STATE_PLAYING -> PlaybackState.STATE_PLAYING
                    STATE_PAUSED -> PlaybackState.STATE_PAUSED
                    else -> PlaybackState.STATE_NONE
                },
                now?.positionMs ?: PlaybackState.PLAYBACK_POSITION_UNKNOWN,
                if (playing) 1f else 0f,
                now?.at ?: SystemClock.elapsedRealtime()
            )
            .build()
        session.setPlaybackState(playback)
        session.setMetadata(
            MediaMetadata.Builder()
                .putString(MediaMetadata.METADATA_KEY_TITLE, now?.title ?: "")
                .putString(MediaMetadata.METADATA_KEY_ARTIST, now?.artist ?: "")
                .putString(MediaMetadata.METADATA_KEY_ALBUM, now?.album ?: "")
                .putLong(MediaMetadata.METADATA_KEY_DURATION, now?.durationMs ?: -1)
                .putBitmap(MediaMetadata.METADATA_KEY_ALBUM_ART, cover)
                .build()
        )

        val builder = Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(now?.title?.ifEmpty { null } ?: "Spotifast")
            .setContentText(now?.artist)
            .setSubText(now?.album?.ifEmpty { null })
            .setLargeIcon(cover)
            .setContentIntent(open(this))
            .setVisibility(Notification.VISIBILITY_PUBLIC)
            .setOngoing(playing)
        if (now != null && now.state != STATE_NONE) {
            builder.addAction(action(android.R.drawable.ic_media_previous, "Previous", ACTION_PREVIOUS))
            builder.addAction(
                if (playing) action(android.R.drawable.ic_media_pause, "Pause", ACTION_PLAY_PAUSE)
                else action(android.R.drawable.ic_media_play, "Play", ACTION_PLAY_PAUSE)
            )
            builder.addAction(action(android.R.drawable.ic_media_next, "Next", ACTION_NEXT))
            builder.setStyle(
                Notification.MediaStyle().setMediaSession(session.sessionToken).setShowActionsInCompactView(0, 1, 2)
            )
        }
        val notification = builder.build()
        if (playing || now == null || now.state == STATE_NONE) {
            main.removeCallbacks(giveUp)
            foreground = try {
                startForeground(NOTIF_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK)
                true
            } catch (e: IllegalStateException) {
                // ForegroundServiceStartNotAllowedException: playback resumed while the app is in
                // the background without a media button or controller to allow it (another
                // device, a state Spotify reported). Show it anyway rather than crash.
                Log.w("Spotifast", "cannot go foreground for playback: $e")
                getSystemService(NotificationManager::class.java).notify(NOTIF_ID, notification)
                false
            }
        } else {
            // Paused: the notification may be swiped away, and goes by itself after a while.
            if (foreground) stopForeground(STOP_FOREGROUND_DETACH)
            foreground = false
            getSystemService(NotificationManager::class.java).notify(NOTIF_ID, notification)
            main.removeCallbacks(giveUp)
            main.postDelayed(giveUp, PAUSED_FOR_MS)
        }
    }

    companion object {
        private const val CHANNEL = "playback"
        private const val NOTIF_ID = 1
        private const val PAUSED_FOR_MS = 10 * 60 * 1000L
        private const val ACTION_PLAY_PAUSE = "rocks.spotifast.android.PLAY_PAUSE"
        private const val ACTION_NEXT = "rocks.spotifast.android.NEXT"
        private const val ACTION_PREVIOUS = "rocks.spotifast.android.PREVIOUS"

        // Match Command in src/android/now_playing.rs.
        private const val PLAY = 0
        private const val PAUSE = 1
        private const val PLAY_PAUSE = 2
        private const val STOP = 3
        private const val NEXT = 4
        private const val PREVIOUS = 5
        private const val SEEK = 6

        private const val STATE_NONE = 0
        private const val STATE_PAUSED = 1
        private const val STATE_PLAYING = 2

        @Volatile private var instance: PlaybackService? = null
        @Volatile private var pending: Now? = null
        private var mediaSession: MediaSession? = null

        @JvmStatic private external fun nativeCommand(kind: Int, arg: Long)

        private fun open(ctx: android.content.Context) = PendingIntent.getActivity(
            ctx, 0, Intent(ctx, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE
        )

        /** The one media session, for as long as the process lives. Main thread. */
        private fun session(ctx: android.content.Context): MediaSession =
            mediaSession ?: MediaSession(ctx.applicationContext, "Spotifast").apply {
                setSessionActivity(open(ctx.applicationContext))
                setCallback(object : MediaSession.Callback() {
                    override fun onPlay() = nativeCommand(PLAY, 0)
                    override fun onPause() = nativeCommand(PAUSE, 0)
                    override fun onStop() = nativeCommand(STOP, 0)
                    override fun onSkipToNext() = nativeCommand(NEXT, 0)
                    override fun onSkipToPrevious() = nativeCommand(PREVIOUS, 0)
                    override fun onSeekTo(pos: Long) = nativeCommand(SEEK, pos)
                })
                isActive = true
                mediaSession = this
            }

        init {
            System.loadLibrary("spotifast")
        }

        /** Called from the Rust thread (via the activity) with the new state; [state] is 0 none, 1 paused, 2 playing. */
        fun update(
            ctx: android.content.Context, title: String, artist: String, album: String, art: String,
            durationMs: Long, positionMs: Long, state: Int, canNext: Boolean, canPrevious: Boolean,
        ) {
            val now = Now(title, artist, album, art, durationMs, positionMs, state, canNext, canPrevious)
            val service = instance
            if (service != null) {
                service.main.post { service.now = now; service.render() }
            } else {
                pending = now
                // A pause timed out earlier: bring the service back for the next play.
                if (state == STATE_PLAYING) {
                    try {
                        ctx.startForegroundService(Intent(ctx, PlaybackService::class.java))
                    } catch (e: Exception) {
                        android.util.Log.w("Spotifast", "cannot start playback service: $e")
                    }
                }
            }
        }
    }
}
