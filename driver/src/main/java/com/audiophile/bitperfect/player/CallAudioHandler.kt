package com.audiophile.bitperfect.player

import android.content.Context
import android.media.AudioAttributes
import android.media.AudioDeviceInfo
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.media.AudioPlaybackConfiguration
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import java.lang.ref.WeakReference
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * Coordinates single AudioFocusRequest ownership between [BitPerfectPlayer] and [CallAudioHandler]
 * so our own focus requests never tear down our own exclusive USB DAC playback.
 */
internal object AudioFocusCoordinator {
    private val playerRefs = CopyOnWriteArrayList<WeakReference<BitPerfectPlayer>>()
    private val handlerRefs = CopyOnWriteArrayList<WeakReference<CallAudioHandler>>()
    @Volatile
    private var lastOwnFocusRequestUptimeMs: Long = 0L

    fun registerPlayer(player: BitPerfectPlayer) {
        playerRefs.removeAll { it.get() == null || it.get() === player }
        playerRefs.add(WeakReference(player))
    }

    fun unregisterPlayer(player: BitPerfectPlayer) {
        playerRefs.removeAll { it.get() == null || it.get() === player }
    }

    fun registerHandler(handler: CallAudioHandler) {
        handlerRefs.removeAll { it.get() == null || it.get() === handler }
        handlerRefs.add(WeakReference(handler))
    }

    fun unregisterHandler(handler: CallAudioHandler) {
        handlerRefs.removeAll { it.get() == null || it.get() === handler }
    }

    fun markOwnFocusRequest() {
        lastOwnFocusRequestUptimeMs = SystemClock.uptimeMillis()
    }

    fun isWithinOwnFocusRequestWindow(
        nowMs: Long = SystemClock.uptimeMillis(),
        windowMs: Long = 2000L
    ): Boolean {
        val last = lastOwnFocusRequestUptimeMs
        return last > 0L && (nowMs - last) in 0L..windowMs
    }

    fun onPlayerRequestingFocus() {
        markOwnFocusRequest()
        for (ref in handlerRefs) {
            val h = ref.get()
            if (h != null) {
                h.extendExternalDetectionSuppression(2500L)
                h.abandonOwnFocusForPlayerDelegation()
            } else {
                handlerRefs.remove(ref)
            }
        }
    }

