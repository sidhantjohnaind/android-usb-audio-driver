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
import android.content.pm.ServiceInfo
import android.graphics.Bitmap
import android.graphics.drawable.Icon
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.media.VolumeProvider
import android.media.session.MediaSession
import android.media.session.PlaybackState
import android.net.wifi.WifiManager
import android.os.Binder
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import android.view.KeyEvent
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat

class BitPerfectService : Service() {

    companion object {
        var mainActivityClass: Class<*>? = null
        var customSmallIconRes: Int? = null
        const val CHANNEL_ID = "bit_perfect_playback_channel"
        const val NOTIFICATION_ID = 1001
        const val ACTION_PLAY = "com.audiophile.bitperfect.PLAY"
        const val ACTION_PAUSE = "com.audiophile.bitperfect.PAUSE"
        const val ACTION_STOP = "com.audiophile.bitperfect.STOP"
        const val ACTION_NEXT = "com.audiophile.bitperfect.NEXT"
        const val ACTION_PREV = "com.audiophile.bitperfect.PREV"
        const val ACTION_ADJUST_VOLUME = "com.audiophile.bitperfect.ADJUST_VOLUME"
        private const val MAX_ARTWORK_DIM_PX = 512
        private const val POSITION_DRIFT_THRESHOLD_MS = 750L
        private const val WAKELOCK_TIMEOUT_MS = 2 * 60 * 60 * 1000L
        private const val WIFILOCK_TIMEOUT_MS = 2 * 60 * 60 * 1000L
        private const val REMOTE_STALE_TIMEOUT_MS = 60_000L

        @Volatile
        var activeInstance: BitPerfectService? = null

        @Volatile
        var externalMediaSessionToken: MediaSession.Token? = null

        @Volatile
        var isCarModeActive: Boolean = false
            set(value) {
                val prev = field
                field = value
                if (value && !prev) {
                    activeInstance?.onCarModeEntered()
                }
            }

        @Volatile
        var fallbackMetadataProvider: (() -> Triple<String, String, String>?)? = null
    }

    private val binder = LocalBinder()
    @Volatile
    var player: BitPerfectPlayer? = null
        set(value) {
            field = value
            updateVolumeRouting()
        }
    @Volatile
    var onPauseRequested: (() -> Unit)? = null
    @Volatile
    var onPlayRequested: (() -> Unit)? = null
    @Volatile
    var onNextRequested: (() -> Unit)? = null
    @Volatile
    var onPreviousRequested: (() -> Unit)? = null
    @Volatile
    var onSeekRequested: ((posMs: Long) -> Unit)? = null
    @Volatile
    var onStopRequested: (() -> Unit)? = null

    data class RemoteMediaState(
        val title: String,
        val artist: String,
        val album: String,
        val formatDesc: String,
        val subText: String,
        val durationMs: Long,
        val positionMs: Long,
        val isPlaying: Boolean
    )

    @Volatile
    private var remoteMediaState: RemoteMediaState? = null
    @Volatile
    private var lastRemoteUpdateElapsedMs: Long = 0L

    private val mainHandler = Handler(Looper.getMainLooper())
    private val mediaSessionLock = Any()
    private val wakeLockLock = Any()
    private val wifiLockLock = Any()
    private val dummyTrackLock = Any()
    private val volumeStateLock = Any()

    private var mediaSession: MediaSession? = null
    private var volumeProvider: VolumeProvider? = null
    private var wakeLock: PowerManager.WakeLock? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private var dummyAudioTrack: AudioTrack? = null
    private val wifiLockTimeoutRunnable = Runnable {
        android.util.Log.i("BitPerfectDriver", "BitPerfectService: WifiLock timeout reached (2h bound); releasing")
        releaseWifiLock()
    }
    @Volatile
    private var isForegroundActive: Boolean = false
    @Volatile
    private var lastStartId: Int = -1
    @Volatile
    private var lastPlaybackStateCode: Int = -1
    @Volatile
    private var lastReportedSpeed: Float = -1f
    @Volatile
    private var lastReportedPositionMs: Long = -1L
    @Volatile
    private var lastReportedElapsedMs: Long = 0L
    @Volatile
    private var isRemoteVolumeActive: Boolean = false

    private val audioManager: AudioManager by lazy { getSystemService(Context.AUDIO_SERVICE) as AudioManager }
    private val volumeResetLock = Any()
    private val expectedResetVolumes = HashMap<Int, Long>()
    @Volatile
    private var baselineStreamVolume: Int = -1
    @Volatile
    private var originalSystemVolume: Int = -1

    // Hold-to-skip track detection on physical volume keys while backgrounded / screen off
    @Volatile
    var isVolumeHoldToSkipEnabled: Boolean = false
    private var holdLastDir: Int = 0
    private var holdLastPressMs: Long = 0L
    private var holdStreakCount: Int = 0
    private var holdSkipCooldownUntilMs: Long = 0L

    private fun checkHoldToSkip(direction: Int, nowMs: Long): Boolean {
        if (!isVolumeHoldToSkipEnabled) return false
        if (nowMs <= holdSkipCooldownUntilMs) return true
        if (direction == holdLastDir && (nowMs - holdLastPressMs) <= 320L) {
            holdStreakCount++
        } else {
            holdLastDir = direction
            holdStreakCount = 1
        }
        holdLastPressMs = nowMs
        if (holdStreakCount >= 4) {
            holdStreakCount = 0
            holdSkipCooldownUntilMs = nowMs + 950L
            android.util.Log.i("BitPerfectDriver", "BitPerfectService: physical volume hold detected -> skipping dir=$direction")
            if (direction > 0) onNextRequested?.invoke() else onPreviousRequested?.invoke()
            return true
        }
        return false
    }

    private fun setExpectedResetVolume(vol: Int, windowMs: Long = 450L) {
        val now = SystemClock.elapsedRealtime()
        synchronized(volumeResetLock) {
            expectedResetVolumes.entries.removeAll { it.value < now }
            expectedResetVolumes[vol] = now + windowMs
        }
    }

