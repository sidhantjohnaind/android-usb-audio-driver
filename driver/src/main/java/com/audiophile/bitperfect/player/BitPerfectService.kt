package com.audiophile.bitperfect.player

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.media.VolumeProvider
import android.media.session.MediaSession
import android.media.session.PlaybackState
import android.os.Binder
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import androidx.core.app.NotificationCompat

class BitPerfectService : Service() {

    companion object {
        var mainActivityClass: Class<*>? = null
        const val CHANNEL_ID = "bit_perfect_playback_channel"
        const val NOTIFICATION_ID = 1001
        const val ACTION_PLAY = "com.audiophile.bitperfect.PLAY"
        const val ACTION_PAUSE = "com.audiophile.bitperfect.PAUSE"
        const val ACTION_STOP = "com.audiophile.bitperfect.STOP"
        const val ACTION_ADJUST_VOLUME = "com.audiophile.bitperfect.ADJUST_VOLUME"
    }

    private val binder = LocalBinder()
    var player: BitPerfectPlayer? = null
        set(value) {
            field = value
            updateVolumeRouting()
        }
    var onPauseRequested: (() -> Unit)? = null
    var onPlayRequested: (() -> Unit)? = null

    private var mediaSession: MediaSession? = null
    private var volumeProvider: VolumeProvider? = null
    private var wakeLock: PowerManager.WakeLock? = null
    private var dummyAudioTrack: AudioTrack? = null
    private var lastPlayingState: Boolean? = null
    private var isRemoteVolumeActive: Boolean = false

    private val audioManager: AudioManager by lazy { getSystemService(Context.AUDIO_SERVICE) as AudioManager }
    private var isInternalVolumeReset: Boolean = false
    private var baselineStreamVolume: Int = -1
    private var originalSystemVolume: Int = -1

