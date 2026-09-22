package com.audiophile.bitperfect.player

import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioPlaybackConfiguration
import android.media.AudioTrack
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import android.view.KeyEvent

interface CallAudioListener {
    fun onCallDetected(isRinging: Boolean)
    fun onCallEnded()
    fun onExternalMediaDetected(source: String)
    fun onExternalMediaEnded()
}

class CallAudioHandler(
    private val context: Context,
    private val listener: CallAudioListener
) {
    companion object {
        private const val TAG = "BitPerfectDriver"
        private const val MEDIA_STOP_DEBOUNCE_MS = 0L
    }

    private val audioManager = context.getSystemService(Context.AUDIO_SERVICE) as AudioManager
    private var focusRequest: AudioFocusRequest? = null
    private val mainHandler = Handler(Looper.getMainLooper())

    private var isCallActive = false
    private var isMediaActive = false

    var autoReleaseCallEnabled: Boolean = true
    var autoReleaseMediaEnabled: Boolean = true
    var autoResumeEnabled: Boolean = true
    var isPlayerPlaying: (() -> Boolean)? = null
    var isManuallyReleased: (() -> Boolean)? = null
    var onFastReleaseUsb: (() -> Unit)? = null

    // Backwards-compatible property for calls
    var autoReleaseEnabled: Boolean
        get() = autoReleaseCallEnabled
        set(value) {
            autoReleaseCallEnabled = value
        }

    @Volatile
    private var suppressExternalDetectionUntil = 0L

    /** Timestamp when external media started playing — used for adaptive debounce. */
    @Volatile
    private var mediaActiveStartTime = 0L

    /** Min playback duration (ms) before we consider it a 'real' session and fire resume instantly. */
    private val REAL_SESSION_THRESHOLD_MS = 2000L
    /** Debounce to use when external media hasn't been playing long (startup glitch protection). */
    private val STARTUP_GLITCH_DEBOUNCE_MS = 2000L

    /** The piid of the external player that last triggered a DAC release. Suppressed after auto-resume. */
    @Volatile
    private var suppressedPiid = -1
    @Volatile
    private var suppressedPiidUntil = 0L

    /** Internal flag to avoid triggering call detection when refreshing audio HAL routing. */
    @Volatile
    var isInternalModeReset = false

    fun suppressExternalDetection(durationMs: Long = 1500L) {
        suppressExternalDetectionUntil = SystemClock.uptimeMillis() + durationMs
    }

    /** After an auto-resume, suppress the specific piid of the player that caused the release for longer. */
    fun suppressLastReleasedPiid(piid: Int, durationMs: Long = 3000L) {
        if (piid > 0) {
            suppressedPiid = piid
            suppressedPiidUntil = SystemClock.uptimeMillis() + durationMs
            Log.i(TAG, "CallAudioHandler: Suppressing piid=$piid for ${durationMs}ms after auto-resume")
        }
    }

    /** Clear piid suppression — call when the user intentionally leaves the app (onPause). */
    fun clearPiidSuppression() {
        suppressedPiid = -1
        suppressedPiidUntil = 0L
        suppressExternalDetectionUntil = 0L   // also drop global guard so YouTube's callback fires
        Log.d(TAG, "CallAudioHandler: piid + global suppression cleared (app went to background)")
    }

    /** Returns the piid of the last external player that triggered a DAC release. */
    fun getLastReleasedPiid(): Int = suppressedPiid

    /**
     * PIIDs of external players that were ALREADY started before BitPerfect began playback
     * or requested audio focus. These background players (e.g. HiBy Music, system soundpools)
     * are NOT interruptions and must never block auto-resume.
     */
    private val baselineExternalPiids = java.util.Collections.synchronizedSet(HashSet<Int>())

    /**
     * PIIDs of external players that were detected as active interruptions.
     */
    private val interruptingExternalPiids = java.util.Collections.synchronizedSet(HashSet<Int>())

    /**
     * Snapshots external players currently in state:started so they are recognized as pre-existing
     * baseline rather than new interruptions.
     */
    fun snapshotBaselinePlayers() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            try {
                val configs = audioManager.activePlaybackConfigurations
                baselineExternalPiids.clear()
                interruptingExternalPiids.clear()
                for (config in configs) {
                    if (isExternalMediaPlaying(config)) {
                        val piid = getPlayerId(config)
                        if (piid > 0) {
                            baselineExternalPiids.add(piid)
                        }
                    }
                }
                Log.i(TAG, "CallAudioHandler: snapshotted ${baselineExternalPiids.size} baseline external player(s): $baselineExternalPiids")
            } catch (e: Exception) {
                Log.w(TAG, "CallAudioHandler: snapshotBaselinePlayers error: ${e.message}")
            }
        }
    }

    private fun getPlayerId(config: AudioPlaybackConfiguration): Int {
        return try {
            val method = config.javaClass.getMethod("getPlayerInterfaceId")
            method.invoke(config) as Int
        } catch (e: Exception) {
            val str = config.toString()
            val match = Regex("piid:(\\d+)").find(str)
            match?.groupValues?.get(1)?.toIntOrNull() ?: config.hashCode()
        }
    }

    private val mediaEndedRunnable = Runnable {
        if (isMediaActive && !isCallActive) {
            Log.i(TAG, "CallAudioHandler: External media stopped (debounce elapsed). Triggering onExternalMediaEnded.")
            isMediaActive = false
            interruptingExternalPiids.clear()
            listener.onExternalMediaEnded()
        }
    }

    private var playbackCallback: AudioManager.AudioPlaybackCallback? = null

    private val audioFocusListener = AudioManager.OnAudioFocusChangeListener { focusChange ->
        Log.i(TAG, "CallAudioHandler: onAudioFocusChange: $focusChange, mode: ${audioManager.mode}")
        when (focusChange) {
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT,
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
                val mode = audioManager.mode
                val isCall = (mode == AudioManager.MODE_RINGTONE ||
                              mode == AudioManager.MODE_IN_CALL ||
                              mode == AudioManager.MODE_IN_COMMUNICATION)
                if (isCall) {
                    if (autoReleaseCallEnabled && !isCallActive) {
                        isCallActive = true
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onCallDetected(isRinging = (mode == AudioManager.MODE_RINGTONE))
                    }
                } else {
                    // Transient media (reels, shorts, GPS voice) — never suppress explicit focus events
                    if (autoReleaseMediaEnabled && !isCallActive && !isMediaActive) {
                        isMediaActive = true
                        mediaActiveStartTime = SystemClock.uptimeMillis()
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onExternalMediaDetected("Transient Video / Reels")
                    }
                }
            }
            AudioManager.AUDIOFOCUS_GAIN -> {
                if (isCallActive) {
                    isCallActive = false
                    listener.onCallEnded()
                } else if (isMediaActive) {
                    mainHandler.removeCallbacks(mediaEndedRunnable)
                    isMediaActive = false
                }
            }
            AudioManager.AUDIOFOCUS_LOSS -> {
                val mode = audioManager.mode
                val isCall = (mode == AudioManager.MODE_IN_CALL || mode == AudioManager.MODE_IN_COMMUNICATION)
                if (isCall) {
                    if (autoReleaseCallEnabled && !isCallActive) {
                        isCallActive = true
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onCallDetected(isRinging = false)
                    }
                } else {
                    // Permanent media focus loss (YouTube, Spotify, Apple Music, Browser)
                    // Focus loss is an explicit system request from another app — always yield immediately!
                    if (autoReleaseMediaEnabled && !isCallActive) {
                        // Fast microsecond release of USB endpoint to kernel
                        onFastReleaseUsb?.invoke()
                        isMediaActive = true
                        mediaActiveStartTime = SystemClock.uptimeMillis()
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onExternalMediaDetected("YouTube / Media App")
                    }
                }
            }
        }
    }


    init {
        // Mode listener for phone calls (Android 12+)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                audioManager.addOnModeChangedListener(context.mainExecutor) { mode ->
                    Log.i(TAG, "CallAudioHandler: onModeChanged: $mode")
                    handleModeChanged(mode)
                }
            } catch (e: Exception) {
                Log.w(TAG, "CallAudioHandler: Failed to register OnModeChangedListener: ${e.message}")
            }
        }

        // Playback configuration listener to detect when external media starts or stops (Android 8.0+)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            try {
                playbackCallback = object : AudioManager.AudioPlaybackCallback() {
                    override fun onPlaybackConfigChanged(configs: List<AudioPlaybackConfiguration>?) {
                        super.onPlaybackConfigChanged(configs)
                        if (!autoReleaseMediaEnabled || isCallActive) return
                        if (isManuallyReleased?.invoke() == true) return

                        // 1. Identify all currently started external media players
                        val startedExternalConfigs = configs?.filter { isExternalMediaPlaying(it) } ?: emptyList()

                        // 2. An external player is an interruption if it was NOT in the pre-existing baseline
                        val interruptingConfigs = startedExternalConfigs.filter { config ->
                            val piid = getPlayerId(config)
                            !baselineExternalPiids.contains(piid)
                        }

                        for (config in interruptingConfigs) {
                            val piid = getPlayerId(config)
                            if (piid > 0) {
                                interruptingExternalPiids.add(piid)
                            }
                        }

                        // Check if any interrupting player is currently playing
                        val anyInterruptingPlaying = interruptingConfigs.isNotEmpty() || startedExternalConfigs.any { config ->
                            interruptingExternalPiids.contains(getPlayerId(config))
                        }
                        val currentlyPlaying = isPlayerPlaying?.invoke() == true

                        Log.d(TAG, "CallAudioHandler: onPlaybackConfigChanged: totalConfigs=${configs?.size}, startedExternal=${startedExternalConfigs.size}, interrupting=${interruptingConfigs.size}, anyInterruptingPlaying=$anyInterruptingPlaying, isMediaActive=$isMediaActive, playerPlaying=$currentlyPlaying")

                        if (anyInterruptingPlaying) {
                            mainHandler.removeCallbacks(mediaEndedRunnable)

                            if (SystemClock.uptimeMillis() < suppressExternalDetectionUntil) {
                                Log.d(TAG, "CallAudioHandler: onPlaybackConfigChanged start suppressed (startup debounce)")
                                return
                            }

                            if (!isMediaActive) {
                                val activeConfig = interruptingConfigs.firstOrNull() ?: startedExternalConfigs.firstOrNull()
                                val piid = activeConfig?.let { getPlayerId(it) } ?: -1

                                // Check per-piid suppression: this is the same player that just yielded, ignore it
                                val now = SystemClock.uptimeMillis()
                                if (piid == suppressedPiid && now < suppressedPiidUntil) {
                                    val remainMs = suppressedPiidUntil - now
                                    Log.d(TAG, "CallAudioHandler: Ignoring re-trigger from suppressed piid=$piid (${remainMs}ms remain)")
                                    return
                                }

                                Log.i(TAG, "CallAudioHandler: External media STARTED (piid=$piid), releasing USB to Android (playerPlaying=$currentlyPlaying)")
                                // Fast microsecond release of USB endpoint to kernel
                                onFastReleaseUsb?.invoke()
                                // Remember which piid caused the release so we can suppress it after auto-resume
                                suppressedPiid = piid
                                mediaActiveStartTime = SystemClock.uptimeMillis()
                                isMediaActive = true
                                listener.onExternalMediaDetected("YouTube / Media App")
                            }
                        } else if (isMediaActive) {
                            // Adaptive debounce: if YouTube just started (<2s), wait before resuming
                            // to avoid firing during startup glitches. If it was a real session, fire with 350ms debounce.
                            val sessionDuration = SystemClock.uptimeMillis() - mediaActiveStartTime
                            // Allow 350ms for AudioFlinger and ALSA to finish trailing buffers and enter standby
                            val debounce = if (sessionDuration >= REAL_SESSION_THRESHOLD_MS) 350L else STARTUP_GLITCH_DEBOUNCE_MS
                            Log.i(TAG, "CallAudioHandler: External media stopped (sessionDuration=${sessionDuration}ms, debounce=${debounce}ms). Scheduling auto-resume...")
                            mainHandler.removeCallbacks(mediaEndedRunnable)
                            mainHandler.postDelayed(mediaEndedRunnable, debounce)
                        }
                    }
                }
                audioManager.registerAudioPlaybackCallback(playbackCallback!!, mainHandler)
            } catch (e: Exception) {
                Log.w(TAG, "CallAudioHandler: Failed to register AudioPlaybackCallback: ${e.message}")
            }
        }
    }

    private val myUid = context.applicationInfo.uid

    private fun isExternalMediaPlaying(config: AudioPlaybackConfiguration): Boolean {
        // 1. Exclude our own app so our own playback never triggers false positive detection
        try {
            val uidMethod = config.javaClass.getMethod("getClientUid")
            val uid = uidMethod.invoke(config) as? Int ?: -1
            if (uid == myUid) return false
        } catch (e: Exception) {
            if (config.toString().contains("u/pid:$myUid/")) return false
        }

        // 2. Filter out non-media usages
        val usage = config.audioAttributes?.usage ?: 0
        if (usage == AudioAttributes.USAGE_NOTIFICATION ||
            usage == AudioAttributes.USAGE_NOTIFICATION_RINGTONE ||
            usage == AudioAttributes.USAGE_ALARM) {
            return false
        }

        // 3. Detect any active/started external player (strictly STARTED = 2)
        return try {
            val stateMethod = config.javaClass.getMethod("getPlayerState")
            val state = stateMethod.invoke(config) as Int
            state == 2
        } catch (e: Exception) {
            val str = config.toString()
            str.contains("state:started")
        }
    }

    fun handleModeChanged(mode: Int) {
        if (isInternalModeReset) {
            Log.d(TAG, "CallAudioHandler: ignoring internal mode reset: mode=$mode")
            return
        }
        if (!autoReleaseEnabled) return
        when (mode) {
            AudioManager.MODE_RINGTONE -> {
                if (!isCallActive) {
                    isCallActive = true
                    listener.onCallDetected(isRinging = true)
                }
            }
            AudioManager.MODE_IN_CALL,
            AudioManager.MODE_IN_COMMUNICATION -> {
                if (!isCallActive) {
                    isCallActive = true
                    listener.onCallDetected(isRinging = false)
                }
            }
            AudioManager.MODE_NORMAL -> {
                if (isCallActive) {
                    isCallActive = false
                    listener.onCallEnded()
                }
            }
        }
    }

    /**
     * Forces Samsung's audio HAL (audio_hw_proxy_9820) to refresh and re-open /dev/snd/pcmC3D0p
     * after our native driver yields control.
     * 
     * When external media like YouTube begins streaming while our app is releasing USB interfaces,
     * the HAL proxy might encounter a momentary "No such file or directory" error before the kernel
     * finishes re-probing snd-usb-audio (~20ms). By momentarily toggling the audio mode,
     * AudioPolicyManager sends an explicit adev_set_route to audio_hw_primary, forcing
     * audio_hw_proxy_usb to open /dev/snd/pcmC3D0p and establish the audio loopback.
     */
    fun refreshSystemAudioRouting() {
        try {
            isInternalModeReset = true
            Log.i(TAG, "refreshSystemAudioRouting: Triggering HAL routing refresh for USB DAC...")
            audioManager.mode = AudioManager.MODE_IN_COMMUNICATION
            Thread.sleep(80)
            audioManager.mode = AudioManager.MODE_NORMAL
            Log.i(TAG, "refreshSystemAudioRouting: Audio routing refreshed back to MODE_NORMAL")
            mainHandler.postDelayed({
                isInternalModeReset = false
            }, 600)
        } catch (e: Exception) {
            isInternalModeReset = false
            Log.e(TAG, "refreshSystemAudioRouting error: ${e.message}")
        }
    }

    fun requestAudioFocus(): Boolean {
        // NOTE: suppression (suppressExternalDetection / suppressLastReleasedPiid) is set BEFORE
        // the reacquire coroutine in onExternalMediaEnded, and cleared by onPause when the user
        // intentionally switches to another app. Do NOT re-set suppression here.
        return try {
            mainHandler.removeCallbacks(mediaEndedRunnable)
            isMediaActive = false
            snapshotBaselinePlayers()
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                val audioAttributes = AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                    .build()

                val request = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                    .setAudioAttributes(audioAttributes)
                    .setAcceptsDelayedFocusGain(true)
                    .setOnAudioFocusChangeListener(audioFocusListener)
                    .build()

                focusRequest = request
                val res = audioManager.requestAudioFocus(request)
                Log.i(TAG, "CallAudioHandler: requestAudioFocus result: $res")
                res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
            } else {
                @Suppress("DEPRECATION")
                val res = audioManager.requestAudioFocus(
                    audioFocusListener,
                    AudioManager.STREAM_MUSIC,
                    AudioManager.AUDIOFOCUS_GAIN
                )
                res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
            }
        } catch (e: Exception) {
            Log.e(TAG, "CallAudioHandler: Error requesting audio focus: ${e.message}")
            false
        }
    }

    fun abandonAudioFocus() {
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                focusRequest?.let {
                    audioManager.abandonAudioFocusRequest(it)
                    focusRequest = null
                }
            } else {
                @Suppress("DEPRECATION")
                audioManager.abandonAudioFocus(audioFocusListener)
            }
            Log.i(TAG, "CallAudioHandler: audio focus abandoned")
        } catch (e: Exception) {
            Log.e(TAG, "CallAudioHandler: Error abandoning audio focus: ${e.message}")
        }
    }

    fun release() {
        abandonAudioFocus()
        mainHandler.removeCallbacks(mediaEndedRunnable)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            playbackCallback?.let {
                try {
                    audioManager.unregisterAudioPlaybackCallback(it)
                } catch (e: Exception) {}
            }
        }
    }

    fun checkCurrentCallState(): Boolean {
        val mode = audioManager.mode
        return (mode == AudioManager.MODE_RINGTONE ||
                mode == AudioManager.MODE_IN_CALL ||
                mode == AudioManager.MODE_IN_COMMUNICATION)
    }

    fun resetMediaActive() {
        isMediaActive = false
        interruptingExternalPiids.clear()
        mainHandler.removeCallbacks(mediaEndedRunnable)
    }

    fun isCallActive(): Boolean = isCallActive
    fun isMediaActive(): Boolean = isMediaActive
}