    private fun clearExpectedResetVolume(vol: Int? = null) {
        synchronized(volumeResetLock) {
            if (vol == null) {
                expectedResetVolumes.clear()
            } else {
                expectedResetVolumes.remove(vol)
            }
        }
    }

    private fun consumeExpectedResetVolume(newVol: Int, nowMs: Long): Boolean {
        synchronized(volumeResetLock) {
            expectedResetVolumes.entries.removeAll { it.value < nowMs }
            val expiry = expectedResetVolumes[newVol] ?: return false
            if (nowMs <= expiry) {
                expectedResetVolumes.remove(newVol)
                return true
            }
            return false
        }
    }

    private val volumeReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (isCarModeActive) return
            if (intent?.action == "android.media.VOLUME_CHANGED_ACTION") {
                val streamType = intent.getIntExtra("android.media.EXTRA_VOLUME_STREAM_TYPE", -1)
                if (streamType == AudioManager.STREAM_MUSIC) {
                    val newVol = intent.getIntExtra("android.media.EXTRA_VOLUME_STREAM_VALUE", -1)
                    val prevVol = intent.getIntExtra("android.media.EXTRA_PREV_VOLUME_STREAM_VALUE", -1)
                    val now = SystemClock.elapsedRealtime()
                    if (consumeExpectedResetVolume(newVol, now)) {
                        return
                    }
                    val p = player ?: return
                    if (!p.isExclusiveMode) return
                    val isPlaying = p.playbackState.value.status == PlayerStatus.PLAYING
                    val isBitPerfect = p.playbackState.value.isBitPerfectLocked || p.isUsbBitPerfectActive()
                    if (isVolumeKeyInterceptEnabled && isPlaying && isBitPerfect &&
                        newVol != -1 && prevVol != -1 && newVol != prevVol
                    ) {
                        val direction = if (newVol > prevVol) +1 else -1
                        val skipped = checkHoldToSkip(direction, now)
                        if (!skipped) {
                            android.util.Log.i("BitPerfectDriver", "BitPerfectService: background single-press volume intercepted: dir=$direction (stream $prevVol -> $newVol)")
                            p.adjustVolume(direction, stepDelta = 5)
                        }

                        val target = baselineStreamVolume
                        if (target != -1 && newVol != target) {
                            setExpectedResetVolume(target)
                            try {
                                audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, target, 0)
                            } catch (e: SecurityException) {
                                clearExpectedResetVolume(target)
                                android.util.Log.w("BitPerfectDriver", "volumeReceiver DND blocked setStreamVolume: ${e.message}")
                            } catch (e: Exception) {
                                clearExpectedResetVolume(target)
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

    @Volatile
    var isVolumeKeyInterceptEnabled: Boolean = true
        set(value) {
            if (field != value) {
                field = value
                if (value) {
                    val p = player
                    val isPlaying = p?.playbackState?.value?.status == PlayerStatus.PLAYING
                    if (p != null && isPlaying && p.isExclusiveMode && p.isUsbBitPerfectActive()) {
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
        activeInstance = this
        createNotificationChannel()
        initMediaSession()
        val filter = IntentFilter("android.media.VOLUME_CHANGED_ACTION")
        // VOLUME_CHANGED_ACTION is a protected system broadcast; RECEIVER_EXPORTED ensures reliable delivery on API 34.
        ContextCompat.registerReceiver(this, volumeReceiver, filter, ContextCompat.RECEIVER_EXPORTED)
    }

    private fun onCarModeEntered() {
        releaseWakeLock()
        stopDummyAudioTrack()
        restoreOriginalSystemVolume()
        updateVolumeRouting()
    }

    private fun invalidateCachedSessionState() {
        lastMetaTitle = null
        lastMetaArtist = null
        lastMetaAlbum = null
        lastMetaDurationMs = -1L
        lastMetaArtRef = null
        lastPlaybackStateCode = -1
        lastReportedSpeed = -1f
        lastReportedPositionMs = -1L
        lastReportedElapsedMs = 0L
    }

    /**
     * Synchronizes notification MediaStyle and disables the fallback BitPerfectSession
     * whenever the app's authoritative MediaBrowserService session token is published.
     * Prevents dual competing active MediaSessions on Android Auto / Bluetooth AVRCP.
     */
    fun onExternalSessionTokenChanged() {
        val extToken = externalMediaSessionToken
        val internal = synchronized(mediaSessionLock) { mediaSession }
        if (extToken != null) {
            invalidateCachedSessionState()
            try {
                internal?.isActive = false
            } catch (_: Exception) {
            }
            if (isForegroundActive) {
                try {
                    val notificationManager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
                    val remote = remoteMediaState
                    if (remote != null) {
                        notificationManager.notify(NOTIFICATION_ID, buildNotification(null, remote.isPlaying, remote))
                    } else {
                        val st = player?.playbackState?.value
                        notificationManager.notify(NOTIFICATION_ID, buildNotification(st?.metadata, st?.status == PlayerStatus.PLAYING, null))
                    }
                } catch (_: Exception) {
                }
            }
            android.util.Log.i("BitPerfectDriver", "BitPerfectService: yielded MediaSession to external authoritative session")
        } else if (internal != null) {
            // Re-sync fresh metadata and playback state before reactivating so stale positions never jump.
            invalidateCachedSessionState()
            val remote = remoteMediaState
            val localState = player?.playbackState?.value
            val playing = (remote?.isPlaying == true) || (localState?.status == PlayerStatus.PLAYING)
            if (remote != null) {
                updateMetadata(null, force = true, remoteOverride = remote)
            } else {
                updateMetadata(localState?.metadata, force = true, remoteOverride = null)
            }
            updatePlaybackState(playing, forceState = if (playing) PlaybackState.STATE_PLAYING else PlaybackState.STATE_PAUSED)
            try {
                internal.isActive = playing
            } catch (_: Exception) {
            }
        }
    }

    private fun buildOpenAppPendingIntent(): PendingIntent? {
        val openAppIntent = (mainActivityClass?.let { Intent(this, it) }
            ?: packageManager.getLaunchIntentForPackage(packageName))
            ?.apply {
                flags = Intent.FLAG_ACTIVITY_SINGLE_TOP
            } ?: return null
        return PendingIntent.getActivity(
            this,
            0,
            openAppIntent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
    }

    private fun initMediaSession() {
        try {
            val sessionActivityPendingIntent = buildOpenAppPendingIntent()

            val mediaButtonIntent = Intent(Intent.ACTION_MEDIA_BUTTON, null, this, BitPerfectService::class.java)
            val mediaButtonPendingIntent = PendingIntent.getForegroundService(
                this,
                0,
                mediaButtonIntent,
                PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
            )

            val session = MediaSession(this, "BitPerfectSession").apply {
                if (sessionActivityPendingIntent != null) {
                    setSessionActivity(sessionActivityPendingIntent)
                }
                @Suppress("DEPRECATION")
                setMediaButtonReceiver(mediaButtonPendingIntent)
                setCallback(object : MediaSession.Callback() {
                    override fun onPlay() {
                        onPlayRequested?.invoke() ?: player?.resume()
                    }

                    override fun onPause() {
                        onPauseRequested?.invoke() ?: player?.pause()
                    }

                    override fun onStop() {
                        stopPlaybackAndReleaseResources()
                    }

                    override fun onSkipToNext() {
                        onNextRequested?.invoke()
                    }

                    override fun onSkipToPrevious() {
                        onPreviousRequested?.invoke()
                    }

                    override fun onSeekTo(pos: Long) {
                        onSeekRequested?.invoke(pos)
                    }
                })
                isActive = (externalMediaSessionToken == null)
            }
            synchronized(mediaSessionLock) {
                mediaSession = session
                lastRoutedLocal = false
            }
            updateVolumeRouting()
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "initMediaSession error: ${e.message}")
        }
    }

    fun syncVolumeProvider(step: Int) {
        val vp = synchronized(mediaSessionLock) { volumeProvider } ?: return
        try {
            vp.currentVolume = step.coerceIn(0, 100)
        } catch (_: Exception) {
        }
    }

    @Volatile
    private var lastRoutedLocal: Boolean = false

    @Volatile
    private var lastRoutedIntercept: Boolean = false

    fun updateVolumeRouting() {
        val session = synchronized(mediaSessionLock) { mediaSession } ?: return
        val intercept = isVolumeKeyInterceptEnabled
        if (lastRoutedLocal && !isRemoteVolumeActive && lastRoutedIntercept == intercept) {
            return
        }
        try {
            session.setPlaybackToLocal(defaultAudioAttributes)
        } catch (_: Exception) {
        }
        isRemoteVolumeActive = false
        lastRoutedLocal = true
        lastRoutedIntercept = intercept
        android.util.Log.i("BitPerfectDriver", "BitPerfectService: session routed to local STREAM_MUSIC (intercept=$intercept)")
    }

    private fun setupBaselineVolume() {
        if (!isVolumeKeyInterceptEnabled || isCarModeActive) return
        val p = player ?: return
        if (!p.isExclusiveMode) return
        val targetBaseline: Int
        val currentVol: Int
        synchronized(volumeStateLock) {
            if (baselineStreamVolume != -1) return
            val max = try {
                audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC)
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "setupBaselineVolume max error: ${e.message}")
                return
            }
            if (max <= 1) return
            currentVol = try {
                audioManager.getStreamVolume(AudioManager.STREAM_MUSIC)
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "setupBaselineVolume get error: ${e.message}")
                return
            }
            targetBaseline = (max / 2).coerceIn(1, max - 1)
            originalSystemVolume = currentVol
            baselineStreamVolume = targetBaseline
        }
        try {
            if (currentVol != targetBaseline) {
                setExpectedResetVolume(targetBaseline)
                audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, targetBaseline, 0)
            }
            android.util.Log.i("BitPerfectDriver", "BitPerfectService: baseline stream volume set to $targetBaseline (original was $currentVol)")
        } catch (e: SecurityException) {
            clearExpectedResetVolume(targetBaseline)
            synchronized(volumeStateLock) {
                if (baselineStreamVolume == targetBaseline) {
                    originalSystemVolume = -1
                    baselineStreamVolume = -1
                }
            }
            android.util.Log.w("BitPerfectDriver", "setupBaselineVolume DND blocked: ${e.message}")
        } catch (e: Exception) {
            clearExpectedResetVolume(targetBaseline)
            synchronized(volumeStateLock) {
                if (baselineStreamVolume == targetBaseline) {
                    originalSystemVolume = -1
                    baselineStreamVolume = -1
                }
            }
            android.util.Log.e("BitPerfectDriver", "setupBaselineVolume error: ${e.message}")
        }
    }

    private fun restoreOriginalSystemVolume() {
        val orig: Int
        synchronized(volumeStateLock) {
            orig = originalSystemVolume
            if (orig == -1) return
            originalSystemVolume = -1
            baselineStreamVolume = -1
        }
        try {
            setExpectedResetVolume(orig)
            audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, orig, 0)
            android.util.Log.i("BitPerfectDriver", "BitPerfectService: restored original system volume to $orig")
        } catch (e: SecurityException) {
            clearExpectedResetVolume(orig)
            android.util.Log.w("BitPerfectDriver", "restoreOriginalSystemVolume DND blocked: ${e.message}")
        } catch (e: Exception) {
            clearExpectedResetVolume(orig)
            android.util.Log.e("BitPerfectDriver", "restoreOriginalSystemVolume error: ${e.message}")
        }
    }

    private fun stopPlaybackAndReleaseResources() {
        val stopCb = onStopRequested
        if (remoteMediaState != null || stopCb != null) {
            remoteMediaState = null
            lastRemoteUpdateElapsedMs = 0L
            if (stopCb != null) {
                stopCb.invoke()
            } else {
                player?.stop()
            }
        } else {
            player?.stop()
        }
        releaseWakeLock()
        releaseWifiLock()
        releaseDummyAudioTrack()
        restoreOriginalSystemVolume()
        updatePlaybackState(isPlaying = false, forceState = PlaybackState.STATE_STOPPED)
        isForegroundActive = false
        try {
            stopForeground(STOP_FOREGROUND_REMOVE)
        } catch (_: Exception) {
        }
        val stopId = lastStartId
        if (stopId > 0) {
            stopSelfResult(stopId)
        } else {
            stopSelf()
        }
    }

    private fun startForegroundCompat(notification: Notification): Boolean {
        return try {
            val fgsType = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK
            } else {
                0
            }
            ServiceCompat.startForeground(this, NOTIFICATION_ID, notification, fgsType)
            isForegroundActive = true
            true
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "startForegroundCompat error: ${e.message}")
            false
        }
    }