    private val volumeReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (intent?.action == "android.media.VOLUME_CHANGED_ACTION") {
                val streamType = intent.getIntExtra("android.media.EXTRA_VOLUME_STREAM_TYPE", -1)
                if (streamType == AudioManager.STREAM_MUSIC) {
                    val newVol = intent.getIntExtra("android.media.EXTRA_VOLUME_STREAM_VALUE", -1)
                    val prevVol = intent.getIntExtra("android.media.EXTRA_PREV_VOLUME_STREAM_VALUE", -1)
                    if (isInternalVolumeReset) {
                        isInternalVolumeReset = false
                        return
                    }
                    val isPlaying = player?.playbackState?.value?.status == PlayerStatus.PLAYING
                    if (isVolumeKeyInterceptEnabled && isPlaying && newVol != -1 && prevVol != -1 && newVol != prevVol) {
                        val direction = if (newVol > prevVol) +1 else -1
                        android.util.Log.i("BitPerfectDriver", "BitPerfectService: background volume key intercepted: dir=$direction (stream $prevVol -> $newVol)")
                        player?.adjustVolume(direction, stepDelta = 5)

                        val target = baselineStreamVolume
                        if (target != -1 && newVol != target) {
                            isInternalVolumeReset = true
                            try {
                                audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, target, 0)
                            } catch (e: Exception) {
                                isInternalVolumeReset = false
                            }
                        }
                    }
                }
            }
        }
    }

    private val defaultAudioAttributes: AudioAttributes by lazy {
        AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA)
            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
            .build()
    }

    var isVolumeKeyInterceptEnabled: Boolean = true
        set(value) {
            if (field != value) {
                field = value
                if (value) {
                    val isPlaying = player?.playbackState?.value?.status == PlayerStatus.PLAYING
                    if (isPlaying) {
                        setupBaselineVolume()
                    }
                } else {
                    restoreOriginalSystemVolume()
                }
                updateVolumeRouting()
            }
        }

    inner class LocalBinder : Binder() {
        fun getService(): BitPerfectService = this@BitPerfectService
    }

    override fun onBind(intent: Intent?): IBinder = binder

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
        initMediaSession()
        val filter = IntentFilter("android.media.VOLUME_CHANGED_ACTION")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(volumeReceiver, filter, Context.RECEIVER_EXPORTED)
        } else {
            registerReceiver(volumeReceiver, filter)
        }
    }

    private fun initMediaSession() {
        try {
            val openAppIntent = (mainActivityClass?.let { Intent(this, it) }
                ?: packageManager.getLaunchIntentForPackage(packageName)
                ?: Intent()).apply {
                flags = Intent.FLAG_ACTIVITY_SINGLE_TOP
            }
            val sessionActivityPendingIntent = PendingIntent.getActivity(
                this, 0, openAppIntent,
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) PendingIntent.FLAG_IMMUTABLE else 0
            )

            val mediaButtonIntent = Intent(Intent.ACTION_MEDIA_BUTTON, null, this, BitPerfectService::class.java)
            val mediaButtonPendingIntent = PendingIntent.getService(
                this, 0, mediaButtonIntent,
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) PendingIntent.FLAG_IMMUTABLE else 0
            )

            mediaSession = MediaSession(this, "BitPerfectSession").apply {
                setFlags(MediaSession.FLAG_HANDLES_MEDIA_BUTTONS or MediaSession.FLAG_HANDLES_TRANSPORT_CONTROLS)
                setSessionActivity(sessionActivityPendingIntent)
                setMediaButtonReceiver(mediaButtonPendingIntent)
                setCallback(object : MediaSession.Callback() {
                    override fun onPlay() {
                        onPlayRequested?.invoke() ?: player?.resume()
                    }

                    override fun onPause() {
                        onPauseRequested?.invoke() ?: player?.pause()
                    }

                    override fun onStop() {
                        player?.stop()
                        stopForeground(STOP_FOREGROUND_REMOVE)
                        stopSelf()
                    }
                })
                isActive = true
            }
            updateVolumeRouting()
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "initMediaSession error: ${e.message}")
        }
    }

    fun syncVolumeProvider(step: Int) {
        // Kept for interface compatibility
    }

    fun updateVolumeRouting() {
        val session = mediaSession ?: return
        session.setPlaybackToLocal(defaultAudioAttributes)
        android.util.Log.i("BitPerfectDriver", "BitPerfectService: session routed to local AudioAttributes (intercept=$isVolumeKeyInterceptEnabled)")
    }

    private fun setupBaselineVolume() {
        if (!isVolumeKeyInterceptEnabled) return
        if (baselineStreamVolume == -1) {
            try {
                originalSystemVolume = audioManager.getStreamVolume(AudioManager.STREAM_MUSIC)
                val max = audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC)
                baselineStreamVolume = (max / 2).coerceIn(1, max - 1)
                if (originalSystemVolume != baselineStreamVolume) {
                    isInternalVolumeReset = true
                    audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, baselineStreamVolume, 0)
                }
                android.util.Log.i("BitPerfectDriver", "BitPerfectService: baseline stream volume set to $baselineStreamVolume (original was $originalSystemVolume)")
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "setupBaselineVolume error: ${e.message}")
            }
        }
    }

    private fun restoreOriginalSystemVolume() {
        if (originalSystemVolume != -1) {
            try {
                isInternalVolumeReset = true
                audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, originalSystemVolume, 0)
                android.util.Log.i("BitPerfectDriver", "BitPerfectService: restored original system volume to $originalSystemVolume")
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "restoreOriginalSystemVolume error: ${e.message}")
            }
            originalSystemVolume = -1
            baselineStreamVolume = -1
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_PLAY -> onPlayRequested?.invoke() ?: player?.resume()
            ACTION_PAUSE -> onPauseRequested?.invoke() ?: player?.pause()
            ACTION_STOP -> {
                player?.stop()
                stopForeground(STOP_FOREGROUND_REMOVE)
                stopSelf()
            }
            ACTION_ADJUST_VOLUME -> {
                val direction = intent.getIntExtra("direction", 1)
                android.util.Log.i("BitPerfectDriver", "BitPerfectService.onStartCommand: ACTION_ADJUST_VOLUME direction=$direction")
                player?.adjustVolume(direction, stepDelta = 5)
            }
        }
        return START_NOT_STICKY
    }

    fun startForegroundWithNotification(metadata: FlacMetadata?, isPlaying: Boolean) {
        val title = metadata?.title?.ifEmpty { "Bit-Perfect DAC Playback" } ?: "Bit-Perfect DAC Playback"
        val artist = metadata?.artist?.ifEmpty { "External USB DAC" } ?: "External USB DAC"
        try {
            mediaSession?.setMetadata(
                android.media.MediaMetadata.Builder()
                    .putString(android.media.MediaMetadata.METADATA_KEY_TITLE, title)
                    .putString(android.media.MediaMetadata.METADATA_KEY_ARTIST, artist)
                    .putString(android.media.MediaMetadata.METADATA_KEY_ALBUM, "Bit-Perfect Direct")
                    .build()
            )
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "setMetadata error: ${e.message}")
        }
        updatePlaybackState(isPlaying)
        val notification = buildNotification(metadata, isPlaying)
        startForeground(NOTIFICATION_ID, notification)
        if (isPlaying) {
            acquireWakeLock()
            startDummyAudioTrack()
            setupBaselineVolume()
        } else {
            releaseWakeLock()
            stopDummyAudioTrack()
            restoreOriginalSystemVolume()
        }
    }

    fun updateNotification(metadata: FlacMetadata?, isPlaying: Boolean) {
        updatePlaybackState(isPlaying)
        val notificationManager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        notificationManager.notify(NOTIFICATION_ID, buildNotification(metadata, isPlaying))
        if (isPlaying) {
            acquireWakeLock()
            startDummyAudioTrack()
            setupBaselineVolume()
        } else {
            releaseWakeLock()
            stopDummyAudioTrack()
            restoreOriginalSystemVolume()
        }
    }

    private fun startDummyAudioTrack() {
        if (dummyAudioTrack != null) {
            try {
                if (dummyAudioTrack?.playState != AudioTrack.PLAYSTATE_PLAYING) {
                    dummyAudioTrack?.play()
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "startDummyAudioTrack resume error: ${e.message}")
            }
            return
        }

        try {
            val minBufferSize = AudioTrack.getMinBufferSize(44100, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT)
            val bufferSize = Math.max(minBufferSize, 2048)
            val silence = ByteArray(bufferSize)

            val track = AudioTrack.Builder()
                .setAudioAttributes(defaultAudioAttributes)
                .setAudioFormat(
                    AudioFormat.Builder()
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setSampleRate(44100)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                        .build()
                )
                .setBufferSizeInBytes(bufferSize)
                .setTransferMode(AudioTrack.MODE_STATIC)
                .build()

            track.write(silence, 0, silence.size)
            track.setLoopPoints(0, silence.size / 4, -1)
            track.setVolume(0.0f)
            track.play()
            dummyAudioTrack = track
            android.util.Log.i("BitPerfectDriver", "BitPerfectService: silent AudioTrack started (registers app in Android audio playback stack for volume key dispatch)")
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "startDummyAudioTrack create error: ${e.message}")
        }
    }

    private fun stopDummyAudioTrack() {
        try {
            if (dummyAudioTrack?.playState == AudioTrack.PLAYSTATE_PLAYING) {
                dummyAudioTrack?.pause()
                android.util.Log.i("BitPerfectDriver", "BitPerfectService: silent AudioTrack paused")
            }
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "stopDummyAudioTrack error: ${e.message}")
        }
    }

    private fun releaseDummyAudioTrack() {
        try {
            dummyAudioTrack?.stop()
            dummyAudioTrack?.release()
            dummyAudioTrack = null
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "releaseDummyAudioTrack error: ${e.message}")
        }
    }

    private fun updatePlaybackState(isPlaying: Boolean) {
        if (lastPlayingState == isPlaying) {
            return
        }
        lastPlayingState = isPlaying
        val session = mediaSession ?: return
        val stateBuilder = PlaybackState.Builder()
            .setActions(
                PlaybackState.ACTION_PLAY or
                PlaybackState.ACTION_PAUSE or
                PlaybackState.ACTION_PLAY_PAUSE or
                PlaybackState.ACTION_STOP
            )
            .setState(
                if (isPlaying) PlaybackState.STATE_PLAYING else PlaybackState.STATE_PAUSED,
                PlaybackState.PLAYBACK_POSITION_UNKNOWN,
                1.0f
            )
        session.setPlaybackState(stateBuilder.build())
        session.isActive = true
        updateVolumeRouting()
    }

    private fun acquireWakeLock() {
        try {
            if (wakeLock == null) {
                val powerManager = getSystemService(Context.POWER_SERVICE) as PowerManager
                wakeLock = powerManager.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "BitPerfect:AudioWakeLock")
            }
            if (wakeLock?.isHeld == false) {
                wakeLock?.acquire(24 * 60 * 60 * 1000L)
                android.util.Log.i("BitPerfectDriver", "BitPerfectService: partial wakeLock acquired for background/screen-off streaming")
            }
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "acquireWakeLock error: ${e.message}")
        }
    }

    private fun releaseWakeLock() {
        try {
            if (wakeLock?.isHeld == true) {
                wakeLock?.release()
                android.util.Log.i("BitPerfectDriver", "BitPerfectService: partial wakeLock released")
            }
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "releaseWakeLock error: ${e.message}")
        }
    }

    override fun onDestroy() {
        super.onDestroy()
        try {
            unregisterReceiver(volumeReceiver)
        } catch (e: Exception) {
            // ignore
        }
        restoreOriginalSystemVolume()
        releaseWakeLock()
        releaseDummyAudioTrack()
        mediaSession?.isActive = false
        mediaSession?.release()
        mediaSession = null
    }

    private fun buildNotification(metadata: FlacMetadata?, isPlaying: Boolean): Notification {
        val openAppIntent = (mainActivityClass?.let { Intent(this, it) }
            ?: packageManager.getLaunchIntentForPackage(packageName)
            ?: Intent()).apply {
            flags = Intent.FLAG_ACTIVITY_SINGLE_TOP
        }
        val contentPendingIntent = PendingIntent.getActivity(
            this, 0, openAppIntent,
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) PendingIntent.FLAG_IMMUTABLE else 0
        )

        val pauseIntent = Intent(this, BitPerfectService::class.java).apply { action = ACTION_PAUSE }
        val pausePendingIntent = PendingIntent.getService(
            this, 1, pauseIntent,
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) PendingIntent.FLAG_IMMUTABLE else 0
        )

        val playIntent = Intent(this, BitPerfectService::class.java).apply { action = ACTION_PLAY }
        val playPendingIntent = PendingIntent.getService(
            this, 2, playIntent,
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) PendingIntent.FLAG_IMMUTABLE else 0
        )

        val stopIntent = Intent(this, BitPerfectService::class.java).apply { action = ACTION_STOP }
        val stopPendingIntent = PendingIntent.getService(
            this, 3, stopIntent,
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) PendingIntent.FLAG_IMMUTABLE else 0
        )

        val title = metadata?.title?.ifEmpty { "Bit-Perfect DAC Playback" } ?: "Bit-Perfect DAC Playback"
        val artist = metadata?.artist?.ifEmpty { "External USB DAC" } ?: "External USB DAC"
        val formatDesc = metadata?.formatDescription ?: "Direct Hardware Stream"

        val iconRes = if (isPlaying) android.R.drawable.ic_media_pause else android.R.drawable.ic_media_play
        val actionText = if (isPlaying) "Pause" else "Play"
        val actionPendingIntent = if (isPlaying) pausePendingIntent else playPendingIntent

        val playPauseAction = Notification.Action.Builder(
            android.graphics.drawable.Icon.createWithResource(this, iconRes),
            actionText,
            actionPendingIntent
        ).build()

        val stopAction = Notification.Action.Builder(
            android.graphics.drawable.Icon.createWithResource(this, android.R.drawable.ic_menu_close_clear_cancel),
            "Stop",
            stopPendingIntent
        ).build()

        val builder = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            Notification.Builder(this, CHANNEL_ID)
        } else {
            @Suppress("DEPRECATION")
            Notification.Builder(this)
        }
            .setContentTitle(title)
            .setContentText("$artist • $formatDesc")
            .setSubText("BIT-PERFECT DIRECT")
            .setSmallIcon(android.R.drawable.ic_media_play)
            .setContentIntent(contentPendingIntent)
            .addAction(playPauseAction)
            .addAction(stopAction)
            .setOngoing(isPlaying)
            .setCategory(Notification.CATEGORY_TRANSPORT)

        mediaSession?.let {
            builder.style = Notification.MediaStyle()
                .setMediaSession(it.sessionToken)
                .setShowActionsInCompactView(0, 1)
        }

        return builder.build()
    }

    private fun createNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val channel = NotificationChannel(
                CHANNEL_ID,
                "Bit-Perfect USB Audio Playback",
                NotificationManager.IMPORTANCE_LOW
            ).apply {
                description = "Shows real-time status of bit-perfect FLAC audio streamed directly to USB DAC"
                setShowBadge(false)
            }
            val manager = getSystemService(NotificationManager::class.java)
            manager.createNotificationChannel(channel)
        }
    }
}