    fun delegateFocusRequestToPlayer(): Boolean? {
        for (ref in playerRefs) {
            val p = ref.get()
            if (p != null) {
                markOwnFocusRequest()
                return p.requestFocusFromCoordinator()
            } else {
                playerRefs.remove(ref)
            }
        }
        return null
    }
}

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
        private const val REAL_SESSION_THRESHOLD_MS = 2000L
        private const val STARTUP_GLITCH_DEBOUNCE_MS = 2000L
        private const val INTERNAL_MODE_RESET_CLEAR_MS = 150L
        private val PIID_REGEX = Regex("""\bpiid:(\d+)\b""")
        private val UPID_REGEX = Regex("""\bu/pid:\s*(\d+)/(\d+)\b""")
        private val UID_REGEX = Regex("""\buid:\s*(\d+)\b""")
        private val PID_REGEX = Regex("""\bpid:\s*(\d+)\b""")
        private val STARTED_REGEX = Regex("""\bstate:started\b""")
    }

    private val myUid = context.applicationInfo.uid
    private val myPid = android.os.Process.myPid()

    private val audioManager = context.getSystemService(Context.AUDIO_SERVICE) as AudioManager
    private val focusLock = Any()
    private var focusRequest: AudioFocusRequest? = null
    private val mainHandler = Handler(Looper.getMainLooper())

    private val isCallActive = AtomicBoolean(false)
    @Volatile
    private var isMediaActive = false

    @Volatile
    var autoReleaseCallEnabled: Boolean = true
    @Volatile
    var autoReleaseMediaEnabled: Boolean = true
    @Volatile
    var autoResumeEnabled: Boolean = true
    @Volatile
    var usePhoneMicInCallsEnabled: Boolean = false
    @Volatile
    var isPlayerPlaying: (() -> Boolean)? = null
    @Volatile
    var isHoldingDac: (() -> Boolean)? = null
    @Volatile
    var isManuallyReleased: (() -> Boolean)? = null
    @Volatile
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

    /** Most recent piid that triggered a DAC release (kept for backwards compatibility). */
    @Volatile
    private var suppressedPiid = -1
    private val suppressedPiids = ConcurrentHashMap<Int, Long>()

    /** Internal flag to avoid triggering call detection when refreshing audio HAL routing. */
    @Volatile
    var isInternalModeReset = false
    private val routingRefreshInFlight = AtomicBoolean(false)
    private val routingRefreshGen = AtomicLong(0L)
    @Volatile
    private var routingRefreshThread: Thread? = null
    @Volatile
    private var sawRealCallSinceRefresh = false
    @Volatile
    private var deferredCallRecheck = false
    @Volatile
    private var isReleased = false

    // Cached best-effort reflection handles for hidden AudioPlaybackConfiguration getters
    private val getPlayerIdMethod = runCatching {
        AudioPlaybackConfiguration::class.java.getMethod("getPlayerInterfaceId")
    }.getOrNull()
    private val getClientUidMethod = runCatching {
        AudioPlaybackConfiguration::class.java.getMethod("getClientUid")
    }.getOrNull()
    private val getClientPidMethod = runCatching {
        AudioPlaybackConfiguration::class.java.getMethod("getClientPid")
    }.getOrNull()
    private val getPlayerStateMethod = runCatching {
        AudioPlaybackConfiguration::class.java.getMethod("getPlayerState")
    }.getOrNull()

    fun suppressExternalDetection(durationMs: Long = 1500L) {
        suppressExternalDetectionUntil = SystemClock.uptimeMillis() + durationMs
    }

    internal fun extendExternalDetectionSuppression(durationMs: Long) {
        val target = SystemClock.uptimeMillis() + durationMs
        if (target > suppressExternalDetectionUntil) {
            suppressExternalDetectionUntil = target
        }
    }

    internal fun abandonOwnFocusForPlayerDelegation() {
        val req = synchronized(focusLock) {
            focusRequest.also { focusRequest = null }
        } ?: return
        try {
            audioManager.abandonAudioFocusRequest(req)
            Log.d(TAG, "CallAudioHandler: yielded duplicate focus request to BitPerfectPlayer")
        } catch (e: Exception) {
            Log.w(TAG, "CallAudioHandler: abandonOwnFocusForPlayerDelegation error: ${e.message}")
        }
    }

    /** After an auto-resume, suppress the specific piid of the player that caused the release. */
    fun suppressLastReleasedPiid(piid: Int, durationMs: Long = 3000L) {
        if (piid > 0) {
            suppressedPiid = piid
            suppressedPiids[piid] = SystemClock.uptimeMillis() + durationMs
            Log.i(TAG, "CallAudioHandler: Suppressing piid=$piid for ${durationMs}ms after auto-resume")
        }
    }

    private fun isPiidSuppressed(piid: Int, nowMs: Long): Boolean {
        if (piid <= 0) return false
        val expiry = suppressedPiids[piid] ?: return false
        return if (nowMs < expiry) {
            true
        } else {
            suppressedPiids.remove(piid, expiry)
            false
        }
    }

    /** Clear piid suppression — call when the user intentionally leaves the app (onPause). */
    fun clearPiidSuppression() {
        suppressedPiid = -1
        suppressedPiids.clear()
        suppressExternalDetectionUntil = 0L
        Log.d(TAG, "CallAudioHandler: piid + global suppression cleared (app went to background)")
    }

    /** Returns the piid of the last external player that triggered a DAC release. */
    fun getLastReleasedPiid(): Int = suppressedPiid

    /**
     * PIIDs of external players that were ALREADY started before BitPerfect began playback
     * or requested audio focus.
     */
    private val baselineExternalPiids = ConcurrentHashMap.newKeySet<Int>()

    /**
     * PIIDs of external players that were detected as active interruptions.
     */
    private val interruptingExternalPiids = ConcurrentHashMap.newKeySet<Int>()

    /**
     * Snapshots external players currently in state:started so they are recognized as pre-existing
     * baseline rather than new interruptions.
     */
    fun snapshotBaselinePlayers() {
        mainHandler.removeCallbacks(mediaEndedRunnable)
        isMediaActive = false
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

    private fun getPlayerId(config: AudioPlaybackConfiguration): Int {
        getPlayerIdMethod?.let { method ->
            try {
                val id = (method.invoke(config) as? Number)?.toInt()
                if (id != null && id > 0) return id
            } catch (_: Exception) {
            }
        }
        val match = PIID_REGEX.find(config.toString())
        return match?.groupValues?.get(1)?.toIntOrNull() ?: -1
    }

    private val mediaEndedRunnable = Runnable {
        if (isMediaActive && !isCallActive.get()) {
            Log.i(TAG, "CallAudioHandler: External media stopped (debounce elapsed). Triggering onExternalMediaEnded.")
            isMediaActive = false
            interruptingExternalPiids.clear()
            if (suppressedPiid > 0) {
                suppressedPiids[suppressedPiid] = SystemClock.uptimeMillis() + 4000L
            }
            suppressExternalDetectionUntil = SystemClock.uptimeMillis() + 2500L
            snapshotBaselinePlayers()
            listener.onExternalMediaEnded()
        }
    }

    @Volatile
    private var playbackCallback: AudioManager.AudioPlaybackCallback? = null
    @Volatile
    private var modeChangedListener: AudioManager.OnModeChangedListener? = null
    @Volatile
    private var communicationDeviceListener: AudioManager.OnCommunicationDeviceChangedListener? = null
    @Volatile
    private var lastPhoneMicEnforceMs = 0L
    @Volatile
    private var isEnforcingPhoneMic = false
    private val phoneMicEnforceRunnable = Runnable { enforcePhoneMicRouting("delayed_check") }
    private val phoneMicFollowUpRunnable = Runnable { enforcePhoneMicRouting("followup_check") }
    private val clearEnforcingPhoneMicRunnable = Runnable { isEnforcingPhoneMic = false }
    private val clearInternalModeResetRunnable = Runnable {
        isInternalModeReset = false
        val currentMode = audioManager.mode
        if (currentMode == AudioManager.MODE_RINGTONE ||
            currentMode == AudioManager.MODE_IN_CALL ||
            currentMode == AudioManager.MODE_IN_COMMUNICATION
        ) {
            deferredCallRecheck = false
            handleModeChanged(currentMode)
        } else {
            deferredCallRecheck = false
            if (currentMode == AudioManager.MODE_NORMAL && isCallActive.compareAndSet(true, false)) {
                clearPhoneMicRouting()
                snapshotBaselinePlayers()
                listener.onCallEnded()
            }
        }
    }

    private fun isExternalMediaSuppressed(nowMs: Long = SystemClock.uptimeMillis()): Boolean {
        return BitPerfectService.isCarModeActive ||
            nowMs < suppressExternalDetectionUntil ||
            AudioFocusCoordinator.isWithinOwnFocusRequestWindow(nowMs)
    }

    private fun isRealCallMode(mode: Int): Boolean {
        if (mode == AudioManager.MODE_RINGTONE || mode == AudioManager.MODE_IN_CALL) return true
        if (mode == AudioManager.MODE_IN_COMMUNICATION) {
            // Do not mistake our own HAL routing refresh pulse for a real VoIP call.
            if (isInternalModeReset && routingRefreshInFlight.get()) {
                deferredCallRecheck = true
                return false
            }
            return true
        }
        return false
    }

    private val audioFocusListener = AudioManager.OnAudioFocusChangeListener { focusChange ->
        val mode = audioManager.mode
        val nowMs = SystemClock.uptimeMillis()
        Log.i(TAG, "CallAudioHandler: onAudioFocusChange: $focusChange, mode: $mode")
        when (focusChange) {
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT -> {
                val isCall = isRealCallMode(mode)
                if (isCall) {
                    sawRealCallSinceRefresh = true
                    if (autoReleaseCallEnabled && isCallActive.compareAndSet(false, true)) {
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onCallDetected(isRinging = (mode == AudioManager.MODE_RINGTONE))
                    }
                    if (mode == AudioManager.MODE_IN_CALL || mode == AudioManager.MODE_IN_COMMUNICATION) {
                        schedulePhoneMicEnforcement()
                    }
                } else {
                    if (isExternalMediaSuppressed(nowMs)) {
                        Log.d(TAG, "CallAudioHandler: Ignoring AUDIOFOCUS_LOSS_TRANSIENT (suppressed/carMode/ownFocus)")
                        return@OnAudioFocusChangeListener
                    }
                    if (autoReleaseMediaEnabled && !isCallActive.get() && !isMediaActive &&
                        isManuallyReleased?.invoke() != true &&
                        (isPlayerPlaying?.invoke() == true || isHoldingDac?.invoke() == true)
                    ) {
                        isMediaActive = true
                        mediaActiveStartTime = nowMs
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onExternalMediaDetected("Transient Video / Reels")
                    }
                }
            }
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
                // Only treat ducking as an interruption if an actual call mode is active;
                // never tear down the exclusive USB DAC for short notifications or GPS prompts.
                val isCall = isRealCallMode(mode)
                if (isCall) {
                    sawRealCallSinceRefresh = true
                    if (autoReleaseCallEnabled && isCallActive.compareAndSet(false, true)) {
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onCallDetected(isRinging = (mode == AudioManager.MODE_RINGTONE))
                    }
                    if (mode == AudioManager.MODE_IN_CALL || mode == AudioManager.MODE_IN_COMMUNICATION) {
                        schedulePhoneMicEnforcement()
                    }
                } else {
                    Log.d(TAG, "CallAudioHandler: Ignoring non-call AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK")
                }
            }
            AudioManager.AUDIOFOCUS_GAIN -> {
                if (isCallActive.get()) {
                    if (!checkCurrentCallState()) {
                        if (isCallActive.compareAndSet(true, false)) {
                            clearPhoneMicRouting()
                            snapshotBaselinePlayers()
                            listener.onCallEnded()
                        }
                    } else {
                        Log.d(TAG, "CallAudioHandler: AUDIOFOCUS_GAIN while still in call mode $mode; keeping call active")
                    }
                } else if (isMediaActive) {
                    mainHandler.removeCallbacks(mediaEndedRunnable)
                    isMediaActive = false
                    interruptingExternalPiids.clear()
                    snapshotBaselinePlayers()
                    listener.onExternalMediaEnded()
                }
            }
            AudioManager.AUDIOFOCUS_LOSS -> {
                val isCall = isRealCallMode(mode)
                if (isCall) {
                    sawRealCallSinceRefresh = true
                    if (autoReleaseCallEnabled && isCallActive.compareAndSet(false, true)) {
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onCallDetected(isRinging = (mode == AudioManager.MODE_RINGTONE))
                    }
                    if (mode == AudioManager.MODE_IN_CALL || mode == AudioManager.MODE_IN_COMMUNICATION) {
                        schedulePhoneMicEnforcement()
                    }
                } else {
                    if (isExternalMediaSuppressed(nowMs)) {
                        Log.d(TAG, "CallAudioHandler: Ignoring AUDIOFOCUS_LOSS (suppressed/carMode/ownFocus)")
                        return@OnAudioFocusChangeListener
                    }
                    if (autoReleaseMediaEnabled && !isCallActive.get() && !isMediaActive &&
                        isManuallyReleased?.invoke() != true &&
                        (isPlayerPlaying?.invoke() == true || isHoldingDac?.invoke() == true)
                    ) {
                        onFastReleaseUsb?.invoke()
                        isMediaActive = true
                        mediaActiveStartTime = nowMs
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        listener.onExternalMediaDetected("YouTube / Media App")
                    }
                }
            }
        }
    }

    init {
        AudioFocusCoordinator.registerHandler(this)
        snapshotBaselinePlayers()
        // Mode listener for phone calls (Android 12+)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                val ml = AudioManager.OnModeChangedListener { mode ->
                    Log.i(TAG, "CallAudioHandler: onModeChanged: $mode")
                    handleModeChanged(mode)
                }
                modeChangedListener = ml
                audioManager.addOnModeChangedListener(context.mainExecutor, ml)
            } catch (e: Exception) {
                Log.w(TAG, "CallAudioHandler: Failed to register OnModeChangedListener: ${e.message}")
            }
            try {
                val cdl = AudioManager.OnCommunicationDeviceChangedListener { device ->
                    if (!usePhoneMicInCallsEnabled || isEnforcingPhoneMic) return@OnCommunicationDeviceChangedListener
                    if (device != null && isUsbOrWiredCommunicationDevice(device.type)) {
                        Log.i(TAG, "CallAudioHandler: communicationDevice switched to USB/wired (${device.type}); checking phone mic preference")
                        enforcePhoneMicRouting("comm_device_changed")
                    }
                }
                communicationDeviceListener = cdl
                audioManager.addOnCommunicationDeviceChangedListener(context.mainExecutor, cdl)
            } catch (e: Exception) {
                Log.w(TAG, "CallAudioHandler: Failed to register OnCommunicationDeviceChangedListener: ${e.message}")
            }
        }

        // Playback configuration listener to detect when external media starts or stops (API 26+)
        try {
            val cb = object : AudioManager.AudioPlaybackCallback() {
                override fun onPlaybackConfigChanged(configs: List<AudioPlaybackConfiguration>?) {
                    super.onPlaybackConfigChanged(configs)
                    if (BitPerfectService.isCarModeActive || !autoReleaseMediaEnabled || isCallActive.get()) return
                    if (isManuallyReleased?.invoke() == true) return
                    if (isHoldingDac?.invoke() != true && isPlayerPlaying?.invoke() != true && !isMediaActive) return

                    // 1. Identify all currently started external media players
                    val startedExternalConfigs = configs?.filter { isExternalMediaPlaying(it) } ?: emptyList()

                    // 2. An external player is an interruption only if it has a valid piid (> 0),
                    //    was NOT in the pre-existing baseline, and is not currently suppressed.
                    val nowMs = SystemClock.uptimeMillis()
                    val interruptingConfigs = startedExternalConfigs.filter { config ->
                        val piid = getPlayerId(config)
                        piid > 0 && !baselineExternalPiids.contains(piid) && !isPiidSuppressed(piid, nowMs)
                    }

                    for (config in interruptingConfigs) {
                        val piid = getPlayerId(config)
                        if (piid > 0) {
                            interruptingExternalPiids.add(piid)
                        }
                    }

                    // Check if any interrupting player is currently playing
                    val anyInterruptingPlaying = interruptingConfigs.isNotEmpty() || startedExternalConfigs.any { config ->
                        val piid = getPlayerId(config)
                        piid > 0 && interruptingExternalPiids.contains(piid)
                    }
                    val currentlyPlaying = isPlayerPlaying?.invoke() == true
                    val holdingDac = isHoldingDac?.invoke() == true

                    Log.d(TAG, "CallAudioHandler: onPlaybackConfigChanged: totalConfigs=${configs?.size}, startedExternal=${startedExternalConfigs.size}, interrupting=${interruptingConfigs.size}, anyInterruptingPlaying=$anyInterruptingPlaying, isMediaActive=$isMediaActive, playerPlaying=$currentlyPlaying, holdingDac=$holdingDac")

                    if (anyInterruptingPlaying) {
                        mainHandler.removeCallbacks(mediaEndedRunnable)

                        if (nowMs < suppressExternalDetectionUntil) {
                            Log.d(TAG, "CallAudioHandler: onPlaybackConfigChanged start suppressed (startup debounce)")
                            return
                        }

                        if (!currentlyPlaying && !holdingDac) {
                            Log.d(TAG, "CallAudioHandler: external player active but BitPerfect is not holding DAC, ignoring")
                            return
                        }

                        if (!isMediaActive) {
                            val activeConfig = interruptingConfigs.firstOrNull() ?: return
                            val piid = getPlayerId(activeConfig)
                            if (piid <= 0) return

                            if (isPiidSuppressed(piid, nowMs)) {
                                val remainMs = (suppressedPiids[piid] ?: nowMs) - nowMs
                                Log.d(TAG, "CallAudioHandler: Ignoring re-trigger from suppressed piid=$piid (${remainMs}ms remain)")
                                return
                            }

                            Log.i(TAG, "CallAudioHandler: External media STARTED (piid=$piid), releasing USB to Android (playerPlaying=$currentlyPlaying)")
                            onFastReleaseUsb?.invoke()
                            suppressedPiid = piid
                            mediaActiveStartTime = nowMs
                            isMediaActive = true
                            listener.onExternalMediaDetected("YouTube / Media App")
                        }
                    } else if (isMediaActive) {
                        val sessionDuration = nowMs - mediaActiveStartTime
                        val debounce = if (sessionDuration >= REAL_SESSION_THRESHOLD_MS) 350L else STARTUP_GLITCH_DEBOUNCE_MS
                        Log.i(TAG, "CallAudioHandler: External media stopped (sessionDuration=${sessionDuration}ms, debounce=${debounce}ms). Scheduling auto-resume...")
                        mainHandler.removeCallbacks(mediaEndedRunnable)
                        mainHandler.postDelayed(mediaEndedRunnable, debounce)
                    }
                }
            }
            playbackCallback = cb
            audioManager.registerAudioPlaybackCallback(cb, mainHandler)
        } catch (e: Exception) {
            Log.w(TAG, "CallAudioHandler: Failed to register AudioPlaybackCallback: ${e.message}")
        }
    }

    private fun isExternalMediaPlaying(config: AudioPlaybackConfiguration): Boolean {
        // 1. Exclude our own app by UID and PID using bounded exact ID matching
        val str = config.toString()
        UPID_REGEX.find(str)?.let { m ->
            val u = m.groupValues[1].toIntOrNull()
            val p = m.groupValues[2].toIntOrNull()
            if (u == myUid || p == myPid) return false
        }
        UID_REGEX.find(str)?.let { m ->
            if (m.groupValues[1].toIntOrNull() == myUid) return false
        }
        PID_REGEX.find(str)?.let { m ->
            if (m.groupValues[1].toIntOrNull() == myPid) return false
        }

        getClientUidMethod?.let { method ->
            try {
                val uid = (method.invoke(config) as? Number)?.toInt() ?: -1
                if (uid == myUid) return false
            } catch (_: Exception) {
            }
        }
        getClientPidMethod?.let { method ->
            try {
                val pid = (method.invoke(config) as? Number)?.toInt() ?: -1
                if (pid == myPid) return false
            } catch (_: Exception) {
            }
        }

        // 2. Filter out non-media usages (do not tear down exclusive USB DAC for brief prompts/nav/assistant).
        val usage = config.audioAttributes?.usage ?: 0
        if (usage == AudioAttributes.USAGE_NOTIFICATION ||
            usage == AudioAttributes.USAGE_NOTIFICATION_RINGTONE ||
            usage == AudioAttributes.USAGE_ALARM ||
            usage == AudioAttributes.USAGE_ASSISTANCE_SONIFICATION ||
            usage == AudioAttributes.USAGE_ASSISTANCE_ACCESSIBILITY ||
            usage == AudioAttributes.USAGE_ASSISTANCE_NAVIGATION_GUIDANCE ||
            usage == AudioAttributes.USAGE_ASSISTANT) {
            return false
        }

        // 3. Detect any active/started external player (strictly STARTED = 2)
        getPlayerStateMethod?.let { method ->
            try {
                val state = (method.invoke(config) as? Number)?.toInt()
                if (state != null) return state == 2
            } catch (_: Exception) {
            }
        }
        return STARTED_REGEX.containsMatchIn(str)
    }

    fun handleModeChanged(mode: Int) {
        // Never suppress real telephony calls (MODE_RINGTONE / MODE_IN_CALL) or real VoIP calls
        // after our brief routing pulse has reverted.
        if (isInternalModeReset) {
            if (mode == AudioManager.MODE_NORMAL && !isCallActive.get()) {
                Log.d(TAG, "CallAudioHandler: ignoring internal mode reset: mode=$mode")
                return
            }
            if (mode == AudioManager.MODE_IN_COMMUNICATION && routingRefreshInFlight.get()) {
                deferredCallRecheck = true
                Log.d(TAG, "CallAudioHandler: deferring MODE_IN_COMMUNICATION check until internal routing pulse ends")
                return
            }
        }
        when (mode) {
            AudioManager.MODE_IN_CALL,
            AudioManager.MODE_IN_COMMUNICATION -> {
                sawRealCallSinceRefresh = true
                schedulePhoneMicEnforcement()
            }
            AudioManager.MODE_NORMAL -> {
                clearPhoneMicRouting()
                if (isCallActive.compareAndSet(true, false)) {
                    snapshotBaselinePlayers()
                    listener.onCallEnded()
                }
                return
            }
        }
        if (!autoReleaseEnabled) return
        when (mode) {
            AudioManager.MODE_RINGTONE -> {
                sawRealCallSinceRefresh = true
                if (isCallActive.compareAndSet(false, true)) {
                    mainHandler.removeCallbacks(mediaEndedRunnable)
                    listener.onCallDetected(isRinging = true)
                }
            }
            AudioManager.MODE_IN_CALL,
            AudioManager.MODE_IN_COMMUNICATION -> {
                sawRealCallSinceRefresh = true
                if (isCallActive.compareAndSet(false, true)) {
                    mainHandler.removeCallbacks(mediaEndedRunnable)
                    listener.onCallDetected(isRinging = false)
                }
            }
        }
    }

    private fun isUsbOrWiredCommunicationDevice(type: Int): Boolean {
        return type == AudioDeviceInfo.TYPE_USB_HEADSET ||
            type == AudioDeviceInfo.TYPE_USB_DEVICE ||
            type == AudioDeviceInfo.TYPE_WIRED_HEADSET ||
            type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES
    }

    fun applyUsePhoneMicInCallsNow() {
        if (usePhoneMicInCallsEnabled) {
            enforcePhoneMicRouting("user_toggle", force = true)
        } else {
            clearPhoneMicRouting()
        }
    }

    private fun schedulePhoneMicEnforcement() {
        if (!usePhoneMicInCallsEnabled) return
        enforcePhoneMicRouting("call_mode")
        mainHandler.removeCallbacks(phoneMicEnforceRunnable)
        mainHandler.removeCallbacks(phoneMicFollowUpRunnable)
        mainHandler.postDelayed(phoneMicEnforceRunnable, 250L)
        mainHandler.postDelayed(phoneMicFollowUpRunnable, 850L)
    }

    private fun enforcePhoneMicRouting(reason: String, force: Boolean = false) {
        if (!usePhoneMicInCallsEnabled) return
        val mode = audioManager.mode
        if (mode != AudioManager.MODE_IN_CALL && mode != AudioManager.MODE_IN_COMMUNICATION) return
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S) {
            Log.d(TAG, "CallAudioHandler: enforcePhoneMicRouting requires Android 12+ (API 31)")
            return
        }
        try {
            val current = audioManager.communicationDevice
            @Suppress("DEPRECATION")
            val speakerOn = audioManager.isSpeakerphoneOn
            if (speakerOn || current?.type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER) {
                return
            }
            if (current?.type == AudioDeviceInfo.TYPE_BUILTIN_EARPIECE) {
                return
            }
            if (!force && current != null && !isUsbOrWiredCommunicationDevice(current.type)) {
                return
            }
            val now = SystemClock.uptimeMillis()
            if (!force && (now - lastPhoneMicEnforceMs) < 350L) return
            val earpiece = audioManager.availableCommunicationDevices.firstOrNull {
                it.type == AudioDeviceInfo.TYPE_BUILTIN_EARPIECE
            } ?: return
            lastPhoneMicEnforceMs = now
            isEnforcingPhoneMic = true
            val ok = audioManager.setCommunicationDevice(earpiece)
            Log.i(TAG, "CallAudioHandler: enforcePhoneMicRouting($reason) -> setCommunicationDevice(BUILTIN_EARPIECE) ok=$ok (prevType=${current?.type})")
            mainHandler.removeCallbacks(clearEnforcingPhoneMicRunnable)
            mainHandler.postDelayed(clearEnforcingPhoneMicRunnable, 250L)
        } catch (e: Exception) {
            isEnforcingPhoneMic = false
            Log.w(TAG, "CallAudioHandler: enforcePhoneMicRouting error: ${e.message}")
        }
    }

    fun clearPhoneMicRouting() {
        mainHandler.removeCallbacks(phoneMicEnforceRunnable)
        mainHandler.removeCallbacks(phoneMicFollowUpRunnable)
        mainHandler.removeCallbacks(clearEnforcingPhoneMicRunnable)
        isEnforcingPhoneMic = false
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                if (audioManager.communicationDevice?.type == AudioDeviceInfo.TYPE_BUILTIN_EARPIECE) {
                    audioManager.clearCommunicationDevice()
                    Log.i(TAG, "CallAudioHandler: cleared forced BUILTIN_EARPIECE communication device")
                }
            } catch (e: Exception) {
                Log.w(TAG, "CallAudioHandler: clearCommunicationDevice error: ${e.message}")
            }
        }
    }

    /**
     * Triggers an off-main-thread HAL routing refresh so snd-usb-audio re-opens cleanly after
     * exclusive USB control is released. Never overrides a real active call mode.
     */
    fun refreshSystemAudioRouting() {
        if (isReleased) return
        if (Looper.myLooper() == Looper.getMainLooper()) {
            Thread({ refreshSystemAudioRoutingInternal() }, "BitPerfectHalRefresh").start()
            return
        }
        refreshSystemAudioRoutingInternal()
    }

    private fun refreshSystemAudioRoutingInternal() {
        if (isReleased || BitPerfectService.isCarModeActive || checkCurrentCallState() || isCallActive.get()) {
            Log.i(TAG, "refreshSystemAudioRouting: skipped while call audio mode (${audioManager.mode}), car mode, or released")
            return
        }
        if (!routingRefreshInFlight.compareAndSet(false, true)) return
        val myGen = routingRefreshGen.incrementAndGet()
        routingRefreshThread = Thread.currentThread()
        sawRealCallSinceRefresh = false
        deferredCallRecheck = false
        var switchedToComm = false
        try {
            mainHandler.removeCallbacks(clearInternalModeResetRunnable)
            isInternalModeReset = true
            Log.i(TAG, "refreshSystemAudioRouting: Triggering HAL routing refresh for USB DAC...")
            if (isReleased || myGen != routingRefreshGen.get() || audioManager.mode != AudioManager.MODE_NORMAL ||
                isCallActive.get() || sawRealCallSinceRefresh
            ) {
                isInternalModeReset = false
                return
            }
            audioManager.mode = AudioManager.MODE_IN_COMMUNICATION
            switchedToComm = true
            Thread.sleep(60)
            // Only revert to MODE_NORMAL if not cancelled and no call took over in the meantime.
            if (!isReleased && myGen == routingRefreshGen.get() &&
                audioManager.mode == AudioManager.MODE_IN_COMMUNICATION &&
                !isCallActive.get() && !sawRealCallSinceRefresh
            ) {
                audioManager.mode = AudioManager.MODE_NORMAL
                Log.i(TAG, "refreshSystemAudioRouting: Audio routing refreshed back to MODE_NORMAL")
            }
            if (!isReleased && myGen == routingRefreshGen.get()) {
                mainHandler.postDelayed(clearInternalModeResetRunnable, INTERNAL_MODE_RESET_CLEAR_MS)
            } else {
                isInternalModeReset = false
            }
        } catch (_: InterruptedException) {
            if (switchedToComm && audioManager.mode == AudioManager.MODE_IN_COMMUNICATION &&
                !isCallActive.get() && !sawRealCallSinceRefresh
            ) {
                try {
                    audioManager.mode = AudioManager.MODE_NORMAL
                } catch (_: Exception) {}
            }
            isInternalModeReset = false
            deferredCallRecheck = false
            Thread.currentThread().interrupt()
        } catch (e: Exception) {
            isInternalModeReset = false
            deferredCallRecheck = false
            Log.e(TAG, "refreshSystemAudioRouting error: ${e.message}")
        } finally {
            if (routingRefreshThread === Thread.currentThread()) {
                routingRefreshThread = null
            }
            routingRefreshInFlight.set(false)
        }
    }

    fun requestAudioFocus(): Boolean {
        return try {
            mainHandler.removeCallbacks(mediaEndedRunnable)
            isMediaActive = false
            extendExternalDetectionSuppression(2500L)
            snapshotBaselinePlayers()

            // Delegate to BitPerfectPlayer when registered so only ONE AudioFocusRequest exists in the process.
            val delegated = AudioFocusCoordinator.delegateFocusRequestToPlayer()
            if (delegated != null) {
                Log.i(TAG, "CallAudioHandler: delegated requestAudioFocus to BitPerfectPlayer -> $delegated")
                return delegated
            }

            AudioFocusCoordinator.markOwnFocusRequest()
            val audioAttributes = AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                .build()

            val request = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(audioAttributes)
                .setAcceptsDelayedFocusGain(true)
                .setOnAudioFocusChangeListener(audioFocusListener, mainHandler)
                .build()

            synchronized(focusLock) {
                focusRequest = request
            }
            val res = audioManager.requestAudioFocus(request)
            Log.i(TAG, "CallAudioHandler: requestAudioFocus result: $res")
            res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
        } catch (e: Exception) {
            Log.e(TAG, "CallAudioHandler: Error requesting audio focus: ${e.message}")
            false
        }
    }

    fun abandonAudioFocus() {
        val req = synchronized(focusLock) {
            focusRequest.also { focusRequest = null }
        } ?: return
        try {
            audioManager.abandonAudioFocusRequest(req)
            Log.i(TAG, "CallAudioHandler: audio focus abandoned")
        } catch (e: Exception) {
            Log.e(TAG, "CallAudioHandler: Error abandoning audio focus: ${e.message}")
        }
    }

    fun release() {
        isReleased = true
        AudioFocusCoordinator.unregisterHandler(this)
        routingRefreshGen.incrementAndGet()
        routingRefreshThread?.interrupt()
        abandonAudioFocus()
        clearPhoneMicRouting()
        mainHandler.removeCallbacks(mediaEndedRunnable)
        mainHandler.removeCallbacks(phoneMicEnforceRunnable)
        mainHandler.removeCallbacks(phoneMicFollowUpRunnable)
        mainHandler.removeCallbacks(clearEnforcingPhoneMicRunnable)
        mainHandler.removeCallbacks(clearInternalModeResetRunnable)
        isInternalModeReset = false
        deferredCallRecheck = false
        suppressedPiids.clear()
        baselineExternalPiids.clear()
        interruptingExternalPiids.clear()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            modeChangedListener?.let {
                try {
                    audioManager.removeOnModeChangedListener(it)
                } catch (_: Exception) {}
            }
            modeChangedListener = null
            communicationDeviceListener?.let {
                try {
                    audioManager.removeOnCommunicationDeviceChangedListener(it)
                } catch (_: Exception) {}
            }
            communicationDeviceListener = null
        }
        playbackCallback?.let {
            try {
                audioManager.unregisterAudioPlaybackCallback(it)
            } catch (_: Exception) {}
        }
        playbackCallback = null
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

    fun isCallActive(): Boolean = isCallActive.get()
    fun isMediaActive(): Boolean = isMediaActive
}