    fun handleDacDisconnected() {
        stopDummyAudioTrack()
        restoreOriginalSystemVolume()
        updateVolumeRouting()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        lastStartId = startId
        // Promptly enter foreground if started via startForegroundService() / notification actions.
        if (intent != null && !isForegroundActive) {
            val remote = remoteMediaState
            val state = player?.playbackState?.value
            val isPlaying = remote?.isPlaying ?: (state?.status == PlayerStatus.PLAYING)
            val startedFg = if (remote != null) {
                startForegroundCompat(buildNotification(null, isPlaying, remote))
            } else if (state?.metadata != null) {
                startForegroundCompat(buildNotification(state.metadata, isPlaying))
            } else {
                val fallback = fallbackMetadataProvider?.invoke()
                val synthRemote = fallback?.let { (t, a, f) ->
                    RemoteMediaState(
                        title = t.ifBlank { "Resonance" },
                        artist = a.ifBlank { "Lossless Audio" },
                        album = "",
                        formatDesc = f.ifBlank { "Ready" },
                        subText = "RESONANCE AUDIO",
                        durationMs = 0L,
                        positionMs = 0L,
                        isPlaying = false
                    )
                }
                val fgOk = startForegroundCompat(buildNotification(null, false, synthRemote))
                // Never keep a zombie FGS alive when restarted with no action and no attached player
                // (even if fallbackMetadataProvider supplied placeholder metadata).
                if (intent.action == null && player == null) {
                    isForegroundActive = false
                    try {
                        stopForeground(STOP_FOREGROUND_REMOVE)
                    } catch (_: Exception) {}
                    stopSelfResult(startId)
                    return START_NOT_STICKY
                }
                fgOk
            }
            if (!startedFg && intent.action != ACTION_STOP) {
                android.util.Log.w("BitPerfectDriver", "onStartCommand: startForegroundCompat failed; stopping cleanly")
                if (intent.action == null && !isPlaying) {
                    stopSelfResult(startId)
                    return START_NOT_STICKY
                }
            }
        }

        when (intent?.action) {
            ACTION_PLAY -> onPlayRequested?.invoke() ?: player?.resume()
            ACTION_PAUSE -> onPauseRequested?.invoke() ?: player?.pause()
            ACTION_STOP -> stopPlaybackAndReleaseResources()
            ACTION_NEXT -> onNextRequested?.invoke()
            ACTION_PREV -> onPreviousRequested?.invoke()
            ACTION_ADJUST_VOLUME -> {
                val direction = intent.getIntExtra("direction", 1)
                android.util.Log.i("BitPerfectDriver", "BitPerfectService.onStartCommand: ACTION_ADJUST_VOLUME direction=$direction")
                player?.adjustVolume(direction, stepDelta = 5)
            }
            Intent.ACTION_MEDIA_BUTTON -> {
                val keyEvent: KeyEvent? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    intent.getParcelableExtra(Intent.EXTRA_KEY_EVENT, KeyEvent::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(Intent.EXTRA_KEY_EVENT)
                }
                if (keyEvent?.action == KeyEvent.ACTION_DOWN) {
                    when (keyEvent.keyCode) {
                        KeyEvent.KEYCODE_MEDIA_PLAY -> onPlayRequested?.invoke() ?: player?.resume()
                        KeyEvent.KEYCODE_MEDIA_PAUSE -> onPauseRequested?.invoke() ?: player?.pause()
                        KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE, KeyEvent.KEYCODE_HEADSETHOOK -> {
                            val playing = remoteMediaState?.isPlaying
                                ?: (player?.playbackState?.value?.status == PlayerStatus.PLAYING)
                            if (playing) onPauseRequested?.invoke() ?: player?.pause()
                            else onPlayRequested?.invoke() ?: player?.resume()
                        }
                        KeyEvent.KEYCODE_MEDIA_NEXT -> onNextRequested?.invoke()
                        KeyEvent.KEYCODE_MEDIA_PREVIOUS -> onPreviousRequested?.invoke()
                        KeyEvent.KEYCODE_MEDIA_STOP -> stopPlaybackAndReleaseResources()
                    }
                }
            }
        }
        return START_NOT_STICKY
    }

    @Volatile
    var currentArtwork: Bitmap? = null

    private fun scaleArtworkForIpc(bitmap: Bitmap?): Bitmap? {
        if (bitmap == null || bitmap.isRecycled) return null
        val w = bitmap.width
        val h = bitmap.height
        if (w <= 0 || h <= 0) return null
        if (w <= MAX_ARTWORK_DIM_PX && h <= MAX_ARTWORK_DIM_PX) return bitmap
        val scale = MAX_ARTWORK_DIM_PX.toFloat() / maxOf(w, h).toFloat()
        val nw = (w * scale).toInt().coerceAtLeast(1)
        val nh = (h * scale).toInt().coerceAtLeast(1)
        return try {
            Bitmap.createScaledBitmap(bitmap, nw, nh, true)
        } catch (_: Exception) {
            null
        }
    }

    fun setArtwork(bitmap: Bitmap?) {
        currentArtwork = scaleArtworkForIpc(bitmap)
        val remote = remoteMediaState
        if (remote != null) {
            updateMetadata(null, remoteOverride = remote)
            if (isForegroundActive) {
                try {
                    val notificationManager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
                    notificationManager.notify(NOTIFICATION_ID, buildNotification(null, remote.isPlaying, remote))
                } catch (e: Exception) {
                    android.util.Log.w("BitPerfectDriver", "setArtwork remote notify error: ${e.message}")
                }
            }
            return
        }
        val state = player?.playbackState?.value
        val isPlaying = state?.status == PlayerStatus.PLAYING
        val metadata = state?.metadata
        updateMetadata(metadata)
        if (isForegroundActive) {
            try {
                val notificationManager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
                notificationManager.notify(NOTIFICATION_ID, buildNotification(metadata, isPlaying))
            } catch (e: Exception) {
                android.util.Log.w("BitPerfectDriver", "setArtwork notify error: ${e.message}")
            }
        }
    }

    @Volatile
    private var lastMetaTitle: String? = null
    @Volatile
    private var lastMetaArtist: String? = null
    @Volatile
    private var lastMetaAlbum: String? = null
    @Volatile
    private var lastMetaDurationMs: Long = -1L
    @Volatile
    private var lastMetaArtRef: Bitmap? = null

    private fun updateMetadata(
        metadata: FlacMetadata?,
        force: Boolean = false,
        remoteOverride: RemoteMediaState? = remoteMediaState
    ) {
        if (externalMediaSessionToken != null) {
            invalidateCachedSessionState()
            val session = synchronized(mediaSessionLock) { mediaSession }
            try {
                session?.isActive = false
            } catch (_: Exception) {
            }
            return
        }
        val title = remoteOverride?.title?.ifBlank { "Remote Playback" }
            ?: metadata?.title?.ifEmpty { "Bit-Perfect DAC Playback" }
            ?: "Bit-Perfect DAC Playback"
        val artist = remoteOverride?.artist?.ifBlank { "Network Server" }
            ?: metadata?.artist?.ifEmpty { "External USB DAC" }
            ?: "External USB DAC"
        val album = remoteOverride?.album?.ifBlank { remoteOverride.subText }
            ?: metadata?.album?.ifEmpty { "Bit-Perfect Direct" }
            ?: "Bit-Perfect Direct"
        val durationMs = remoteOverride?.durationMs?.coerceAtLeast(0L)
            ?: metadata?.let { (it.durationSeconds * 1000).toLong() }
            ?: 0L
        val art = currentArtwork?.takeIf { !it.isRecycled }
        // Skip redundant Binder IPC bitmap marshaling on play/pause toggles for the same track & art.
        if (!force && title == lastMetaTitle && artist == lastMetaArtist &&
            album == lastMetaAlbum && durationMs == lastMetaDurationMs && art === lastMetaArtRef
        ) {
            return
        }
        lastMetaTitle = title
        lastMetaArtist = artist
        lastMetaAlbum = album
        lastMetaDurationMs = durationMs
        lastMetaArtRef = art
        try {
            val metaBuilder = android.media.MediaMetadata.Builder()
                .putString(android.media.MediaMetadata.METADATA_KEY_TITLE, title)
                .putString(android.media.MediaMetadata.METADATA_KEY_ARTIST, artist)
                .putString(android.media.MediaMetadata.METADATA_KEY_ALBUM, album)
                .putLong(android.media.MediaMetadata.METADATA_KEY_DURATION, durationMs)

            art?.let { validArt ->
                metaBuilder.putBitmap(android.media.MediaMetadata.METADATA_KEY_ALBUM_ART, validArt)
                metaBuilder.putBitmap(android.media.MediaMetadata.METADATA_KEY_ART, validArt)
                metaBuilder.putBitmap(android.media.MediaMetadata.METADATA_KEY_DISPLAY_ICON, validArt)
            }
            val session = synchronized(mediaSessionLock) { mediaSession }
            session?.setMetadata(metaBuilder.build())
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "setMetadata error: ${e.message}")
        }
    }

    fun startForegroundWithNotification(metadata: FlacMetadata?, isPlaying: Boolean) {
        remoteMediaState = null
        lastRemoteUpdateElapsedMs = 0L
        releaseWifiLock()
        updateMetadata(metadata, remoteOverride = null)
        updatePlaybackState(isPlaying)
        val notification = buildNotification(metadata, isPlaying, null)
        startForegroundCompat(notification)
        applyPlaybackSideEffects(isPlaying)
    }

    fun updateNotification(metadata: FlacMetadata?, isPlaying: Boolean) {
        remoteMediaState = null
        lastRemoteUpdateElapsedMs = 0L
        releaseWifiLock()
        updateMetadata(metadata, remoteOverride = null)
        updatePlaybackState(isPlaying)
        if (isForegroundActive) {
            try {
                val notificationManager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
                notificationManager.notify(NOTIFICATION_ID, buildNotification(metadata, isPlaying, null))
            } catch (e: Exception) {
                android.util.Log.w("BitPerfectDriver", "updateNotification notify error: ${e.message}")
            }
        }
        applyPlaybackSideEffects(isPlaying)
    }

    /**
     * Posts/updates the Android media notification and MediaSession while casting or playing
     * directly from a remote MPD server or DLNA renderer (where the local player is paused).
     */
    fun updateRemotePlayback(
        title: String,
        artist: String,
        album: String,
        formatDesc: String,
        subText: String,
        durationMs: Long,
        positionMs: Long,
        isPlaying: Boolean,
        startForegroundIfNeeded: Boolean = true
    ) {
        val prev = remoteMediaState
        val state = RemoteMediaState(
            title = title.ifBlank { "Remote Playback" },
            artist = artist.ifBlank { "Network Server" },
            album = album.ifBlank { subText },
            formatDesc = formatDesc.ifBlank { "Direct Stream" },
            subText = subText.ifBlank { "REMOTE PLAYBACK" },
            durationMs = durationMs.coerceAtLeast(0L),
            positionMs = positionMs.coerceAtLeast(0L),
            isPlaying = isPlaying
        )
        remoteMediaState = state
        lastRemoteUpdateElapsedMs = SystemClock.elapsedRealtime()
        updateMetadata(null, remoteOverride = state)
        updatePlaybackState(isPlaying)
        val metaChanged = prev == null ||
            prev.title != state.title ||
            prev.artist != state.artist ||
            prev.formatDesc != state.formatDesc ||
            prev.subText != state.subText ||
            prev.isPlaying != state.isPlaying
        if (startForegroundIfNeeded && !isForegroundActive) {
            startForegroundCompat(buildNotification(null, isPlaying, state))
        } else if (isForegroundActive && metaChanged) {
            try {
                val notificationManager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
                notificationManager.notify(NOTIFICATION_ID, buildNotification(null, isPlaying, state))
            } catch (e: Exception) {
                android.util.Log.w("BitPerfectDriver", "updateRemotePlayback notify error: ${e.message}")
            }
        }
        // Keep CPU and Wi-Fi awake during remote control without hijacking phone volume or starting dummy silence.
        updateVolumeRouting()
        if (isPlaying) {
            acquireWakeLock()
            acquireWifiLock()
            stopDummyAudioTrack()
            restoreOriginalSystemVolume()
        } else {
            releaseWakeLock()
            releaseWifiLock()
            stopDummyAudioTrack()
            restoreOriginalSystemVolume()
        }
    }

    fun clearRemotePlayback(dismissIfIdle: Boolean = true) {
        if (remoteMediaState == null) return
        remoteMediaState = null
        lastRemoteUpdateElapsedMs = 0L
        invalidateCachedSessionState()
        val localState = player?.playbackState?.value
        val localPlaying = localState?.status == PlayerStatus.PLAYING
        if (localPlaying) {
            releaseWifiLock()
            updateNotification(localState?.metadata, true)
        } else {
            releaseWakeLock()
            releaseWifiLock()
            stopDummyAudioTrack()
            restoreOriginalSystemVolume()
            if (dismissIfIdle) {
                updatePlaybackState(isPlaying = false, forceState = PlaybackState.STATE_PAUSED)
                if (isForegroundActive) {
                    isForegroundActive = false
                    try {
                        stopForeground(STOP_FOREGROUND_REMOVE)
                    } catch (_: Exception) {
                    }
                }
            }
        }
    }

    private fun applyPlaybackSideEffects(isPlaying: Boolean) {
        val p = player
        val isBitPerfect = !isCarModeActive && p != null && p.isExclusiveMode &&
            (p.playbackState.value.isBitPerfectLocked || p.isUsbBitPerfectActive())
        releaseWifiLock()
        updateVolumeRouting()
        if (isPlaying && isBitPerfect) {
            acquireWakeLock()
            startDummyAudioTrack()
            setupBaselineVolume()
        } else {
            // Shared / car-mode AudioTrack playback holds AudioMix via audioserver automatically;
            // do not hold a separate long CPU WakeLock, dummy AudioTrack, or hijack system volume.
            releaseWakeLock()
            stopDummyAudioTrack()
            restoreOriginalSystemVolume()
        }
    }

    private fun startDummyAudioTrack() {
        synchronized(dummyTrackLock) {
            val existing = dummyAudioTrack
            if (existing != null) {
                try {
                    if (existing.state == AudioTrack.STATE_INITIALIZED && existing.playState != AudioTrack.PLAYSTATE_PLAYING) {
                        existing.play()
                    }
                } catch (e: Exception) {
                    android.util.Log.e("BitPerfectDriver", "startDummyAudioTrack resume error: ${e.message}")
                    releaseDummyAudioTrackLocked()
                }
                return
            }

            var track: AudioTrack? = null
            try {
                val minBufferSize = AudioTrack.getMinBufferSize(44100, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT)
                if (minBufferSize <= 0) {
                    android.util.Log.w("BitPerfectDriver", "startDummyAudioTrack invalid minBufferSize=$minBufferSize")
                    return
                }
                val bufferSize = maxOf(minBufferSize, 2048)
                val silence = ByteArray(bufferSize)

                track = AudioTrack.Builder()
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

                if (track.state != AudioTrack.STATE_INITIALIZED) {
                    android.util.Log.w("BitPerfectDriver", "startDummyAudioTrack track failed to initialize (state=${track.state})")
                    track.release()
                    return
                }

                track.write(silence, 0, silence.size)
                track.setLoopPoints(0, silence.size / 4, -1)
                // Use minimal non-zero gain over all-zero PCM so AudioFlinger marks STREAM_MUSIC active on screen-off
                track.setVolume(0.001f)
                track.play()
                dummyAudioTrack = track
                android.util.Log.i("BitPerfectDriver", "BitPerfectService: silent AudioTrack started (registers app in Android audio playback stack for volume key dispatch)")
            } catch (e: Exception) {
                try {
                    track?.release()
                } catch (_: Exception) {}
                dummyAudioTrack = null
                android.util.Log.e("BitPerfectDriver", "startDummyAudioTrack create error: ${e.message}")
            }
        }
    }

    private fun stopDummyAudioTrack() {
        synchronized(dummyTrackLock) {
            try {
                val track = dummyAudioTrack
                if (track != null && track.state == AudioTrack.STATE_INITIALIZED && track.playState == AudioTrack.PLAYSTATE_PLAYING) {
                    track.pause()
                    android.util.Log.i("BitPerfectDriver", "BitPerfectService: silent AudioTrack paused")
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "stopDummyAudioTrack error: ${e.message}")
            }
            Unit
        }
    }

    private fun releaseDummyAudioTrackLocked() {
        val track = dummyAudioTrack
        dummyAudioTrack = null
        if (track != null) {
            try {
                if (track.state == AudioTrack.STATE_INITIALIZED && track.playState != AudioTrack.PLAYSTATE_STOPPED) {
                    track.stop()
                }
            } catch (_: Exception) {}
            try {
                track.release()
            } catch (_: Exception) {}
        }
    }

    private fun releaseDummyAudioTrack() {
        synchronized(dummyTrackLock) {
            releaseDummyAudioTrackLocked()
        }
    }

    private fun updatePlaybackState(isPlaying: Boolean, forceState: Int? = null) {
        val session = synchronized(mediaSessionLock) { mediaSession } ?: return
        if (externalMediaSessionToken != null) {
            invalidateCachedSessionState()
            try {
                session.isActive = false
            } catch (_: Exception) {
            }
            return
        }
        val remote = remoteMediaState
        val p = player
        val localState = p?.playbackState?.value
        val meta = localState?.metadata
        val curFrame = localState?.currentFrame ?: 0L
        val currentMs = remote?.positionMs
            ?: if (meta != null && meta.sampleRate > 0) (curFrame * 1000L / meta.sampleRate) else 0L
        val stateCode = forceState ?: if (isPlaying) PlaybackState.STATE_PLAYING else PlaybackState.STATE_PAUSED
        val speed = if (stateCode == PlaybackState.STATE_PLAYING) {
            if (remote != null) 1.0f
            else (p?.playbackSpeed ?: 1.0f).takeIf { it.isFinite() && it > 0f } ?: 1.0f
        } else {
            0.0f
        }
        val nowElapsed = SystemClock.elapsedRealtime()
        val expectedMs = if (lastPlaybackStateCode == PlaybackState.STATE_PLAYING && lastReportedElapsedMs > 0L) {
            lastReportedPositionMs + ((nowElapsed - lastReportedElapsedMs) * lastReportedSpeed).toLong()
        } else {
            lastReportedPositionMs
        }
        val posDrifted = kotlin.math.abs(currentMs - expectedMs) > POSITION_DRIFT_THRESHOLD_MS
        if (forceState == null &&
            lastPlaybackStateCode == stateCode &&
            lastReportedSpeed == speed &&
            !posDrifted
        ) {
            return
        }

        lastPlaybackStateCode = stateCode
        lastReportedSpeed = speed
        lastReportedPositionMs = currentMs
        lastReportedElapsedMs = nowElapsed

        val stateBuilder = PlaybackState.Builder()
            .setActions(
                PlaybackState.ACTION_PLAY or
                    PlaybackState.ACTION_PAUSE or
                    PlaybackState.ACTION_PLAY_PAUSE or
                    PlaybackState.ACTION_STOP or
                    PlaybackState.ACTION_SKIP_TO_NEXT or
                    PlaybackState.ACTION_SKIP_TO_PREVIOUS or
                    PlaybackState.ACTION_SEEK_TO
            )
            .setState(stateCode, currentMs, speed)
        session.setPlaybackState(stateBuilder.build())
        session.isActive = stateCode != PlaybackState.STATE_STOPPED
        updateVolumeRouting()
    }

    private fun acquireWakeLock() {
        synchronized(wakeLockLock) {
            try {
                if (wakeLock == null) {
                    val powerManager = getSystemService(Context.POWER_SERVICE) as PowerManager
                    wakeLock = powerManager.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "BitPerfect:AudioWakeLock").apply {
                        setReferenceCounted(false)
                    }
                }
                if (wakeLock?.isHeld == false) {
                    wakeLock?.acquire(WAKELOCK_TIMEOUT_MS)
                    android.util.Log.i("BitPerfectDriver", "BitPerfectService: partial wakeLock acquired (2h bound)")
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "acquireWakeLock error: ${e.message}")
            }
            Unit
        }
    }

    private fun acquireWifiLock() {
        synchronized(wifiLockLock) {
            try {
                if (wifiLock == null) {
                    val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager ?: return
                    @Suppress("DEPRECATION")
                    val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                        WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                    } else {
                        WifiManager.WIFI_MODE_FULL_HIGH_PERF
                    }
                    wifiLock = wm.createWifiLock(mode, "BitPerfect:StreamingWifiLock").apply {
                        setReferenceCounted(false)
                    }
                }
                if (wifiLock?.isHeld == false) {
                    wifiLock?.acquire()
                    android.util.Log.i("BitPerfectDriver", "BitPerfectService: WifiLock acquired for remote streaming (2h bound)")
                }
                mainHandler.removeCallbacks(wifiLockTimeoutRunnable)
                mainHandler.postDelayed(wifiLockTimeoutRunnable, WIFILOCK_TIMEOUT_MS)
            } catch (e: Exception) {
                android.util.Log.w("BitPerfectDriver", "acquireWifiLock error: ${e.message}")
            }
        }
    }

    private fun releaseWifiLock() {
        mainHandler.removeCallbacks(wifiLockTimeoutRunnable)
        synchronized(wifiLockLock) {
            try {
                if (wifiLock?.isHeld == true) {
                    wifiLock?.release()
                    android.util.Log.i("BitPerfectDriver", "BitPerfectService: WifiLock released")
                }
            } catch (e: Exception) {
                android.util.Log.w("BitPerfectDriver", "releaseWifiLock error: ${e.message}")
            }
            Unit
        }
    }

    private fun releaseWakeLock() {
        synchronized(wakeLockLock) {
            try {
                if (wakeLock?.isHeld == true) {
                    wakeLock?.release()
                    android.util.Log.i("BitPerfectDriver", "BitPerfectService: partial wakeLock released")
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "releaseWakeLock error: ${e.message}")
            }
            Unit
        }
    }

    override fun onTaskRemoved(rootIntent: Intent?) {
        val localPlaying = player?.playbackState?.value?.status == PlayerStatus.PLAYING
        val remote = remoteMediaState
        val nowElapsed = SystemClock.elapsedRealtime()
        val remoteFresh = lastRemoteUpdateElapsedMs > 0L && (nowElapsed - lastRemoteUpdateElapsedMs) < REMOTE_STALE_TIMEOUT_MS
        val remotePlaying = remote?.isPlaying == true && onStopRequested != null && remoteFresh
        if (!remotePlaying && !localPlaying) {
            stopPlaybackAndReleaseResources()
        }
        super.onTaskRemoved(rootIntent)
    }

    override fun onDestroy() {
        super.onDestroy()
        if (activeInstance === this) {
            activeInstance = null
        }
        isForegroundActive = false
        mainHandler.removeCallbacksAndMessages(null)
        try {
            unregisterReceiver(volumeReceiver)
        } catch (_: Exception) {
        }
        restoreOriginalSystemVolume()
        releaseWakeLock()
        releaseWifiLock()
        synchronized(wakeLockLock) { wakeLock = null }
        synchronized(wifiLockLock) { wifiLock = null }
        releaseDummyAudioTrack()
        player = null
        onPauseRequested = null
        onPlayRequested = null
        onNextRequested = null
        onPreviousRequested = null
        onSeekRequested = null
        onStopRequested = null
        remoteMediaState = null
        lastRemoteUpdateElapsedMs = 0L
        currentArtwork = null
        invalidateCachedSessionState()
        val sessionToRelease = synchronized(mediaSessionLock) {
            volumeProvider = null
            mediaSession.also { mediaSession = null }
        }
        try {
            sessionToRelease?.isActive = false
            sessionToRelease?.release()
        } catch (_: Exception) {
        }
        isRemoteVolumeActive = false
        lastRoutedLocal = false
    }

    private fun buildServiceActionPendingIntent(requestCode: Int, action: String): PendingIntent {
        val intent = Intent(this, BitPerfectService::class.java).apply { this.action = action }
        return PendingIntent.getForegroundService(
            this,
            requestCode,
            intent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
    }

    private fun buildNotification(
        metadata: FlacMetadata?,
        isPlaying: Boolean,
        remoteOverride: RemoteMediaState? = remoteMediaState
    ): Notification {
        val contentPendingIntent = buildOpenAppPendingIntent()
        val pausePendingIntent = buildServiceActionPendingIntent(1, ACTION_PAUSE)
        val playPendingIntent = buildServiceActionPendingIntent(2, ACTION_PLAY)
        val stopPendingIntent = buildServiceActionPendingIntent(3, ACTION_STOP)
        val prevPendingIntent = buildServiceActionPendingIntent(4, ACTION_PREV)
        val nextPendingIntent = buildServiceActionPendingIntent(5, ACTION_NEXT)

        val title = remoteOverride?.title?.ifBlank { "Remote Playback" }
            ?: metadata?.title?.ifEmpty { "Bit-Perfect DAC Playback" }
            ?: "Bit-Perfect DAC Playback"
        val artist = remoteOverride?.artist?.ifBlank { "Network Server" }
            ?: metadata?.artist?.ifEmpty { "External USB DAC" }
            ?: "External USB DAC"
        val formatDesc = remoteOverride?.formatDesc?.ifBlank { "Direct Stream" }
            ?: metadata?.formatDescription
            ?: "Direct Hardware Stream"
        val subText = remoteOverride?.subText?.ifBlank { "REMOTE PLAYBACK" }
            ?: "BIT-PERFECT DIRECT"

        val iconRes = if (isPlaying) android.R.drawable.ic_media_pause else android.R.drawable.ic_media_play
        val actionText = if (isPlaying) "Pause" else "Play"
        val actionPendingIntent = if (isPlaying) pausePendingIntent else playPendingIntent

        val playPauseAction = Notification.Action.Builder(
            Icon.createWithResource(this, iconRes),
            actionText,
            actionPendingIntent
        ).build()

        val prevAction = Notification.Action.Builder(
            Icon.createWithResource(this, android.R.drawable.ic_media_previous),
            "Previous",
            prevPendingIntent
        ).build()

        val nextAction = Notification.Action.Builder(
            Icon.createWithResource(this, android.R.drawable.ic_media_next),
            "Next",
            nextPendingIntent
        ).build()

        val stopAction = Notification.Action.Builder(
            Icon.createWithResource(this, android.R.drawable.ic_menu_close_clear_cancel),
            "Stop",
            stopPendingIntent
        ).build()

        val builder = Notification.Builder(this, CHANNEL_ID)
            .setContentTitle(title)
            .setContentText("$artist • $formatDesc")
            .setSubText(subText)
            .setSmallIcon(customSmallIconRes ?: android.R.drawable.ic_media_play)
            .addAction(prevAction)
            .addAction(playPauseAction)
            .addAction(nextAction)
            .addAction(stopAction)
            .setOngoing(isPlaying)
            .setCategory(Notification.CATEGORY_TRANSPORT)

        if (contentPendingIntent != null) {
            builder.setContentIntent(contentPendingIntent)
        }

        currentArtwork?.let { art ->
            if (!art.isRecycled) {
                builder.setLargeIcon(art)
            }
        }

        val sessionToken = externalMediaSessionToken ?: synchronized(mediaSessionLock) { mediaSession?.sessionToken }
        sessionToken?.let {
            builder.style = Notification.MediaStyle()
                .setMediaSession(it)
                .setShowActionsInCompactView(0, 1, 2)
        }

        return builder.build()
    }

    private fun createNotificationChannel() {
        val channel = NotificationChannel(
            CHANNEL_ID,
            "Bit-Perfect USB Audio Playback",
            NotificationManager.IMPORTANCE_LOW
        ).apply {
            description = "Shows real-time status of bit-perfect audio streamed directly to USB DAC"
            setShowBadge(false)
        }
        val manager = getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(channel)
    }
}
