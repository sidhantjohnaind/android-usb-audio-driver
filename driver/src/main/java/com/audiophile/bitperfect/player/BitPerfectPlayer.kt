package com.audiophile.bitperfect.player

import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.media.MediaMetadataRetriever
import android.media.MediaPlayer
import android.media.audiofx.Equalizer
import android.net.Uri
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.ParcelFileDescriptor
import android.os.SystemClock
import com.audiophile.bitperfect.usb.DriverTelemetry
import com.audiophile.bitperfect.usb.UsbAudioDriver
import com.audiophile.bitperfect.usb.UsbDacDevice
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.TimeoutCancellationException
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeout
import kotlinx.coroutines.withTimeoutOrNull
import java.io.File
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import kotlin.coroutines.coroutineContext

class BitPerfectPlayer(private val driver: UsbAudioDriver) {

    companion object {
        private const val TAG = "BitPerfectDriver"
        private const val MAX_DECODED_WAV_BYTES = 250_000_000L
        private const val ENCODING_PCM_24BIT_PACKED_COMPAT = 21
        private const val ENCODING_PCM_32BIT_COMPAT = 22
        private val DSD_ARTIST_REGEX = Regex("""^DSD(64|128|256|512)\b""", RegexOption.IGNORE_CASE)
    }

    private val _playbackState = MutableStateFlow(PlaybackState())
    val playbackState: StateFlow<PlaybackState> = _playbackState.asStateFlow()

    @Volatile
    private var currentDac: UsbDacDevice? = null
    @Volatile
    var isExclusiveMode: Boolean = true
        private set
    @Volatile
    var bufferPreset: Int = 1
        private set
    private val sharedPlayerLock = Any()
    @Volatile
    private var sharedMediaPlayer: MediaPlayer? = null
    @Volatile
    private var sharedEqualizer: Equalizer? = null
    private val sharedPcmIoLock = Any()
    @Volatile
    private var sharedPcmHandle: Long = 0L
    @Volatile
    private var sharedAudioTrack: AudioTrack? = null
    @Volatile
    private var sharedPcmJob: Job? = null
    @Volatile
    private var sharedPcmSampleRate: Int = 44100
    @Volatile
    private var sharedPcmChannels: Int = 2
    @Volatile
    private var sharedPcmTotalFrames: Long = 0L
    private val sharedPcmGen = AtomicLong(0L)
    private val sharedPcmSeekGen = AtomicLong(0L)
    private val sharedPcmSeekBaseFrame = AtomicLong(0L)
    private val sharedPcmHeadBase = AtomicLong(0L)
    private val sharedPcmCurrentFrame = AtomicLong(0L)
    private val sharedPcmPaused = AtomicBoolean(false)
    @Volatile
    private var lastSharedSeekElapsedMs: Long = 0L
    @Volatile
    private var lastSharedSeekTargetMs: Long = 0L
    private val playbackEpoch = AtomicLong(0L)
    private val tempFileSeq = AtomicLong(0L)
    private val hwVolumeSeq = AtomicLong(0L)
    private val swVolumeSeq = AtomicLong(0L)
    private val seekSeq = AtomicLong(0L)
    private val repeatSeq = AtomicLong(0L)
    private val speedSeq = AtomicLong(0L)
    private val bufferPresetSeq = AtomicLong(0L)
    private val keepDacOnSeq = AtomicLong(0L)
    private val persistHwVolSeq = AtomicLong(0L)
    private val crossfeedSeq = AtomicLong(0L)
    private val replayGainSeq = AtomicLong(0L)
    private val peqSeq = AtomicLong(0L)
    private val convolverSeq = AtomicLong(0L)
    private val crossfadeSeq = AtomicLong(0L)
    private val eqEnabledSeq = AtomicLong(0L)
    private val eqBandsSeq = AtomicLong(0L)
    private val balanceSeq = AtomicLong(0L)
    private val cutoffSeq = AtomicLong(0L)
    @Volatile
    private var isReleased: Boolean = false
    private val tempFileLock = Any()
    private val activeTempWavFiles = HashSet<File>()
    @Volatile
    private var currentUri: Uri? = null
    @Volatile
    private var currentPath: String? = null
    @Volatile
    private var appContext: Context? = null
    @Volatile
    private var isNativeStreamLoaded: Boolean = false
    @Volatile
    private var decodedTempWavFile: File? = null
    @Volatile
    private var queuedTempWavFile: File? = null

    private val focusLock = Any()
    private val focusHandler = Handler(Looper.getMainLooper())
    private var audioFocusRequest: AudioFocusRequest? = null
    @Volatile
    private var hasAudioFocus: Boolean = false
    @Volatile
    private var pausedByFocusLoss: Boolean = false
    @Volatile
    private var focusDuckFactor: Float = 1.0f

    private val audioFocusChangeListener = AudioManager.OnAudioFocusChangeListener { focusChange ->
        when (focusChange) {
            AudioManager.AUDIOFOCUS_GAIN -> {
                synchronized(focusLock) { hasAudioFocus = true }
                val wasDucked = focusDuckFactor < 1.0f
                focusDuckFactor = 1.0f
                if (wasDucked) {
                    applySharedPlayerVolume()
                }
                if (pausedByFocusLoss && !isReleased) {
                    pausedByFocusLoss = false
                    android.util.Log.i(TAG, "BitPerfectPlayer: AUDIOFOCUS_GAIN -> resuming playback")
                    val st = _playbackState.value.status
                    if (st == PlayerStatus.PAUSED) {
                        resume()
                    } else if (st == PlayerStatus.TRACK_LOADED) {
                        play()
                    }
                }
            }
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
                focusDuckFactor = 0.25f
                applySharedPlayerVolume()
                android.util.Log.i(TAG, "BitPerfectPlayer: AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> ducking to 25%")
            }
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT -> {
                synchronized(focusLock) { hasAudioFocus = false }
                if (_playbackState.value.status == PlayerStatus.PLAYING) {
                    pausedByFocusLoss = true
                    android.util.Log.i(TAG, "BitPerfectPlayer: AUDIOFOCUS_LOSS_TRANSIENT -> pausing (will resume)")
                    pauseInternal(keepAudioFocus = true)
                }
            }
            AudioManager.AUDIOFOCUS_LOSS -> {
                synchronized(focusLock) { hasAudioFocus = false }
                pausedByFocusLoss = false
                focusDuckFactor = 1.0f
                if (_playbackState.value.status == PlayerStatus.PLAYING) {
                    android.util.Log.i(TAG, "BitPerfectPlayer: AUDIOFOCUS_LOSS -> pausing & abandoning focus")
                    pauseInternal(keepAudioFocus = false)
                } else {
                    abandonAudioFocus()
                }
            }
        }
    }

    fun bindContext(context: Context) {
        appContext = context.applicationContext
    }

    private fun ensureAudioFocus(): Int {
        val ctx = appContext ?: return AudioManager.AUDIOFOCUS_REQUEST_GRANTED
        val am = ctx.getSystemService(Context.AUDIO_SERVICE) as? AudioManager
            ?: return AudioManager.AUDIOFOCUS_REQUEST_GRANTED
        val req: AudioFocusRequest = synchronized(focusLock) {
            if (hasAudioFocus) {
                focusDuckFactor = 1.0f
                return AudioManager.AUDIOFOCUS_REQUEST_GRANTED
            }
            audioFocusRequest ?: AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build()
                )
                .setAcceptsDelayedFocusGain(true)
                .setWillPauseWhenDucked(false)
                .setOnAudioFocusChangeListener(audioFocusChangeListener, focusHandler)
                .build()
                .also { audioFocusRequest = it }
        }
        // Perform Binder IPC outside focusLock to avoid lock contention or deadlock with listener callbacks.
        return try {
            val res = am.requestAudioFocus(req)
            synchronized(focusLock) {
                hasAudioFocus = (res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED)
                if (hasAudioFocus) {
                    focusDuckFactor = 1.0f
                }
            }
            android.util.Log.i(TAG, "BitPerfectPlayer: requestAudioFocus result=$res")
            res
        } catch (e: Exception) {
            android.util.Log.w(TAG, "BitPerfectPlayer: requestAudioFocus failed: ${e.message}")
            AudioManager.AUDIOFOCUS_REQUEST_GRANTED
        }
    }

    private fun abandonAudioFocus() {
        val ctx = appContext ?: return
        val am = ctx.getSystemService(Context.AUDIO_SERVICE) as? AudioManager ?: return
        val req: AudioFocusRequest = synchronized(focusLock) {
            hasAudioFocus = false
            focusDuckFactor = 1.0f
            audioFocusRequest ?: return
        }
        try {
            am.abandonAudioFocusRequest(req)
            android.util.Log.i(TAG, "BitPerfectPlayer: abandoned audio focus")
        } catch (e: Exception) {
            android.util.Log.w(TAG, "BitPerfectPlayer: abandonAudioFocus failed: ${e.message}")
        }
    }

    fun releaseAudioFocusIfIdle() {
        if (_playbackState.value.status != PlayerStatus.PLAYING) {
            pausedByFocusLoss = false
            abandonAudioFocus()
        }
    }

    fun isUsingNativeDac(): Boolean =
        isExclusiveMode && currentDac != null && isNativeStreamLoaded

    private fun isDsdMetadata(meta: FlacMetadata?): Boolean {
        if (meta == null) return false
        return meta.format.contains("DSD", ignoreCase = true) ||
            DSD_ARTIST_REGEX.containsMatchIn(meta.artist.trim())
    }

    private fun buildDirectOutputDescription(meta: FlacMetadata?): String {
        if (meta == null) return "Bit-Perfect Direct"
        return if (isDsdMetadata(meta)) {
            val label = meta.format.takeIf { it.isNotBlank() } ?: meta.artist
            "Bit-Perfect Direct: $label (DoP 1.1 @ ${meta.sampleRate / 1000.0} kHz)"
        } else {
            "Bit-Perfect Direct: ${meta.sampleRate / 1000.0} kHz / ${meta.bitsPerSample}-bit PCM"
        }
    }

    private fun standbyDescription(): String {
        return if (isKeepDacOn) {
            "Bit-Perfect Standby (DAC Kept Warm)"
        } else {
            "Bit-Perfect Paused"
        }
    }

    private fun closeDetachedFd(fd: Int) {
        if (fd < 0) return
        try {
            ParcelFileDescriptor.adoptFd(fd).close()
        } catch (_: Exception) {
        }
    }

    private fun deleteQuietly(file: File?) {
        if (file == null) return
        try {
            if (file.exists()) file.delete()
        } catch (_: Exception) {
        }
    }

    private fun registerActiveTempWav(file: File): Boolean {
        synchronized(tempFileLock) {
            if (isReleased) return false
            activeTempWavFiles.add(file)
            return true
        }
    }

    private fun unregisterAndDeleteTempWav(file: File?) {
        if (file == null) return
        synchronized(tempFileLock) {
            activeTempWavFiles.remove(file)
            if (decodedTempWavFile == file) decodedTempWavFile = null
            if (queuedTempWavFile == file) queuedTempWavFile = null
        }
        deleteQuietly(file)
    }

    private fun deleteAllActiveTempWavs() {
        val toDelete: List<File>
        synchronized(tempFileLock) {
            toDelete = activeTempWavFiles.toList()
            activeTempWavFiles.clear()
            decodedTempWavFile = null
            queuedTempWavFile = null
        }
        for (file in toDelete) {
            deleteQuietly(file)
        }
    }

    private fun replaceDecodedTempWav(newFile: File?) {
        val old: File?
        val deleteNewImmediately: Boolean
        synchronized(tempFileLock) {
            if (newFile != null && isReleased) {
                old = decodedTempWavFile
                decodedTempWavFile = null
                old?.let { activeTempWavFiles.remove(it) }
                activeTempWavFiles.remove(newFile)
                deleteNewImmediately = true
            } else {
                old = decodedTempWavFile
                decodedTempWavFile = newFile
                if (old != null && old != newFile) {
                    activeTempWavFiles.remove(old)
                }
                if (newFile != null) {
                    activeTempWavFiles.add(newFile)
                }
                deleteNewImmediately = false
            }
        }
        if (old != null && old != newFile) {
            deleteQuietly(old)
        }
        if (deleteNewImmediately) {
            deleteQuietly(newFile)
        }
    }

    private fun replaceQueuedTempWav(newFile: File?) {
        val old: File?
        val deleteNewImmediately: Boolean
        synchronized(tempFileLock) {
            if (newFile != null && isReleased) {
                old = queuedTempWavFile
                queuedTempWavFile = null
                old?.let { activeTempWavFiles.remove(it) }
                activeTempWavFiles.remove(newFile)
                deleteNewImmediately = true
            } else {
                old = queuedTempWavFile
                queuedTempWavFile = newFile
                if (old != null && old != newFile) {
                    activeTempWavFiles.remove(old)
                }
                if (newFile != null) {
                    activeTempWavFiles.add(newFile)
                }
                deleteNewImmediately = false
            }
        }
        if (old != null && old != newFile) {
            deleteQuietly(old)
        }
        if (deleteNewImmediately) {
            deleteQuietly(newFile)
        }
    }

    private fun hasActiveSharedPlayer(): Boolean =
        synchronized(sharedPlayerLock) { sharedMediaPlayer != null || sharedAudioTrack != null }

    private fun releaseSharedPlayer() {
        val mp: MediaPlayer?
        val eq: Equalizer?
        val track: AudioTrack?
        val job: Job?
        val handle: Long
        sharedPcmGen.incrementAndGet()
        sharedPcmPaused.set(true)
        synchronized(sharedPlayerLock) {
            eq = sharedEqualizer
            sharedEqualizer = null
            mp = sharedMediaPlayer
            sharedMediaPlayer = null
            track = sharedAudioTrack
            sharedAudioTrack = null
            job = sharedPcmJob
            sharedPcmJob = null
        }
        try {
            job?.cancel()
        } catch (_: Exception) {
        }
        try {
            eq?.release()
        } catch (_: Exception) {
        }
        if (track != null) {
            try {
                if (track.playState == AudioTrack.PLAYSTATE_PLAYING) track.pause()
                track.flush()
            } catch (_: Exception) {
            }
            try {
                track.release()
            } catch (_: Exception) {
            }
        }
        synchronized(sharedPcmIoLock) {
            handle = sharedPcmHandle
            sharedPcmHandle = 0L
        }
        if (handle != 0L) {
            driver.sharedPcmClose(handle)
        }
        if (mp != null) {
            try {
                if (mp.isPlaying) mp.stop()
            } catch (_: Exception) {
            }
            try {
                mp.release()
            } catch (_: Exception) {
            }
        }
    }

    fun setBufferPreset(preset: Int) {
        val clamped = preset.coerceIn(0, 2)
        bufferPreset = clamped
        val mySeq = bufferPresetSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == bufferPresetSeq.get()) {
                        driver.setBufferPreset(clamped)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setBufferPreset error: ${e.message}")
            }
        }
    }

    @Volatile
    var isKeepDacOn: Boolean = false
        private set

    fun setKeepDacOn(enabled: Boolean) {
        isKeepDacOn = enabled
        val mySeq = keepDacOnSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == keepDacOnSeq.get()) {
                        driver.setKeepDacOn(enabled)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setKeepDacOn error: ${e.message}")
            }
        }
    }

    @Volatile
    var isRepeatEnabled: Boolean = false
    @Volatile
    var playbackSpeed: Float = 1.0f
        private set
    @Volatile
    var abRepeatStartMs: Long? = null
        private set
    @Volatile
    var abRepeatEndMs: Long? = null
        private set
    @Volatile
    var currentHwVolumeFraction: Float = 1.0f
    @Volatile
    var currentSwVolumeFraction: Float = 1.0f
    @Volatile
    var isHardwareVolume: Boolean = false
    @Volatile
    var followActiveModeForVolKeys: Boolean = true
    @Volatile
    var onVolumeChanged: ((step: Int, isHardware: Boolean) -> Unit)? = null
    @Volatile
    var onTrackCompleted: (() -> Unit)? = null
    @Volatile
    var onGaplessTransitioned: (() -> Unit)? = null
    @Volatile
    var isEqualizerEnabled: Boolean = false
        private set
    @Volatile
    var eqPreampDb: Float = 0.0f
        private set
    @Volatile
    var eqBandGains: FloatArray = FloatArray(10) { 0.0f }
        private set
    @Volatile
    var channelBalance: Float = 0.0f
        private set
    @Volatile
    private var progressJob: Job? = null
    private val playerScope = CoroutineScope(Dispatchers.Main + SupervisorJob())
    // Invariant: operationMutex ONLY wraps pure IO/native calls and never dispatches to Main inside the lock.
    private val operationMutex = Mutex()

    private fun currentSharedFrame(meta: FlacMetadata?, fallback: Long): Long {
        val track = synchronized(sharedPlayerLock) { sharedAudioTrack }
        if (track != null) {
            return try {
                val headNow = track.playbackHeadPosition.toLong() and 0xFFFFFFFFL
                val headBase = sharedPcmHeadBase.get()
                val delta = if (headNow >= headBase) {
                    headNow - headBase
                } else {
                    sharedPcmHeadBase.set(0L)
                    headNow
                }
                val frame = (sharedPcmSeekBaseFrame.get() + delta).coerceAtLeast(0L)
                val maxF = sharedPcmTotalFrames
                val clamped = if (maxF > 0L) frame.coerceAtMost(maxF) else frame
                sharedPcmCurrentFrame.set(clamped)
                clamped
            } catch (_: Exception) {
                sharedPcmCurrentFrame.get().coerceAtLeast(fallback)
            }
        }
        val mp = synchronized(sharedPlayerLock) { sharedMediaPlayer } ?: return fallback
        return try {
            val ms = mp.currentPosition.toLong().coerceAtLeast(0L)
            if (meta != null && meta.sampleRate > 0) (ms * meta.sampleRate / 1000L) else ms
        } catch (_: Exception) {
            fallback
        }
    }

    fun attachDac(dac: UsbDacDevice) {
        if (isReleased) return
        val stateBefore = _playbackState.value
        val curMeta = stateBefore.metadata
        val savedFrame = if (stateBefore.status == PlayerStatus.PLAYING) {
            if (!isUsingNativeDac() && hasActiveSharedPlayer()) {
                maxOf(currentSharedFrame(curMeta, stateBefore.currentFrame), stateBefore.currentFrame)
            } else {
                maxOf(driver.getCurrentFrame(), stateBefore.currentFrame)
            }
        } else {
            stateBefore.currentFrame
        }

        val previousDac = currentDac
        val activeFd = dac.activeFileDescriptor
        if (isExclusiveMode && activeFd >= 0) {
            // Check before bumping playbackEpoch or stopping the ticker so re-attaching an
            // already-open identical DAC connection never interrupts live playback.
            val sameDeviceAndFd =
                previousDac?.usbDevice?.deviceId == dac.usbDevice.deviceId &&
                    previousDac.connection === dac.connection &&
                    previousDac.activeFileDescriptor == activeFd
            val isDeviceAlreadyOpen = driver.isDeviceOpen()
            if (sameDeviceAndFd && isDeviceAlreadyOpen &&
                stateBefore.status != PlayerStatus.NO_DAC &&
                stateBefore.status != PlayerStatus.ERROR
            ) {
                currentDac = dac
                _playbackState.update { state ->
                    state.copy(
                        currentFrame = savedFrame,
                        metadata = state.metadata?.copy(currentFrame = savedFrame)
                    )
                }
                return
            }
        }

        playbackEpoch.incrementAndGet()
        stopProgressTicker()
        releaseSharedPlayer()

        currentDac = dac
        if (!isExclusiveMode) {
            _playbackState.update { state ->
                val meta = state.metadata ?: curMeta
                state.copy(
                    status = if (meta != null) PlayerStatus.PAUSED else PlayerStatus.DAC_CONNECTED,
                    currentFrame = savedFrame,
                    metadata = meta?.copy(currentFrame = savedFrame),
                    dacOutputDescription = "${dac.deviceName} (Shared Mode - Android Audio)",
                    errorMessage = null
                )
            }
            return
        }

        if (activeFd < 0) {
            _playbackState.update { state ->
                val meta = state.metadata ?: curMeta
                state.copy(
                    status = PlayerStatus.ERROR,
                    currentFrame = savedFrame,
                    metadata = meta?.copy(currentFrame = savedFrame),
                    isBitPerfectLocked = false,
                    errorMessage = "USB connection is no longer valid for ${dac.deviceName}"
                )
            }
            return
        }

        val connection = dac.connection ?: return
        val rawDesc = connection.rawDescriptors ?: ByteArray(0)
        val success = runBlocking(Dispatchers.IO) {
            withTimeoutOrNull(8000L) {
                operationMutex.withLock {
                    val opened = driver.openDevice(activeFd, rawDesc, dac.vendorId, dac.productId)
                    if (opened) {
                        if (isKeepDacOn) {
                            driver.setKeepDacOn(true)
                        }
                        if (savedFrame > 0L) {
                            driver.seek(savedFrame)
                        }
                        dac.capabilities = driver.getDacCapabilities()
                    }
                    opened
                }
            } ?: false
        }
        android.util.Log.i(TAG, "BitPerfectPlayer.attachDac: openDevice returned $success")
        if (success) {
            val cap = dac.capabilities
            val maxRateKhz = cap?.supportedRates?.maxOrNull()?.let { "${it / 1000} kHz" } ?: "384 kHz"
            val bitRes = cap?.bitResolution ?: 24
            _playbackState.update { state ->
                val meta = state.metadata ?: curMeta
                state.copy(
                    status = if (meta != null) PlayerStatus.PAUSED else PlayerStatus.DAC_CONNECTED,
                    currentFrame = savedFrame,
                    metadata = meta?.copy(currentFrame = savedFrame),
                    dacOutputDescription = "${dac.deviceName} ($maxRateKhz / $bitRes-bit Locked)",
                    errorMessage = null
                )
            }
        } else {
            _playbackState.update { state ->
                val meta = state.metadata ?: curMeta
                state.copy(
                    status = PlayerStatus.ERROR,
                    currentFrame = savedFrame,
                    metadata = meta?.copy(currentFrame = savedFrame),
                    isBitPerfectLocked = false,
                    errorMessage = "Failed to parse USB Audio Class descriptors for ${dac.deviceName}"
                )
            }
        }
    }

    /**
     * Detaches the DAC and waits for the native device close to finish.
     */
    suspend fun detachDacAndWait() {
        val stateBefore = _playbackState.value
        val savedFrame = if (!isUsingNativeDac() && hasActiveSharedPlayer()) {
            maxOf(currentSharedFrame(stateBefore.metadata, stateBefore.currentFrame), stateBefore.currentFrame)
        } else {
            maxOf(driver.getCurrentFrame(), stateBefore.currentFrame)
        }

        playbackEpoch.incrementAndGet()
        pausedByFocusLoss = false
        abandonAudioFocus()
        stopProgressTicker()
        releaseSharedPlayer()

        withContext(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    driver.closeDevice()
                }
            } catch (e: Exception) {
                android.util.Log.e(TAG, "detachDacAndWait close error: ${e.message}")
            }
        }

        currentDac = null
        _playbackState.update { state ->
            val meta = state.metadata
            state.copy(
                status = if (meta != null) PlayerStatus.PAUSED else PlayerStatus.NO_DAC,
                currentFrame = savedFrame,
                metadata = meta?.copy(currentFrame = savedFrame),
                isBitPerfectLocked = false,
                dacOutputDescription = "No DAC Connected (Shared Mode Available)"
            )
        }
    }

    fun detachDac() {
        val stateBefore = _playbackState.value
        val savedFrame = if (!isUsingNativeDac() && hasActiveSharedPlayer()) {
            maxOf(currentSharedFrame(stateBefore.metadata, stateBefore.currentFrame), stateBefore.currentFrame)
        } else {
            maxOf(driver.getCurrentFrame(), stateBefore.currentFrame)
        }

        playbackEpoch.incrementAndGet()
        pausedByFocusLoss = false
        abandonAudioFocus()
        stopProgressTicker()
        releaseSharedPlayer()
        currentDac = null
        _playbackState.update { state ->
            val meta = state.metadata
            state.copy(
                status = if (meta != null) PlayerStatus.PAUSED else PlayerStatus.NO_DAC,
                currentFrame = savedFrame,
                metadata = meta?.copy(currentFrame = savedFrame),
                isBitPerfectLocked = false,
                dacOutputDescription = "No DAC Connected (Shared Mode Available)"
            )
        }
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    driver.closeDevice()
                }
            } catch (_: Exception) {
            }
        }
    }

    suspend fun pauseAndReleaseUsbToAndroid() {
        val stateBefore = _playbackState.value
        val cur = if (stateBefore.status == PlayerStatus.PLAYING && isUsingNativeDac()) {
            driver.getCurrentFrame().coerceAtLeast(0L)
        } else {
            stateBefore.currentFrame
        }
        playbackEpoch.incrementAndGet()
        stopProgressTicker()
        releaseSharedPlayer()
        withContext(Dispatchers.Main) {
            _playbackState.update { state ->
                val meta = state.metadata
                state.copy(
                    status = if (meta != null) PlayerStatus.PAUSED else PlayerStatus.DAC_CONNECTED,
                    currentFrame = cur,
                    metadata = meta?.copy(currentFrame = cur),
                    isBitPerfectLocked = false,
                    dacOutputDescription = "Released to Android OS (System Audio Active)"
                )
            }
        }
        withContext(Dispatchers.IO) {
            try {
                withTimeout(8000L) {
                    operationMutex.withLock {
                        driver.pausePlayback()
                        driver.closeDevice()
                        android.util.Log.i(TAG, "BitPerfectPlayer: pauseAndReleaseUsbToAndroid completed, driver closed and interfaces released")
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e(TAG, "BitPerfectPlayer: pauseAndReleaseUsbToAndroid error: ${e.message}")
            }
        }
    }

    fun fastReleaseToKernel(): Boolean {
        return driver.fastReleaseToKernel()
    }

    fun takeExclusiveControl(): Boolean {
        return driver.takeExclusiveControl()
    }

    fun releaseExclusiveControl() {
        playbackEpoch.incrementAndGet()
        val savedFrame = _playbackState.value.currentFrame
        stopProgressTicker()
        releaseSharedPlayer()
        _playbackState.update { state ->
            val meta = state.metadata
            state.copy(
                status = if (meta != null) PlayerStatus.PAUSED else PlayerStatus.DAC_CONNECTED,
                currentFrame = savedFrame,
                metadata = meta?.copy(currentFrame = savedFrame),
                isBitPerfectLocked = false,
                dacOutputDescription = if (isKeepDacOn) {
                    "Bit-Perfect Standby (DAC Kept Warm)"
                } else {
                    "Released to Android OS (System Audio Active)"
                }
            )
        }
        playerScope.launch(Dispatchers.IO) {
            try {
                withTimeout(8000L) {
                    operationMutex.withLock {
                        driver.pausePlayback()
                        driver.closeDevice()
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e(TAG, "BitPerfectPlayer.releaseExclusiveControl error: ${e.message}")
            }
        }
    }

    private data class FallbackMeta(
        val durationMs: Long,
        val sampleRate: Int,
        val channels: Int,
        val bitsPerSample: Int,
        val title: String,
        val artist: String,
        val album: String
    )

    private fun extractFallbackMeta(context: Context?, uri: Uri?, path: String?): FallbackMeta {
        val retriever = MediaMetadataRetriever()
        var durationMs = 0L
        var sampleRate = 0
        var title = ""
        var artist = ""
        var album = ""
        try {
            if (uri != null && context != null) {
                retriever.setDataSource(context, uri)
            } else if (!path.isNullOrBlank()) {
                retriever.setDataSource(path)
            }
            durationMs = retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION)?.toLongOrNull() ?: 0L
            val sampleRateStr = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_SAMPLERATE)
            } else null
            sampleRate = sampleRateStr?.toIntOrNull()?.takeIf { it > 0 } ?: 0
            title = retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_TITLE) ?: ""
            artist = retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_ARTIST) ?: ""
            album = retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_ALBUM) ?: ""
        } catch (e: Exception) {
            android.util.Log.w(TAG, "extractFallbackMeta retriever error: ${e.message}")
        } finally {
            try {
                retriever.release()
            } catch (_: Exception) {
            }
        }

        var channels = 2
        var bitsPerSample = 16
        val extractor = MediaExtractor()
        var afd: android.content.res.AssetFileDescriptor? = null
        try {
            val hasSource = if (uri != null && context != null) {
                afd = context.contentResolver.openAssetFileDescriptor(uri, "r")
                if (afd != null) {
                    extractor.setDataSource(afd.fileDescriptor, afd.startOffset, afd.length)
                } else {
                    extractor.setDataSource(context, uri, null)
                }
                true
            } else if (!path.isNullOrBlank()) {
                extractor.setDataSource(path)
                true
            } else {
                false
            }
            if (hasSource) {
                for (i in 0 until extractor.trackCount) {
                    val f = extractor.getTrackFormat(i)
                    val mime = f.getString(MediaFormat.KEY_MIME) ?: continue
                    if (mime.startsWith("audio/")) {
                        if (f.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) {
                            channels = f.getInteger(MediaFormat.KEY_CHANNEL_COUNT).coerceIn(1, 8)
                        }
                        if (sampleRate <= 0 && f.containsKey(MediaFormat.KEY_SAMPLE_RATE)) {
                            sampleRate = f.getInteger(MediaFormat.KEY_SAMPLE_RATE).takeIf { it > 0 } ?: 0
                        }
                        if (f.containsKey(MediaFormat.KEY_PCM_ENCODING)) {
                            bitsPerSample = when (f.getInteger(MediaFormat.KEY_PCM_ENCODING)) {
                                AudioFormat.ENCODING_PCM_8BIT -> 8
                                ENCODING_PCM_24BIT_PACKED_COMPAT -> 24
                                ENCODING_PCM_32BIT_COMPAT,
                                AudioFormat.ENCODING_PCM_FLOAT -> 32
                                else -> 16
                            }
                        }
                        break
                    }
                }
            }
        } catch (e: Exception) {
            android.util.Log.w(TAG, "extractFallbackMeta extractor error: ${e.message}")
        } finally {
            try { extractor.release() } catch (_: Exception) {}
            try { afd?.close() } catch (_: Exception) {}
        }

        if (sampleRate <= 0) sampleRate = 44100
        return FallbackMeta(durationMs, sampleRate, channels, bitsPerSample, title, artist, album)
    }

    fun loadTrack(context: Context, uri: Uri): Boolean {
        if (isReleased) return false
        val myEpoch = playbackEpoch.incrementAndGet()
        stopProgressTicker()
        releaseSharedPlayer()
        isNativeStreamLoaded = false
        currentUri = uri
        currentPath = null
        appContext = context.applicationContext

        runBlocking(Dispatchers.IO) {
            withTimeoutOrNull(5000L) {
                operationMutex.withLock {
                    if (myEpoch == playbackEpoch.get()) {
                        driver.stopPlayback(keepStreamerForSwitch = true)
                    }
                }
            }
        }
        if (isReleased || myEpoch != playbackEpoch.get()) return false
        _playbackState.update { state ->
            if (myEpoch != playbackEpoch.get()) state
            else state.copy(
                currentFrame = 0L,
                isBitPerfectLocked = false
            )
        }

        return try {
            var loaded = false
            var meta: FlacMetadata? = null

            val pfd = context.contentResolver.openFileDescriptor(uri, "r")
            if (pfd != null) {
                var fd = -1
                val fdTransferred = AtomicBoolean(false)
                try {
                    if (driver.isOpen() && !isReleased) {
                        fd = pfd.detachFd()
                        val pair = runBlocking(Dispatchers.IO) {
                            withTimeoutOrNull(8000L) {
                                operationMutex.withLock {
                                    if (isReleased || myEpoch != playbackEpoch.get()) {
                                        if (fdTransferred.compareAndSet(false, true)) closeDetachedFd(fd)
                                        Pair(false, null)
                                    } else if (!fdTransferred.compareAndSet(false, true)) {
                                        Pair(false, null)
                                    } else {
                                        val ok = driver.loadFlac(fd)
                                        val m = if (ok) driver.getFlacMetadata() else null
                                        Pair(ok, m)
                                    }
                                }
                            } ?: run {
                                if (fdTransferred.compareAndSet(false, true)) closeDetachedFd(fd)
                                Pair(false, null)
                            }
                        }
                        loaded = pair.first
                        meta = pair.second
                        android.util.Log.i(TAG, "loadTrack: loaded=$loaded, fd=$fd")
                        if (loaded && !isReleased && myEpoch == playbackEpoch.get()) {
                            isNativeStreamLoaded = true
                            replaceDecodedTempWav(null)
                        }
                    } else {
                        pfd.close()
                    }
                } catch (e: Exception) {
                    if (e is InterruptedException) {
                        Thread.currentThread().interrupt()
                    }
                    android.util.Log.w(TAG, "driver.loadFlac failed: ${e.message}")
                    if (fd < 0) {
                        try { pfd.close() } catch (_: Exception) {}
                    } else if (fdTransferred.compareAndSet(false, true)) {
                        closeDetachedFd(fd)
                    }
                } finally {
                    if (fd >= 0 && fdTransferred.compareAndSet(false, true)) {
                        closeDetachedFd(fd)
                    }
                }
            }

            if (isReleased || myEpoch != playbackEpoch.get()) return false

            if (loaded && meta != null) {
                _playbackState.update { state ->
                    if (myEpoch != playbackEpoch.get()) state
                    else state.copy(
                        status = PlayerStatus.TRACK_LOADED,
                        metadata = meta,
                        currentFrame = 0L,
                        errorMessage = null
                    )
                }
                true
            } else {
                // Non-FLAC / non-WAV / non-DSD (MP3, AAC, M4A, OGG, OPUS, ALAC, etc.)
                try {
                    val fb = extractFallbackMeta(context, uri, null)
                    if (isReleased || myEpoch != playbackEpoch.get()) return false

                    if (isExclusiveMode && currentDac != null && driver.isDeviceOpen()) {
                        val decoded = decodeAudioToWav(
                            context = context,
                            uri = uri,
                            path = null,
                            filePrefix = "decoded_track",
                            isCancelled = { isReleased || myEpoch != playbackEpoch.get() }
                        )
                        if (decoded != null && !isReleased && myEpoch == playbackEpoch.get()) {
                            val wavLoadedPair = loadDecodedWavIntoDriver(decoded, myEpoch)
                            if (wavLoadedPair.first && !isReleased && myEpoch == playbackEpoch.get()) {
                                val wavMeta = wavLoadedPair.second
                                val sr = wavMeta?.sampleRate ?: decoded.sampleRate
                                val richMeta = FlacMetadata(
                                    sampleRate = sr,
                                    bitsPerSample = wavMeta?.bitsPerSample ?: decoded.bitsPerSample,
                                    channels = wavMeta?.channels ?: decoded.channels,
                                    totalFrames = wavMeta?.totalFrames ?: ((fb.durationMs * sr) / 1000L),
                                    currentFrame = 0L,
                                    title = fb.title.ifBlank { "Non-FLAC Stream" },
                                    artist = fb.artist.ifBlank { "Direct USB PCM" },
                                    album = fb.album,
                                    format = "PCM"
                                )
                                _playbackState.update { state ->
                                    if (myEpoch != playbackEpoch.get()) state
                                    else state.copy(
                                        status = PlayerStatus.TRACK_LOADED,
                                        metadata = richMeta,
                                        currentFrame = 0L,
                                        errorMessage = null
                                    )
                                }
                                android.util.Log.i(TAG, "loadTrack [Non-FLAC->USB PCM]: rate=${richMeta.sampleRate}, bits=${richMeta.bitsPerSample}, ch=${richMeta.channels}, frames=${richMeta.totalFrames}")
                                return myEpoch == playbackEpoch.get() && !isReleased
                            }
                        } else if (decoded != null) {
                            unregisterAndDeleteTempWav(decoded.file)
                        }
                    }

                    if (isReleased || myEpoch != playbackEpoch.get()) return false
                    replaceDecodedTempWav(null)
                    val totalFrames = if (fb.sampleRate > 0) (fb.durationMs * fb.sampleRate / 1000L) else 0L
                    val fallbackMeta = FlacMetadata(
                        sampleRate = fb.sampleRate,
                        bitsPerSample = fb.bitsPerSample,
                        channels = fb.channels,
                        totalFrames = totalFrames,
                        currentFrame = 0L,
                        title = fb.title,
                        artist = fb.artist,
                        album = fb.album
                    )
                    _playbackState.update { state ->
                        if (myEpoch != playbackEpoch.get()) state
                        else state.copy(
                            status = PlayerStatus.TRACK_LOADED,
                            metadata = fallbackMeta,
                            currentFrame = 0L,
                            errorMessage = null
                        )
                    }
                    true
                } catch (e: Exception) {
                    if (myEpoch == playbackEpoch.get()) {
                        _playbackState.update { state ->
                            if (myEpoch != playbackEpoch.get()) state
                            else state.copy(
                                status = PlayerStatus.ERROR,
                                errorMessage = "Failed to decode audio stream: ${e.message}"
                            )
                        }
                    }
                    false
                }
            }
        } catch (e: Exception) {
            if (myEpoch == playbackEpoch.get()) {
                _playbackState.update { state ->
                    if (myEpoch != playbackEpoch.get()) state
                    else state.copy(
                        status = PlayerStatus.ERROR,
                        errorMessage = "Error opening file: ${e.message}"
                    )
                }
            }
            false
        }
    }

    fun loadTrack(path: String): Boolean {
        if (isReleased) return false
        val myEpoch = playbackEpoch.incrementAndGet()
        stopProgressTicker()
        releaseSharedPlayer()
        isNativeStreamLoaded = false
        currentPath = path
        currentUri = null

        val pair = runBlocking(Dispatchers.IO) {
            withTimeoutOrNull(8000L) {
                operationMutex.withLock {
                    if (isReleased || myEpoch != playbackEpoch.get()) {
                        Pair(false, null)
                    } else {
                        driver.stopPlayback(keepStreamerForSwitch = true)
                        if (isReleased || myEpoch != playbackEpoch.get()) {
                            Pair(false, null)
                        } else {
                            val ok = driver.loadFlac(path)
                            val m = if (ok) driver.getFlacMetadata() else null
                            Pair(ok, m)
                        }
                    }
                }
            } ?: Pair(false, null)
        }
        if (isReleased || myEpoch != playbackEpoch.get()) return false
        val loaded = pair.first
        val meta = pair.second
        _playbackState.update { state ->
            if (myEpoch != playbackEpoch.get()) state
            else state.copy(currentFrame = 0L, isBitPerfectLocked = false)
        }
        android.util.Log.i(TAG, "loadTrack path: loaded=$loaded, path=$path")
        if (loaded && meta != null) {
            isNativeStreamLoaded = true
            replaceDecodedTempWav(null)
            _playbackState.update { state ->
                if (myEpoch != playbackEpoch.get()) state
                else state.copy(
                    status = PlayerStatus.TRACK_LOADED,
                    metadata = meta,
                    currentFrame = 0L,
                    errorMessage = null
                )
            }
            return true
        } else {
            return try {
                val fb = extractFallbackMeta(null, null, path)
                if (isReleased || myEpoch != playbackEpoch.get()) return false

                val ctx = appContext
                if (ctx != null && isExclusiveMode && currentDac != null && driver.isDeviceOpen()) {
                    val decoded = decodeAudioToWav(
                        context = ctx,
                        uri = null,
                        path = path,
                        filePrefix = "decoded_track",
                        isCancelled = { isReleased || myEpoch != playbackEpoch.get() }
                    )
                    if (decoded != null && !isReleased && myEpoch == playbackEpoch.get()) {
                        val wavLoadedPair = loadDecodedWavIntoDriver(decoded, myEpoch)
                        if (wavLoadedPair.first && !isReleased && myEpoch == playbackEpoch.get()) {
                            val wavMeta = wavLoadedPair.second
                            val sr = wavMeta?.sampleRate ?: decoded.sampleRate
                            val richMeta = FlacMetadata(
                                sampleRate = sr,
                                bitsPerSample = wavMeta?.bitsPerSample ?: decoded.bitsPerSample,
                                channels = wavMeta?.channels ?: decoded.channels,
                                totalFrames = wavMeta?.totalFrames ?: ((fb.durationMs * sr) / 1000L),
                                currentFrame = 0L,
                                title = fb.title,
                                artist = fb.artist,
                                album = fb.album,
                                format = "PCM"
                            )
                            _playbackState.update { state ->
                                if (myEpoch != playbackEpoch.get()) state
                                else state.copy(
                                    status = PlayerStatus.TRACK_LOADED,
                                    metadata = richMeta,
                                    currentFrame = 0L,
                                    errorMessage = null
                                )
                            }
                            return myEpoch == playbackEpoch.get() && !isReleased
                        }
                    } else if (decoded != null) {
                        unregisterAndDeleteTempWav(decoded.file)
                    }
                }

                if (isReleased || myEpoch != playbackEpoch.get()) return false
                replaceDecodedTempWav(null)
                val totalFrames = if (fb.sampleRate > 0) (fb.durationMs * fb.sampleRate / 1000L) else 0L
                val fallbackMeta = FlacMetadata(
                    sampleRate = fb.sampleRate,
                    bitsPerSample = fb.bitsPerSample,
                    channels = fb.channels,
                    totalFrames = totalFrames,
                    currentFrame = 0L,
                    title = fb.title,
                    artist = fb.artist,
                    album = fb.album
                )
                _playbackState.update { state ->
                    if (myEpoch != playbackEpoch.get()) state
                    else state.copy(
                        status = PlayerStatus.TRACK_LOADED,
                        metadata = fallbackMeta,
                        currentFrame = 0L,
                        errorMessage = null
                    )
                }
                true
            } catch (e: Exception) {
                if (myEpoch == playbackEpoch.get()) {
                    _playbackState.update { state ->
                        if (myEpoch != playbackEpoch.get()) state
                        else state.copy(
                            status = PlayerStatus.ERROR,
                            errorMessage = "Failed to load audio file: $path"
                        )
                    }
                }
                false
            }
        }
    }

    private fun loadDecodedWavIntoDriver(decoded: DecodedWavResult, expectedEpoch: Long): Pair<Boolean, FlacMetadata?> {
        if (isReleased || expectedEpoch != playbackEpoch.get()) {
            unregisterAndDeleteTempWav(decoded.file)
            return Pair(false, null)
        }
        val wavPfd = try {
            ParcelFileDescriptor.open(decoded.file, ParcelFileDescriptor.MODE_READ_ONLY)
        } catch (e: Exception) {
            unregisterAndDeleteTempWav(decoded.file)
            return Pair(false, null)
        }
        val fd = try {
            wavPfd.detachFd()
        } catch (e: Exception) {
            try { wavPfd.close() } catch (_: Exception) {}
            unregisterAndDeleteTempWav(decoded.file)
            return Pair(false, null)
        }
        val fdTransferred = AtomicBoolean(false)
        val result = try {
            runBlocking(Dispatchers.IO) {
                withTimeoutOrNull(8000L) {
                    operationMutex.withLock {
                        if (isReleased || expectedEpoch != playbackEpoch.get()) {
                            if (fdTransferred.compareAndSet(false, true)) closeDetachedFd(fd)
                            Pair(false, null)
                        } else if (!fdTransferred.compareAndSet(false, true)) {
                            Pair(false, null)
                        } else {
                            val ok = driver.loadFlac(fd)
                            val m = if (ok) driver.getFlacMetadata() else null
                            Pair(ok, m)
                        }
                    }
                } ?: run {
                    if (fdTransferred.compareAndSet(false, true)) closeDetachedFd(fd)
                    Pair(false, null)
                }
            }
        } catch (e: Exception) {
            if (e is InterruptedException) {
                Thread.currentThread().interrupt()
            }
            android.util.Log.w(TAG, "loadDecodedWavIntoDriver error: ${e.message}")
            Pair(false, null)
        } finally {
            if (fdTransferred.compareAndSet(false, true)) {
                closeDetachedFd(fd)
            }
        }
        if (result.first && !isReleased && expectedEpoch == playbackEpoch.get()) {
            isNativeStreamLoaded = true
            replaceDecodedTempWav(decoded.file)
        } else {
            unregisterAndDeleteTempWav(decoded.file)
        }
        return result
    }

    private data class DecodedWavResult(
        val file: File,
        val sampleRate: Int,
        val channels: Int,
        val bitsPerSample: Int
    )

    private fun convertPcmChunk(
        outBuf: ByteBuffer,
        offset: Int,
        size: Int,
        srcEncoding: Int,
        targetBits: Int
    ): ByteArray {
        if (size <= 0) return ByteArray(0)
        outBuf.position(offset)
        outBuf.limit(offset + size)
        val leBuf = outBuf.slice().order(ByteOrder.LITTLE_ENDIAN)

        return when (srcEncoding) {
            AudioFormat.ENCODING_PCM_FLOAT -> {
                val sampleCount = size / 4
                if (sampleCount <= 0) return ByteArray(0)
                val out = ByteArray(sampleCount * (targetBits / 8))
                for (i in 0 until sampleCount) {
                    val raw = leBuf.getFloat(i * 4)
                    val v = if (raw.isFinite()) raw.coerceIn(-1f, 1f) else 0f
                    if (targetBits == 24) {
                        val s = (v * 8388607f).toInt().coerceIn(-8388608, 8388607)
                        out[i * 3] = (s and 0xFF).toByte()
                        out[i * 3 + 1] = ((s ushr 8) and 0xFF).toByte()
                        out[i * 3 + 2] = ((s ushr 16) and 0xFF).toByte()
                    } else {
                        val s = (v * 32767f).toInt().coerceIn(-32768, 32767)
                        out[i * 2] = (s and 0xFF).toByte()
                        out[i * 2 + 1] = ((s ushr 8) and 0xFF).toByte()
                    }
                }
                out
            }
            ENCODING_PCM_32BIT_COMPAT -> {
                val sampleCount = size / 4
                if (sampleCount <= 0) return ByteArray(0)
                val out = ByteArray(sampleCount * (targetBits / 8))
                for (i in 0 until sampleCount) {
                    val base = i * 4
                    if (targetBits == 24) {
                        out[i * 3] = leBuf.get(base + 1)
                        out[i * 3 + 1] = leBuf.get(base + 2)
                        out[i * 3 + 2] = leBuf.get(base + 3)
                    } else {
                        out[i * 2] = leBuf.get(base + 2)
                        out[i * 2 + 1] = leBuf.get(base + 3)
                    }
                }
                out
            }
            ENCODING_PCM_24BIT_PACKED_COMPAT -> {
                val sampleCount = size / 3
                if (sampleCount <= 0) return ByteArray(0)
                if (targetBits == 24) {
                    ByteArray(sampleCount * 3).also { leBuf.get(it) }
                } else {
                    val out = ByteArray(sampleCount * 2)
                    for (i in 0 until sampleCount) {
                        val base = i * 3
                        out[i * 2] = leBuf.get(base + 1)
                        out[i * 2 + 1] = leBuf.get(base + 2)
                    }
                    out
                }
            }
            AudioFormat.ENCODING_PCM_8BIT -> {
                val sampleCount = size
                if (sampleCount <= 0) return ByteArray(0)
                // Unsigned 8-bit PCM (0..255, silence=128) -> signed 16/24-bit little-endian PCM
                if (targetBits == 24) {
                    val out = ByteArray(sampleCount * 3)
                    for (i in 0 until sampleCount) {
                        val u = leBuf.get(i).toInt() and 0xFF
                        val s16 = (u - 128) shl 8
                        out[i * 3] = 0
                        out[i * 3 + 1] = (s16 and 0xFF).toByte()
                        out[i * 3 + 2] = ((s16 ushr 8) and 0xFF).toByte()
                    }
                    out
                } else {
                    val out = ByteArray(sampleCount * 2)
                    for (i in 0 until sampleCount) {
                        val u = leBuf.get(i).toInt() and 0xFF
                        val s16 = (u - 128) shl 8
                        out[i * 2] = (s16 and 0xFF).toByte()
                        out[i * 2 + 1] = ((s16 ushr 8) and 0xFF).toByte()
                    }
                    out
                }
            }
            else -> {
                // Default: ENCODING_PCM_16BIT
                val sampleCount = size / 2
                if (sampleCount <= 0) return ByteArray(0)
                if (targetBits == 24) {
                    val out = ByteArray(sampleCount * 3)
                    for (i in 0 until sampleCount) {
                        val base = i * 2
                        out[i * 3] = 0
                        out[i * 3 + 1] = leBuf.get(base)
                        out[i * 3 + 2] = leBuf.get(base + 1)
                    }
                    out
                } else {
                    ByteArray(sampleCount * 2).also { leBuf.get(it) }
                }
            }
        }
    }

    private fun decodeAudioToWav(
        context: Context,
        uri: Uri?,
        path: String?,
        filePrefix: String,
        isCancelled: () -> Boolean
    ): DecodedWavResult? {
        val extractor = MediaExtractor()
        var codec: MediaCodec? = null
        var raf: RandomAccessFile? = null
        var outFile: File? = null
        var afd: android.content.res.AssetFileDescriptor? = null
        var succeeded = false
        try {
            if (uri != null) {
                afd = context.contentResolver.openAssetFileDescriptor(uri, "r")
                if (afd != null) {
                    extractor.setDataSource(afd.fileDescriptor, afd.startOffset, afd.length)
                } else {
                    extractor.setDataSource(context, uri, null)
                }
            } else if (!path.isNullOrBlank()) {
                extractor.setDataSource(path)
            } else {
                return null
            }

            var audioIdx = -1
            var format: MediaFormat? = null
            for (i in 0 until extractor.trackCount) {
                val f = extractor.getTrackFormat(i)
                val mime = f.getString(MediaFormat.KEY_MIME) ?: continue
                if (mime.startsWith("audio/")) {
                    audioIdx = i
                    format = f
                    break
                }
            }
            if (audioIdx < 0 || format == null) return null

            val mime = format.getString(MediaFormat.KEY_MIME) ?: return null
            var sampleRate = if (format.containsKey(MediaFormat.KEY_SAMPLE_RATE)) {
                format.getInteger(MediaFormat.KEY_SAMPLE_RATE).coerceAtLeast(8000)
            } else 44100
            var channels = if (format.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) {
                format.getInteger(MediaFormat.KEY_CHANNEL_COUNT).coerceIn(1, 8)
            } else 2
            var pcmEncoding = AudioFormat.ENCODING_PCM_16BIT
            if (format.containsKey(MediaFormat.KEY_PCM_ENCODING)) {
                pcmEncoding = format.getInteger(MediaFormat.KEY_PCM_ENCODING)
            }
            var targetBits = 0

            extractor.selectTrack(audioIdx)
            codec = MediaCodec.createDecoderByType(mime)
            codec.configure(format, null, null, 0)
            codec.start()

            val dir = File(context.cacheDir, "decoded_pcm").apply { mkdirs() }
            val createdFile = File(dir, "${filePrefix}_${System.nanoTime()}_${tempFileSeq.incrementAndGet()}.wav")
            if (!registerActiveTempWav(createdFile)) {
                return null
            }
            outFile = createdFile
            val outRaf = RandomAccessFile(createdFile, "rw")
            raf = outRaf
            outRaf.write(ByteArray(44))

            var totalPcmBytes = 0L
            val info = MediaCodec.BufferInfo()
            var sawInputEos = false
            var sawOutputEos = false
            var hitCap = false

            while (!sawOutputEos && totalPcmBytes < MAX_DECODED_WAV_BYTES) {
                if (isCancelled() || isReleased) {
                    return null
                }
                if (!sawInputEos) {
                    val inIdx = codec.dequeueInputBuffer(10_000)
                    if (inIdx >= 0) {
                        val inBuf = codec.getInputBuffer(inIdx)
                        if (inBuf != null) {
                            val size = extractor.readSampleData(inBuf, 0)
                            if (size < 0) {
                                codec.queueInputBuffer(inIdx, 0, 0, 0L, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                                sawInputEos = true
                            } else {
                                val pts = extractor.sampleTime.coerceAtLeast(0L)
                                codec.queueInputBuffer(inIdx, 0, size, pts, 0)
                                extractor.advance()
                            }
                        }
                    }
                }

                val outIdx = codec.dequeueOutputBuffer(info, 10_000)
                when {
                    outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                        val outFmt = codec.outputFormat
                        if (outFmt.containsKey(MediaFormat.KEY_SAMPLE_RATE)) {
                            sampleRate = outFmt.getInteger(MediaFormat.KEY_SAMPLE_RATE).coerceAtLeast(8000)
                        }
                        if (outFmt.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) {
                            channels = outFmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT).coerceIn(1, 8)
                        }
                        if (outFmt.containsKey(MediaFormat.KEY_PCM_ENCODING)) {
                            pcmEncoding = outFmt.getInteger(MediaFormat.KEY_PCM_ENCODING)
                        }
                    }
                    outIdx >= 0 -> {
                        val outBuf = codec.getOutputBuffer(outIdx)
                        if (outBuf != null && info.size > 0) {
                            if (targetBits == 0) {
                                targetBits = when (pcmEncoding) {
                                    ENCODING_PCM_24BIT_PACKED_COMPAT,
                                    ENCODING_PCM_32BIT_COMPAT,
                                    AudioFormat.ENCODING_PCM_FLOAT -> 24
                                    else -> 16
                                }
                            }
                            val chunkBytes = convertPcmChunk(outBuf, info.offset, info.size, pcmEncoding, targetBits)
                            if (chunkBytes.isNotEmpty()) {
                                val remainingCap = MAX_DECODED_WAV_BYTES - totalPcmBytes
                                val frameBytes = (channels * (targetBits / 8)).toLong()
                                if (frameBytes > 0L && remainingCap < frameBytes) {
                                    hitCap = true
                                    codec.releaseOutputBuffer(outIdx, false)
                                    break
                                }
                                val toWrite = minOf(chunkBytes.size.toLong(), remainingCap).let {
                                    if (frameBytes > 0L) (it / frameBytes) * frameBytes else it
                                }.toInt()
                                if (toWrite > 0) {
                                    outRaf.write(chunkBytes, 0, toWrite)
                                    totalPcmBytes += toWrite
                                }
                            }
                        }
                        codec.releaseOutputBuffer(outIdx, false)
                        if ((info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                            sawOutputEos = true
                        }
                    }
                }
            }

            if (hitCap || totalPcmBytes >= MAX_DECODED_WAV_BYTES) {
                android.util.Log.w(TAG, "decodeAudioToWav hit safety cap (${MAX_DECODED_WAV_BYTES} bytes); truncating output")
            }

            if (totalPcmBytes <= 0L || targetBits == 0 || isCancelled() || isReleased) {
                return null
            }

            val bytesPerSample = targetBits / 8
            val byteRate = sampleRate * channels * bytesPerSample
            val blockAlign = channels * bytesPerSample
            val header = ByteBuffer.allocate(44).order(ByteOrder.LITTLE_ENDIAN).apply {
                put("RIFF".toByteArray(Charsets.US_ASCII))
                putInt((totalPcmBytes + 36L).coerceAtMost(Int.MAX_VALUE.toLong()).toInt())
                put("WAVE".toByteArray(Charsets.US_ASCII))
                put("fmt ".toByteArray(Charsets.US_ASCII))
                putInt(16)
                putShort(1.toShort()) // PCM
                putShort(channels.toShort())
                putInt(sampleRate)
                putInt(byteRate)
                putShort(blockAlign.toShort())
                putShort(targetBits.toShort())
                put("data".toByteArray(Charsets.US_ASCII))
                putInt(totalPcmBytes.coerceAtMost(Int.MAX_VALUE.toLong()).toInt())
            }.array()
            outRaf.seek(0L)
            outRaf.write(header)
            outRaf.close()
            raf = null
            succeeded = true
            return DecodedWavResult(createdFile, sampleRate, channels, targetBits)
        } catch (e: Exception) {
            android.util.Log.w(TAG, "decodeAudioToWav failed: ${e.message}")
            return null
        } finally {
            try { raf?.close() } catch (_: Exception) {}
            if (!succeeded) {
                unregisterAndDeleteTempWav(outFile)
            }
            try { codec?.stop() } catch (_: Exception) {}
            try { codec?.release() } catch (_: Exception) {}
            try { extractor.release() } catch (_: Exception) {}
            try { afd?.close() } catch (_: Exception) {}
        }
    }

    fun play() {
        android.util.Log.i(TAG, "BitPerfectPlayer.play() called: exclusive=$isExclusiveMode, native=$isNativeStreamLoaded, dac=$currentDac, status=${_playbackState.value.status}")
        val currentState = _playbackState.value
        if (currentState.metadata == null) {
            _playbackState.update { it.copy(errorMessage = "Cannot play: No audio track loaded") }
            return
        }

        val focusRes = ensureAudioFocus()
        if (focusRes == AudioManager.AUDIOFOCUS_REQUEST_DELAYED) {
            pausedByFocusLoss = true
            _playbackState.update { state ->
                state.copy(
                    status = PlayerStatus.PAUSED,
                    errorMessage = null,
                    dacOutputDescription = "Waiting for audio focus"
                )
            }
            return
        } else if (focusRes == AudioManager.AUDIOFOCUS_REQUEST_FAILED) {
            pausedByFocusLoss = false
            _playbackState.update { state ->
                state.copy(
                    status = PlayerStatus.PAUSED,
                    errorMessage = "Audio focus unavailable"
                )
            }
            return
        }
        pausedByFocusLoss = false

        if (!isUsingNativeDac()) {
            if (isExclusiveMode && currentDac != null && !isNativeStreamLoaded) {
                android.util.Log.w(TAG, "Non-native track could not decode to USB PCM; releasing USB & falling back to Shared Mode")
            }
            playbackEpoch.incrementAndGet()
            playSharedMode()
            return
        }

        val myEpoch = playbackEpoch.incrementAndGet()
        val dac = currentDac ?: run {
            playSharedMode()
            return
        }

        playerScope.launch(Dispatchers.IO) {
            var started = false
            var aborted = false
            try {
                withTimeout(10000L) {
                    operationMutex.withLock {
                        if (myEpoch != playbackEpoch.get() || !isUsingNativeDac()) {
                            aborted = true
                            return@withLock
                        }
                        if (!driver.isDeviceOpen()) {
                            val conn = dac.connection
                            val activeFd = dac.activeFileDescriptor
                            if (conn != null && activeFd >= 0) {
                                val rawDesc = conn.rawDescriptors ?: ByteArray(0)
                                val reopened = driver.openDevice(activeFd, rawDesc, dac.vendorId, dac.productId)
                                android.util.Log.i(TAG, "BitPerfectPlayer.play: re-opened device returned $reopened")
                            }
                        }
                        val resumeFrame = _playbackState.value.currentFrame.coerceAtLeast(0L)
                        if (resumeFrame > 0L) {
                            driver.seek(resumeFrame)
                            android.util.Log.i(TAG, "BitPerfectPlayer.play: pre-seeked to frame $resumeFrame BEFORE startPlayback")
                        }
                        // Pre-apply volume before startPlayback so DAC registers are configured while muted
                        driver.setVolume(currentHwVolumeFraction, isHardware = true)
                        if (!isHardwareVolume) {
                            driver.setVolume(currentSwVolumeFraction, isHardware = false)
                        } else {
                            driver.setVolume(1.0f, isHardware = false)
                        }
                        driver.setBufferPreset(bufferPreset)
                        started = driver.startPlayback()
                        android.util.Log.i(TAG, "BitPerfectPlayer.play: driver.startPlayback returned $started")
                        if (started) {
                            driver.setRepeat(isRepeatEnabled)
                        } else {
                            driver.stopPlayback()
                        }
                    }
                }
                if (aborted) return@launch
                withContext(Dispatchers.Main) {
                    if (myEpoch != playbackEpoch.get()) return@withContext
                    if (started) {
                        _playbackState.update { state ->
                            state.copy(
                                status = PlayerStatus.PLAYING,
                                isBitPerfectLocked = true,
                                errorMessage = null,
                                dacOutputDescription = buildDirectOutputDescription(state.metadata)
                            )
                        }
                        startProgressTicker()
                    } else {
                        _playbackState.update { state ->
                            state.copy(
                                status = PlayerStatus.ERROR,
                                isBitPerfectLocked = false,
                                errorMessage = "Failed to negotiate DAC alternate setting or start isochronous streamer"
                            )
                        }
                    }
                }
            } catch (e: TimeoutCancellationException) {
                android.util.Log.e(TAG, "BitPerfectPlayer.play timed out waiting for operationMutex!")
                withContext(Dispatchers.Main) {
                    if (myEpoch == playbackEpoch.get()) {
                        _playbackState.update { state ->
                            state.copy(
                                status = PlayerStatus.ERROR,
                                errorMessage = "Player operation timed out. Please try again."
                            )
                        }
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e(TAG, "BitPerfectPlayer.play error: ${e.message}", e)
            }
        }
    }

    private fun tryStartSharedNativePcm(myEpoch: Long, uri: Uri?, ctx: Context?, path: String?): Boolean {
        val rawFd = try {
            val pfd = when {
                uri != null && ctx != null -> ctx.contentResolver.openFileDescriptor(uri, "r")
                path != null -> ParcelFileDescriptor.open(File(path), ParcelFileDescriptor.MODE_READ_ONLY)
                else -> null
            } ?: return false
            pfd.detachFd()
        } catch (_: Exception) {
            return false
        }
        val handle = driver.sharedPcmOpenFd(rawFd)
        if (handle == 0L) return false
        if (myEpoch != playbackEpoch.get() || isReleased) {
            driver.sharedPcmClose(handle)
            return true
        }
        val info = driver.sharedPcmGetInfo(handle)
        if (info == null || info.size < 4) {
            driver.sharedPcmClose(handle)
            return false
        }
        val sr = info[0].toInt()
        val ch = info[2].toInt()
        val totalFrames = info[3]
        if (sr <= 0 || sr > 192000 || (ch != 1 && ch != 2)) {
            driver.sharedPcmClose(handle)
            return false
        }
        if (myEpoch != playbackEpoch.get() || isReleased) {
            driver.sharedPcmClose(handle)
            return true
        }

        val chMask = if (ch == 1) AudioFormat.CHANNEL_OUT_MONO else AudioFormat.CHANNEL_OUT_STEREO
        val minBuf = AudioTrack.getMinBufferSize(sr, chMask, AudioFormat.ENCODING_PCM_16BIT)
        if (minBuf <= 0) {
            driver.sharedPcmClose(handle)
            return false
        }
        val bufBytes = maxOf(minBuf * 2, sr * ch * 2 / 5) // ~200 ms buffer
        val track = try {
            AudioTrack.Builder()
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .build()
                )
                .setAudioFormat(
                    AudioFormat.Builder()
                        .setSampleRate(sr)
                        .setChannelMask(chMask)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .build()
                )
                .setBufferSizeInBytes(bufBytes)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .build()
        } catch (e: Exception) {
            android.util.Log.w(TAG, "AudioTrack init failed, falling back to MediaPlayer: ${e.message}")
            driver.sharedPcmClose(handle)
            return false
        }
        if (track.state != AudioTrack.STATE_INITIALIZED) {
            android.util.Log.w(TAG, "AudioTrack failed to initialize (state=${track.state}); falling back to MediaPlayer")
            try { track.release() } catch (_: Exception) {}
            driver.sharedPcmClose(handle)
            return false
        }

        val initialFrame = _playbackState.value.currentFrame.coerceAtLeast(0L)
        if (initialFrame > 0L) {
            lastSharedSeekElapsedMs = SystemClock.elapsedRealtime()
            lastSharedSeekTargetMs = (initialFrame * 1000L / sr)
            if (driver.sharedPcmSeek(handle, initialFrame) != 0) {
                sharedPcmSeekBaseFrame.set(0L)
                sharedPcmCurrentFrame.set(0L)
            } else {
                sharedPcmSeekBaseFrame.set(initialFrame)
                sharedPcmCurrentFrame.set(initialFrame)
            }
        } else {
            sharedPcmSeekBaseFrame.set(0L)
            sharedPcmCurrentFrame.set(0L)
        }
        sharedPcmHeadBase.set(0L)
        sharedPcmSampleRate = sr
        sharedPcmChannels = ch
        sharedPcmTotalFrames = totalFrames

        if (myEpoch != playbackEpoch.get() || isReleased) {
            try { track.release() } catch (_: Exception) {}
            driver.sharedPcmClose(handle)
            return true
        }

        releaseSharedPlayer()
        if (myEpoch != playbackEpoch.get() || isReleased) {
            try { track.release() } catch (_: Exception) {}
            driver.sharedPcmClose(handle)
            return true
        }
        sharedPcmPaused.set(false)
        val myGen = sharedPcmGen.incrementAndGet()
        synchronized(sharedPcmIoLock) {
            sharedPcmHandle = handle
        }
        synchronized(sharedPlayerLock) {
            sharedAudioTrack = track
        }
        applySharedEqualizer(track.audioSessionId)
        if (playbackSpeed != 1.0f) {
            try {
                track.playbackParams = track.playbackParams.setSpeed(playbackSpeed)
            } catch (_: Exception) {
            }
        }
        val desc = if (currentDac != null) {
            "Shared Audio (Mixed via AudioFlinger -> ${currentDac?.deviceName})"
        } else {
            "Shared Audio (Standard Android System Output)"
        }
        _playbackState.update { state ->
            if (myEpoch != playbackEpoch.get()) state
            else state.copy(
                status = PlayerStatus.PLAYING,
                isBitPerfectLocked = false,
                errorMessage = null,
                dacOutputDescription = desc
            )
        }
        track.play()
        startProgressTicker()

        val chunkFrames = 1024
        val frameBytes = ch * 2
        val pcmBuf = ByteArray(chunkFrames * frameBytes)
        val job = playerScope.launch(Dispatchers.IO) {
            try {
                while (isActive && myGen == sharedPcmGen.get() && myEpoch == playbackEpoch.get()) {
                    if (sharedPcmPaused.get()) {
                        delay(20L)
                        continue
                    }
                    val seekToken = sharedPcmSeekGen.get()
                    val framesRead = synchronized(sharedPcmIoLock) {
                        val h = sharedPcmHandle
                        if (h == 0L || myGen != sharedPcmGen.get() || sharedPcmPaused.get()) -2
                        else driver.sharedPcmReadPcm16(h, pcmBuf, chunkFrames)
                    }
                    if (framesRead == -2) continue
                    if (seekToken != sharedPcmSeekGen.get()) continue
                    if (framesRead > 0) {
                        val byteCount = framesRead * frameBytes
                        val swVol = (if (isHardwareVolume) 1.0f else currentSwVolumeFraction) * focusDuckFactor
                        val gainL = (if (channelBalance <= 0f) 1.0f else 1.0f - channelBalance) * swVol
                        val gainR = (if (channelBalance >= 0f) 1.0f else 1.0f + channelBalance) * swVol
                        if (gainL != 1.0f || gainR != 1.0f) {
                            var i = 0
                            while (i + 1 < byteCount) {
                                val s = ((pcmBuf[i].toInt() and 0xFF) or (pcmBuf[i + 1].toInt() shl 8)).toShort()
                                val g = if (ch == 2 && ((i / 2) and 1) == 1) gainR else gainL
                                val scaled = (s * g).toInt().coerceIn(Short.MIN_VALUE.toInt(), Short.MAX_VALUE.toInt())
                                pcmBuf[i] = (scaled and 0xFF).toByte()
                                pcmBuf[i + 1] = ((scaled shr 8) and 0xFF).toByte()
                                i += 2
                            }
                        }
                        var off = 0
                        var writeErrorCode = 0
                        while (off < byteCount && isActive && myGen == sharedPcmGen.get() &&
                            !sharedPcmPaused.get() && seekToken == sharedPcmSeekGen.get()
                        ) {
                            val written = track.write(pcmBuf, off, byteCount - off, AudioTrack.WRITE_NON_BLOCKING)
                            if (written > 0) {
                                off += written
                            } else if (written == 0) {
                                delay(10L)
                            } else {
                                writeErrorCode = written
                                break
                            }
                        }
                        if (writeErrorCode < 0 && !sharedPcmPaused.get() &&
                            myGen == sharedPcmGen.get() && myEpoch == playbackEpoch.get()
                        ) {
                            android.util.Log.e(TAG, "Shared AudioTrack.write failed with code=$writeErrorCode; stopping silent hang")
                            sharedPcmPaused.set(true)
                            try { track.pause() } catch (_: Exception) {}
                            withContext(Dispatchers.Main) {
                                if (myGen == sharedPcmGen.get() && myEpoch == playbackEpoch.get()) {
                                    stopProgressTicker()
                                    _playbackState.update { state ->
                                        state.copy(
                                            status = PlayerStatus.ERROR,
                                            isBitPerfectLocked = false,
                                            errorMessage = "Audio output interrupted (code $writeErrorCode)"
                                        )
                                    }
                                }
                            }
                            break
                        }
                    } else {
                        // Natural EOF from native decoder — wait briefly for buffered AudioTrack audio to finish.
                        val drainStart = SystemClock.elapsedRealtime()
                        while (isActive && myGen == sharedPcmGen.get() && !sharedPcmPaused.get() &&
                            seekToken == sharedPcmSeekGen.get() &&
                            (SystemClock.elapsedRealtime() - drainStart) < 1200L
                        ) {
                            val curF = currentSharedFrame(_playbackState.value.metadata, sharedPcmCurrentFrame.get())
                            if (totalFrames > 0L && curF + (sr / 20) >= totalFrames) break
                            delay(30L)
                        }
                        if (myGen != sharedPcmGen.get() || myEpoch != playbackEpoch.get() ||
                            sharedPcmPaused.get() || seekToken != sharedPcmSeekGen.get()
                        ) continue

                        val expectedDurMs = if (totalFrames > 0L) (totalFrames * 1000L / sr) else 0L
                        val sinceSeek = SystemClock.elapsedRealtime() - lastSharedSeekElapsedMs
                        if (sinceSeek in 0L..1500L && expectedDurMs > 0L && (lastSharedSeekTargetMs + 3000L) < expectedDurMs) {
                            android.util.Log.w(TAG, "Native shared PCM EOF ${sinceSeek}ms after seek to ${lastSharedSeekTargetMs}ms; pausing instead of skipping")
                            sharedPcmPaused.set(true)
                            try { track.pause() } catch (_: Exception) {}
                            stopProgressTicker()
                            _playbackState.update { state ->
                                if (myEpoch != playbackEpoch.get()) state
                                else state.copy(
                                    status = PlayerStatus.PAUSED,
                                    isBitPerfectLocked = false,
                                    dacOutputDescription = "Phone Audio (End of Valid Stream)"
                                )
                            }
                            break
                        }

                        if (isRepeatEnabled) {
                            synchronized(sharedPcmIoLock) {
                                val h = sharedPcmHandle
                                if (h != 0L) {
                                    driver.sharedPcmSeek(h, 0L)
                                    sharedPcmSeekBaseFrame.set(0L)
                                    sharedPcmCurrentFrame.set(0L)
                                    val head = try { track.playbackHeadPosition.toLong() and 0xFFFFFFFFL } catch (_: Exception) { 0L }
                                    sharedPcmHeadBase.set(head)
                                }
                            }
                            continue
                        }
                        withContext(Dispatchers.Main) {
                            if (myGen == sharedPcmGen.get() && myEpoch == playbackEpoch.get()) {
                                val endFrame = _playbackState.value.metadata?.totalFrames ?: totalFrames
                                if (endFrame > 0L) {
                                    _playbackState.update { state ->
                                        state.copy(
                                            currentFrame = endFrame,
                                            metadata = state.metadata?.copy(currentFrame = endFrame)
                                        )
                                    }
                                }
                                stopInternal(resetFrame = false, keepAudioFocus = true)
                                onTrackCompleted?.invoke()
                            }
                        }
                        break
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "Shared native PCM loop error: ${e.message}")
            }
        }
        synchronized(sharedPlayerLock) {
            if (sharedAudioTrack === track) {
                sharedPcmJob = job
            } else {
                job.cancel()
            }
        }
        android.util.Log.i(TAG, "Started shared native PCM AudioTrack: sr=$sr ch=$ch totalFrames=$totalFrames")
        return true
    }

    private fun playSharedMode() {
        val myEpoch = playbackEpoch.get()
        playerScope.launch(Dispatchers.IO) {
            var preparedMp: MediaPlayer? = null
            try {
                operationMutex.withLock {
                    if (myEpoch != playbackEpoch.get()) return@withLock
                    driver.stopPlayback()
                    driver.closeDevice()
                }
                if (myEpoch != playbackEpoch.get()) return@launch

                val uri = currentUri
                val ctx = appContext
                val path = currentPath
                if ((uri == null || ctx == null) && path == null) {
                    withContext(Dispatchers.Main) {
                        if (myEpoch == playbackEpoch.get()) {
                            _playbackState.update { state ->
                                state.copy(
                                    status = PlayerStatus.ERROR,
                                    errorMessage = "No audio source available for shared playback"
                                )
                            }
                        }
                    }
                    return@launch
                }

                // Prefer standalone native PCM decoder (dr_flac/dr_wav/aiff) -> AudioTrack for lossless files
                // to bypass broken OEM MediaPlayer/Extractor seek paths (e.g. Samsung SFLACExtractor).
                if (tryStartSharedNativePcm(myEpoch, uri, ctx, path)) {
                    return@launch
                }

                // Prepare MediaPlayer off the main thread to prevent ANRs.
                val mp = MediaPlayer()
                preparedMp = mp
                mp.setAudioAttributes(
                    AudioAttributes.Builder()
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .build()
                )
                if (uri != null && ctx != null) {
                    mp.setDataSource(ctx, uri)
                } else if (path != null) {
                    mp.setDataSource(path)
                }
                mp.setOnCompletionListener {
                    playerScope.launch(Dispatchers.Main) {
                        if (myEpoch != playbackEpoch.get()) return@launch
                        val curMeta = _playbackState.value.metadata
                        val expectedDurMs = if (curMeta != null && curMeta.durationSeconds > 0.0) {
                            (curMeta.durationSeconds * 1000.0).toLong()
                        } else if (curMeta != null && curMeta.totalFrames > 0L && curMeta.sampleRate > 0) {
                            (curMeta.totalFrames * 1000L / curMeta.sampleRate)
                        } else 0L
                        val sinceSeek = SystemClock.elapsedRealtime() - lastSharedSeekElapsedMs
                        if (sinceSeek in 0L..2500L && expectedDurMs > 0L && (lastSharedSeekTargetMs + 3000L) < expectedDurMs) {
                            android.util.Log.w(
                                TAG,
                                "Ignoring premature MediaPlayer completion ${sinceSeek}ms after seek to ${lastSharedSeekTargetMs}ms (dur=${expectedDurMs}ms)"
                            )
                            val sr = if (curMeta != null && curMeta.sampleRate > 0) curMeta.sampleRate else 44100
                            val targetFrame = (lastSharedSeekTargetMs * sr / 1000L).coerceAtLeast(0L)
                            stopProgressTicker()
                            _playbackState.update { state ->
                                state.copy(
                                    status = PlayerStatus.PAUSED,
                                    currentFrame = targetFrame,
                                    metadata = state.metadata?.copy(currentFrame = targetFrame),
                                    isBitPerfectLocked = false,
                                    dacOutputDescription = "Phone Audio (Seek Paused)"
                                )
                            }
                            return@launch
                        }
                        if (isRepeatEnabled) {
                            try {
                                lastSharedSeekElapsedMs = SystemClock.elapsedRealtime()
                                lastSharedSeekTargetMs = 0L
                                mp.seekTo(0)
                                mp.start()
                            } catch (_: Exception) {
                            }
                        } else {
                            val total = _playbackState.value.metadata?.totalFrames ?: 0L
                            if (total > 0L) {
                                _playbackState.update { state ->
                                    state.copy(
                                        currentFrame = total,
                                        metadata = state.metadata?.copy(currentFrame = total)
                                    )
                                }
                            }
                            stopInternal(resetFrame = false)
                            onTrackCompleted?.invoke()
                        }
                    }
                }
                mp.setOnErrorListener { failedMp, what, extra ->
                    android.util.Log.e(TAG, "Shared MediaPlayer error: what=$what extra=$extra")
                    playerScope.launch(Dispatchers.Main) {
                        if (myEpoch != playbackEpoch.get()) return@launch
                        synchronized(sharedPlayerLock) {
                            if (sharedMediaPlayer === failedMp) {
                                sharedEqualizer?.release()
                                sharedEqualizer = null
                                sharedMediaPlayer = null
                            }
                        }
                        try { failedMp.release() } catch (_: Exception) {}
                        stopProgressTicker()
                        _playbackState.update { state ->
                            state.copy(
                                status = PlayerStatus.ERROR,
                                isBitPerfectLocked = false,
                                errorMessage = "Shared playback error ($what/$extra)"
                            )
                        }
                    }
                    true
                }

                mp.prepare()
                if (myEpoch != playbackEpoch.get()) {
                    try { mp.release() } catch (_: Exception) {}
                    preparedMp = null
                    return@launch
                }

                val curFrame = _playbackState.value.currentFrame.coerceAtLeast(0L)
                val meta = _playbackState.value.metadata
                if (curFrame > 0L && meta != null && meta.sampleRate > 0) {
                    val seekMs = (curFrame * 1000L / meta.sampleRate).toInt().coerceAtLeast(0)
                    lastSharedSeekElapsedMs = SystemClock.elapsedRealtime()
                    lastSharedSeekTargetMs = seekMs.toLong()
                    mp.seekTo(seekMs)
                }

                withContext(Dispatchers.Main) {
                    if (myEpoch != playbackEpoch.get()) {
                        try { mp.release() } catch (_: Exception) {}
                        preparedMp = null
                        return@withContext
                    }
                    releaseSharedPlayer()
                    synchronized(sharedPlayerLock) {
                        sharedMediaPlayer = mp
                    }
                    preparedMp = null
                    applySharedPlayerVolume()
                    applySharedEqualizer(mp.audioSessionId)
                    if (playbackSpeed != 1.0f) {
                        try {
                            val params = mp.playbackParams
                            mp.playbackParams = params.setSpeed(playbackSpeed)
                        } catch (_: Exception) {
                        }
                    }
                    val desc = if (currentDac != null) {
                        "Shared Audio (Mixed via AudioFlinger -> ${currentDac?.deviceName})"
                    } else {
                        "Shared Audio (Standard Android System Output)"
                    }
                    _playbackState.update { state ->
                        state.copy(
                            status = PlayerStatus.PLAYING,
                            isBitPerfectLocked = false,
                            errorMessage = null,
                            dacOutputDescription = desc
                        )
                    }
                    mp.start()
                    startProgressTicker()
                }
            } catch (e: Exception) {
                try { preparedMp?.release() } catch (_: Exception) {}
                android.util.Log.e(TAG, "playSharedMode error: ${e.message}", e)
                withContext(Dispatchers.Main) {
                    if (myEpoch == playbackEpoch.get()) {
                        _playbackState.update { state ->
                            state.copy(
                                status = PlayerStatus.ERROR,
                                isBitPerfectLocked = false,
                                errorMessage = "Shared playback error: ${e.message}"
                            )
                        }
                    }
                }
            }
        }
    }

    fun pause() {
        pausedByFocusLoss = false
        pauseInternal(keepAudioFocus = false)
    }

    private fun pauseInternal(keepAudioFocus: Boolean) {
        if (!keepAudioFocus) {
            abandonAudioFocus()
        }
        val statusIsPlaying = (_playbackState.value.status == PlayerStatus.PLAYING)
        val pcmTrackActive = try {
            synchronized(sharedPlayerLock) { sharedAudioTrack != null && !sharedPcmPaused.get() }
        } catch (_: Exception) {
            false
        }
        val mpIsPlaying = try {
            synchronized(sharedPlayerLock) { sharedMediaPlayer?.isPlaying == true }
        } catch (_: Exception) {
            false
        }
        if (statusIsPlaying || mpIsPlaying || pcmTrackActive) {
            val myEpoch = playbackEpoch.incrementAndGet()
            if (!isUsingNativeDac()) {
                val track = synchronized(sharedPlayerLock) { sharedAudioTrack }
                if (track != null) {
                    sharedPcmPaused.set(true)
                    try {
                        if (track.playState == AudioTrack.PLAYSTATE_PLAYING) track.pause()
                    } catch (_: Exception) {
                    }
                } else {
                    val mp = synchronized(sharedPlayerLock) { sharedMediaPlayer }
                    try {
                        mp?.pause()
                    } catch (_: Exception) {
                    }
                }
                stopProgressTicker()
                val curFrame = currentSharedFrame(_playbackState.value.metadata, _playbackState.value.currentFrame)
                _playbackState.update { state ->
                    state.copy(
                        status = PlayerStatus.PAUSED,
                        metadata = state.metadata?.copy(currentFrame = curFrame),
                        currentFrame = curFrame,
                        isBitPerfectLocked = false,
                        dacOutputDescription = if (currentDac != null) "Shared Mode (Paused)" else "Phone Audio (Paused)"
                    )
                }
                return
            }

            val driverFrame = driver.getCurrentFrame()
            val cur = if (driverFrame >= 0L) driverFrame else _playbackState.value.currentFrame
            stopProgressTicker()
            _playbackState.update { state ->
                state.copy(
                    status = PlayerStatus.PAUSED,
                    metadata = state.metadata?.copy(currentFrame = cur),
                    currentFrame = cur,
                    isBitPerfectLocked = false,
                    dacOutputDescription = standbyDescription()
                )
            }
            playerScope.launch(Dispatchers.IO) {
                try {
                    withTimeout(8000L) {
                        operationMutex.withLock {
                            if (myEpoch == playbackEpoch.get()) {
                                driver.pausePlayback()
                                android.util.Log.i(TAG, "BitPerfectPlayer.pause: native pausePlayback completed")
                            }
                        }
                    }
                } catch (e: Exception) {
                    android.util.Log.e(TAG, "BitPerfectPlayer.pause error: ${e.message}")
                }
            }
        }
    }

    fun resume() {
        if (_playbackState.value.status == PlayerStatus.PAUSED) {
            val focusRes = ensureAudioFocus()
            if (focusRes == AudioManager.AUDIOFOCUS_REQUEST_DELAYED) {
                pausedByFocusLoss = true
                return
            } else if (focusRes == AudioManager.AUDIOFOCUS_REQUEST_FAILED) {
                pausedByFocusLoss = false
                return
            }
            pausedByFocusLoss = false
            val myEpoch = playbackEpoch.get()
            if (!isUsingNativeDac()) {
                val track = synchronized(sharedPlayerLock) { sharedAudioTrack }
                val pcmJobAlive = synchronized(sharedPlayerLock) { sharedPcmJob?.isActive == true }
                val pcmHandleAlive = synchronized(sharedPcmIoLock) { sharedPcmHandle != 0L }
                if (track != null) {
                    if (!pcmJobAlive || !pcmHandleAlive) {
                        android.util.Log.w(TAG, "Shared AudioTrack worker no longer active; restarting shared playback")
                        playSharedMode()
                        return
                    }
                    try {
                        val desc = if (currentDac != null) {
                            "Shared Audio (Mixed via AudioFlinger -> ${currentDac?.deviceName})"
                        } else {
                            "Shared Audio (Phone Speaker / Headset)"
                        }
                        // Instant non-blocking resume: buffered PCM and decoder position are already at pause point.
                        sharedPcmPaused.set(false)
                        _playbackState.update { state ->
                            state.copy(
                                status = PlayerStatus.PLAYING,
                                isBitPerfectLocked = false,
                                errorMessage = null,
                                dacOutputDescription = desc
                            )
                        }
                        if (track.playState != AudioTrack.PLAYSTATE_PLAYING) {
                            track.play()
                        }
                        if (playbackSpeed != 1.0f) {
                            try {
                                track.playbackParams = track.playbackParams.setSpeed(playbackSpeed)
                            } catch (_: Exception) {
                            }
                        }
                        startProgressTicker()
                        return
                    } catch (e: Exception) {
                        android.util.Log.w(TAG, "Shared AudioTrack resume failed, recreating: ${e.message}")
                        playSharedMode()
                        return
                    }
                }
                val mp = synchronized(sharedPlayerLock) { sharedMediaPlayer }
                if (mp != null) {
                    try {
                        val desc = if (currentDac != null) {
                            "Shared Audio (Mixed via AudioFlinger -> ${currentDac?.deviceName})"
                        } else {
                            "Shared Audio (Phone Speaker / Headset)"
                        }
                        // Set status = PLAYING BEFORE starting progress ticker so it does not exit immediately.
                        _playbackState.update { state ->
                            state.copy(
                                status = PlayerStatus.PLAYING,
                                isBitPerfectLocked = false,
                                errorMessage = null,
                                dacOutputDescription = desc
                            )
                        }
                        mp.start()
                        if (playbackSpeed != 1.0f) {
                            try {
                                val params = mp.playbackParams
                                mp.playbackParams = params.setSpeed(playbackSpeed)
                            } catch (_: Exception) {
                            }
                        }
                        startProgressTicker()
                    } catch (e: Exception) {
                        android.util.Log.w(TAG, "Shared resume failed, recreating player: ${e.message}")
                        playSharedMode()
                    }
                } else {
                    playSharedMode()
                }
                return
            }

            playerScope.launch(Dispatchers.IO) {
                var resumed = false
                var aborted = false
                try {
                    withTimeout(8000L) {
                        operationMutex.withLock {
                            if (myEpoch != playbackEpoch.get() || !isUsingNativeDac()) {
                                aborted = true
                                return@withLock
                            }
                            val dac = currentDac
                            if (dac != null && !driver.isDeviceOpen()) {
                                val conn = dac.connection
                                val activeFd = dac.activeFileDescriptor
                                if (conn != null && activeFd >= 0) {
                                    val rawDesc = conn.rawDescriptors ?: ByteArray(0)
                                    driver.openDevice(activeFd, rawDesc, dac.vendorId, dac.productId)
                                }
                            }
                            val resumeFrame = _playbackState.value.currentFrame.coerceAtLeast(0L)
                            if (resumeFrame > 0L) {
                                driver.seek(resumeFrame)
                            }
                            // Pre-apply volume before resumePlayback so DAC registers are configured while muted
                            driver.setVolume(currentHwVolumeFraction, isHardware = true)
                            if (!isHardwareVolume) {
                                driver.setVolume(currentSwVolumeFraction, isHardware = false)
                            } else {
                                driver.setVolume(1.0f, isHardware = false)
                            }
                            resumed = driver.resumePlayback()
                            if (!resumed) {
                                driver.setBufferPreset(bufferPreset)
                                resumed = driver.startPlayback()
                                if (resumed) {
                                    driver.setRepeat(isRepeatEnabled)
                                }
                            }
                        }
                    }
                    if (aborted) return@launch
                    withContext(Dispatchers.Main) {
                        if (myEpoch != playbackEpoch.get()) return@withContext
                        if (resumed) {
                            // Set status = PLAYING BEFORE starting progress ticker.
                            _playbackState.update { state ->
                                state.copy(
                                    status = PlayerStatus.PLAYING,
                                    isBitPerfectLocked = true,
                                    errorMessage = null,
                                    dacOutputDescription = buildDirectOutputDescription(state.metadata)
                                )
                            }
                            startProgressTicker()
                        } else {
                            _playbackState.update { state ->
                                state.copy(
                                    status = PlayerStatus.ERROR,
                                    isBitPerfectLocked = false,
                                    errorMessage = "Failed to resume isochronous streamer"
                                )
                            }
                        }
                    }
                } catch (e: Exception) {
                    android.util.Log.e(TAG, "BitPerfectPlayer.resume error: ${e.message}")
                }
            }
        }
    }

    fun seekToPercent(percent: Float) {
        val meta = _playbackState.value.metadata ?: return
        val totalFrames = if (meta.totalFrames > 0L) {
            meta.totalFrames
        } else if (meta.durationSeconds > 0.0 && meta.sampleRate > 0) {
            (meta.durationSeconds * meta.sampleRate).toLong()
        } else 0L
        val targetFrame = (totalFrames * percent.coerceIn(0f, 1f)).toLong().coerceAtLeast(0L)
        seekToFrame(targetFrame)
    }

    fun seekToMs(positionMs: Long) {
        val safeMs = positionMs.coerceAtLeast(0L)
        val meta = _playbackState.value.metadata
        val sampleRate = if (meta != null && meta.sampleRate > 0) meta.sampleRate else 44100
        val targetFrame = (safeMs * sampleRate) / 1000L
        seekToFrame(targetFrame)
    }

    fun seekToFrame(frameIndex: Long) {
        val myEpoch = playbackEpoch.get()
        val mySeq = seekSeq.incrementAndGet()
        val safeFrame = frameIndex.coerceAtLeast(0L)
        val meta = _playbackState.value.metadata
        val sampleRate = if (meta != null && meta.sampleRate > 0) meta.sampleRate else 44100
        val seekMs = (safeFrame * 1000L / sampleRate).toInt().coerceAtLeast(0)

        if (!isUsingNativeDac()) {
            lastSharedSeekElapsedMs = SystemClock.elapsedRealtime()
            lastSharedSeekTargetMs = seekMs.toLong()
            val track = synchronized(sharedPlayerLock) { sharedAudioTrack }
            if (track != null) {
                val myGen = sharedPcmGen.get()
                sharedPcmSeekGen.incrementAndGet()
                // Run flush + native seek off the main thread so rapid scrubbing never freezes the UI.
                playerScope.launch(Dispatchers.IO) {
                    val seekOk = synchronized(sharedPcmIoLock) {
                        if (myEpoch != playbackEpoch.get() || mySeq != seekSeq.get() || myGen != sharedPcmGen.get()) {
                            return@synchronized true
                        }
                        val h = sharedPcmHandle
                        if (h != 0L) {
                            val wasPlaying = !sharedPcmPaused.get()
                            try {
                                track.pause()
                                track.flush()
                            } catch (_: Exception) {
                            }
                            val r = driver.sharedPcmSeek(h, safeFrame)
                            if (r == 0) {
                                sharedPcmSeekBaseFrame.set(safeFrame)
                                sharedPcmCurrentFrame.set(safeFrame)
                                val head = try { track.playbackHeadPosition.toLong() and 0xFFFFFFFFL } catch (_: Exception) { 0L }
                                sharedPcmHeadBase.set(head)
                            }
                            if (wasPlaying && !sharedPcmPaused.get() && myGen == sharedPcmGen.get()) {
                                try {
                                    track.play()
                                } catch (_: Exception) {
                                }
                            }
                            r == 0
                        } else false
                    }
                    if (!seekOk) {
                        android.util.Log.w(TAG, "seekToFrame native shared PCM seek failed at frame $safeFrame (possibly past valid audio tail)")
                    }
                }
            } else {
                try {
                    synchronized(sharedPlayerLock) {
                        sharedMediaPlayer?.seekTo(seekMs)
                    }
                } catch (e: Exception) {
                    android.util.Log.e(TAG, "seekToMs shared player error: ${e.message}")
                }
            }
        } else {
            playerScope.launch(Dispatchers.IO) {
                try {
                    operationMutex.withLock {
                        if (myEpoch == playbackEpoch.get() && mySeq == seekSeq.get() && isUsingNativeDac()) {
                            driver.seek(safeFrame)
                        }
                    }
                } catch (e: Exception) {
                    android.util.Log.e(TAG, "seekToFrame native error: ${e.message}")
                }
            }
        }
        _playbackState.update { state ->
            if (myEpoch != playbackEpoch.get()) state
            else state.copy(
                currentFrame = safeFrame,
                metadata = state.metadata?.copy(currentFrame = safeFrame)
            )
        }
    }

    fun stop() {
        stopInternal(resetFrame = true)
    }

    private fun stopInternal(resetFrame: Boolean, keepAudioFocus: Boolean = false) {
        pausedByFocusLoss = false
        if (!keepAudioFocus) {
            abandonAudioFocus()
        }
        playbackEpoch.incrementAndGet()
        stopProgressTicker()
        releaseSharedPlayer()
        _playbackState.update { state ->
            val targetFrame = if (resetFrame) 0L else state.currentFrame
            state.copy(
                status = PlayerStatus.STOPPED,
                currentFrame = targetFrame,
                metadata = state.metadata?.copy(currentFrame = targetFrame),
                isBitPerfectLocked = false
            )
        }
        playerScope.launch(Dispatchers.IO) {
            try {
                withTimeout(5000L) {
                    operationMutex.withLock {
                        driver.stopPlayback()
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e(TAG, "BitPerfectPlayer.stop error: ${e.message}")
            }
        }
    }

    fun setExclusiveMode(enabled: Boolean) {
        if (isExclusiveMode == enabled) return
        val myEpoch = playbackEpoch.incrementAndGet()
        val stateBefore = _playbackState.value
        val wasPlaying = (stateBefore.status == PlayerStatus.PLAYING)
        val curFrame = if (!isUsingNativeDac()) {
            currentSharedFrame(stateBefore.metadata, stateBefore.currentFrame)
        } else {
            if (wasPlaying) driver.getCurrentFrame().coerceAtLeast(0L) else stateBefore.currentFrame
        }

        isExclusiveMode = enabled
        stopProgressTicker()

        if (enabled) {
            // Switching Shared -> Exclusive
            releaseSharedPlayer()
            _playbackState.update { state ->
                state.copy(
                    currentFrame = curFrame,
                    metadata = state.metadata?.copy(currentFrame = curFrame),
                    isBitPerfectLocked = false,
                    dacOutputDescription = if (currentDac != null) "${currentDac?.deviceName} (Hardware Bit-Perfect Ready)" else "No DAC Connected"
                )
            }
            val dac = currentDac
            playerScope.launch(Dispatchers.IO) {
                if (dac != null) {
                    val conn = dac.connection
                    val activeFd = dac.activeFileDescriptor
                    if (conn != null && activeFd >= 0) {
                        operationMutex.withLock {
                            if (myEpoch == playbackEpoch.get()) {
                                val rawDesc = conn.rawDescriptors ?: ByteArray(0)
                                driver.openDevice(activeFd, rawDesc, dac.vendorId, dac.productId)
                            }
                        }
                    }
                }
                if (wasPlaying) {
                    withContext(Dispatchers.Main) {
                        if (myEpoch == playbackEpoch.get()) {
                            play()
                        }
                    }
                }
            }
        } else {
            // Switching Exclusive -> Shared
            _playbackState.update { state ->
                state.copy(
                    currentFrame = curFrame,
                    metadata = state.metadata?.copy(currentFrame = curFrame),
                    isBitPerfectLocked = false,
                    dacOutputDescription = if (currentDac != null) "Shared Audio (${currentDac?.deviceName})" else "Shared Android Audio Mode"
                )
            }
            playerScope.launch(Dispatchers.IO) {
                operationMutex.withLock {
                    driver.stopPlayback()
                    driver.closeDevice()
                }
                if (wasPlaying) {
                    withContext(Dispatchers.Main) {
                        if (myEpoch == playbackEpoch.get()) {
                            playSharedMode()
                        }
                    }
                }
            }
        }
    }

    private fun applySharedPlayerVolume() {
        if (!isUsingNativeDac()) {
            val swVol = (if (isHardwareVolume) 1.0f else currentSwVolumeFraction) * focusDuckFactor
            val l = (if (channelBalance <= 0f) 1.0f else 1.0f - channelBalance) * swVol
            val r = (if (channelBalance >= 0f) 1.0f else 1.0f + channelBalance) * swVol
            try {
                synchronized(sharedPlayerLock) {
                    sharedMediaPlayer?.setVolume(l, r)
                }
            } catch (_: Exception) {
            }
        }
    }

    fun setVolume(volume: Float, isHardware: Boolean = false) {
        if (!volume.isFinite()) return
        val clamped = volume.coerceIn(0f, 1f)
        val mySeq = if (isHardware) {
            currentHwVolumeFraction = clamped
            hwVolumeSeq.incrementAndGet()
        } else {
            currentSwVolumeFraction = clamped
            swVolumeSeq.incrementAndGet()
        }
        applySharedPlayerVolume()
        // Never pass a HW/SW volume request down when in Shared mode or non-native fallback.
        if (!isExclusiveMode || currentDac == null || !isNativeStreamLoaded) return
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    val latestSeq = if (isHardware) hwVolumeSeq.get() else swVolumeSeq.get()
                    if (mySeq != latestSeq || !isUsingNativeDac() || !driver.isDeviceOpen()) {
                        return@withLock
                    }
                    driver.setVolume(clamped, isHardware)
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setVolume error: ${e.message}")
            }
        }
    }

    fun adjustVolume(direction: Int, stepDelta: Int = 5) {
        val isHw = if (followActiveModeForVolKeys) isHardwareVolume else true
        val currentStep = if (isHw) {
            Math.round(currentHwVolumeFraction * 100f)
        } else {
            Math.round(currentSwVolumeFraction * 100f)
        }
        val delta = if (direction > 0) stepDelta else -stepDelta
        val newStep = (currentStep + delta).coerceIn(0, 100)
        setVolume(newStep / 100.0f, isHardware = isHw)
        android.util.Log.i(TAG, "BitPerfectPlayer.adjustVolume: dir=$direction, isHw=$isHw (followActive=$followActiveModeForVolKeys), step=$newStep")
        onVolumeChanged?.invoke(newStep, isHw)
    }

    fun restoreVolume(hwFraction: Float, swFraction: Float, isHardwareMode: Boolean) {
        val safeHw = if (hwFraction.isFinite()) hwFraction.coerceIn(0f, 1f) else currentHwVolumeFraction
        val safeSw = if (swFraction.isFinite()) swFraction.coerceIn(0f, 1f) else currentSwVolumeFraction
        currentHwVolumeFraction = safeHw
        currentSwVolumeFraction = safeSw
        this.isHardwareVolume = isHardwareMode
        val myHwSeq = hwVolumeSeq.incrementAndGet()
        val mySwSeq = swVolumeSeq.incrementAndGet()
        applySharedPlayerVolume()
        if (!isExclusiveMode || currentDac == null || !isNativeStreamLoaded) return
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (!isUsingNativeDac() || !driver.isDeviceOpen()) return@withLock
                    if (myHwSeq == hwVolumeSeq.get()) {
                        driver.setVolume(safeHw, isHardware = true)
                    }
                    if (mySwSeq == swVolumeSeq.get()) {
                        if (!isHardwareMode) {
                            driver.setVolume(safeSw, isHardware = false)
                        } else {
                            driver.setVolume(1.0f, isHardware = false)
                        }
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e(TAG, "restoreVolume error: ${e.message}")
            }
        }
    }

    fun setRepeat(enabled: Boolean) {
        isRepeatEnabled = enabled
        val mySeq = repeatSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == repeatSeq.get()) {
                        driver.setRepeat(enabled)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setRepeat error: ${e.message}")
            }
        }
    }

    fun setPersistHwVolOnRelease(persist: Boolean) {
        val mySeq = persistHwVolSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == persistHwVolSeq.get()) {
                        driver.setPersistHwVolOnRelease(persist)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setPersistHwVolOnRelease error: ${e.message}")
            }
        }
    }

    private fun startProgressTicker() {
        stopProgressTicker()
        val tickerEpoch = playbackEpoch.get()
        progressJob = playerScope.launch(Dispatchers.Default) {
            while (isActive && tickerEpoch == playbackEpoch.get() && _playbackState.value.status == PlayerStatus.PLAYING) {
                val meta = _playbackState.value.metadata
                val currentFrame = if (!isUsingNativeDac() && hasActiveSharedPlayer()) {
                    currentSharedFrame(meta, _playbackState.value.currentFrame)
                } else {
                    driver.getCurrentFrame().coerceAtLeast(0L)
                }

                // A-B Repeat Loop Check
                val aMs = abRepeatStartMs
                val bMs = abRepeatEndMs
                if (aMs != null && bMs != null && bMs > aMs) {
                    val currentMs = if (meta != null && meta.sampleRate > 0) {
                        (currentFrame * 1000L / meta.sampleRate)
                    } else {
                        currentFrame
                    }
                    if (currentMs >= bMs) {
                        val startFrame = if (meta != null && meta.sampleRate > 0) {
                            (aMs * meta.sampleRate / 1000L)
                        } else {
                            aMs
                        }
                        seekToFrame(startFrame)
                        delay(100)
                        continue
                    }
                }

                val gaplessSteps = if (isUsingNativeDac()) driver.consumeGaplessAdvance() else 0
                if (gaplessSteps > 0) {
                    repeat(gaplessSteps) {
                        withContext(Dispatchers.Main) {
                            if (tickerEpoch == playbackEpoch.get()) {
                                onGaplessTransitioned?.invoke()
                            }
                        }
                    }
                    delay(100)
                    continue
                }

                if (meta != null && meta.totalFrames > 0L && currentFrame >= meta.totalFrames) {
                    if (isRepeatEnabled) {
                        android.util.Log.i(TAG, "BitPerfectPlayer: Repeat triggered at frame $currentFrame / ${meta.totalFrames}. Seamlessly looping track...")
                        seekToFrame(0L)
                    } else {
                        _playbackState.update { state ->
                            if (tickerEpoch != playbackEpoch.get()) state
                            else {
                                val endFrame = state.metadata?.totalFrames ?: currentFrame
                                state.copy(
                                    currentFrame = endFrame,
                                    metadata = state.metadata?.copy(currentFrame = endFrame)
                                )
                            }
                        }
                        withContext(Dispatchers.Main) {
                            if (tickerEpoch == playbackEpoch.get()) {
                                stopInternal(resetFrame = false, keepAudioFocus = true)
                                onTrackCompleted?.invoke()
                            }
                        }
                        break
                    }
                } else {
                    _playbackState.update { state ->
                        if (tickerEpoch != playbackEpoch.get() || state.status != PlayerStatus.PLAYING) {
                            state
                        } else {
                            state.copy(
                                currentFrame = currentFrame,
                                metadata = state.metadata?.copy(currentFrame = currentFrame)
                            )
                        }
                    }
                }
                delay(if (isUsingNativeDac()) 100L else 250L)
            }
        }
    }

    fun setPlaybackSpeed(speed: Float) {
        if (!speed.isFinite()) return
        val clamped = speed.coerceIn(0.25f, 3.0f)
        playbackSpeed = clamped
        val mySeq = speedSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == speedSeq.get()) {
                        driver.setPlaybackSpeed(clamped)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setPlaybackSpeed native error: ${e.message}")
            }
        }
        try {
            val track = synchronized(sharedPlayerLock) { sharedAudioTrack }
            if (track != null && !sharedPcmPaused.get()) {
                track.playbackParams = track.playbackParams.setSpeed(clamped)
            }
            val mp = synchronized(sharedPlayerLock) { sharedMediaPlayer }
            // Only call setPlaybackParams while actively playing; on a paused MediaPlayer it auto-starts playback.
            if (mp != null && mp.isPlaying) {
                val params = mp.playbackParams
                mp.playbackParams = params.setSpeed(clamped)
            }
        } catch (e: Exception) {
            android.util.Log.e(TAG, "Failed to set playback speed: ${e.message}")
        }
    }

    fun setAbRepeat(startMs: Long?, endMs: Long?) {
        abRepeatStartMs = startMs
        abRepeatEndMs = endMs
    }

    private fun stopProgressTicker() {
        progressJob?.cancel()
        progressJob = null
    }

    fun isUsbBitPerfectActive(): Boolean {
        return isExclusiveMode && currentDac != null && driver.isDeviceOpen()
    }

    fun getTelemetry(): DriverTelemetry? {
        return driver.getTelemetry()
    }

    fun setCrossfeedEnabled(enabled: Boolean) {
        val mySeq = crossfeedSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == crossfeedSeq.get()) {
                        driver.setCrossfeedEnabled(enabled)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setCrossfeedEnabled error: ${e.message}")
            }
        }
    }

    fun queueNextTrack(nextFd: Int, codecType: Int): Boolean {
        val fdTransferred = AtomicBoolean(false)
        return try {
            runBlocking(Dispatchers.IO) {
                withTimeoutOrNull(5000L) {
                    operationMutex.withLock {
                        if (isReleased || !fdTransferred.compareAndSet(false, true)) {
                            false
                        } else {
                            driver.queueNextTrack(nextFd, codecType)
                        }
                    }
                } ?: false
            }
        } catch (e: Exception) {
            if (e is InterruptedException) Thread.currentThread().interrupt()
            android.util.Log.w(TAG, "queueNextTrack error: ${e.message}")
            false
        } finally {
            if (fdTransferred.compareAndSet(false, true)) {
                closeDetachedFd(nextFd)
            }
        }
    }

    fun updateMetadataForSeamlessTransition(newMeta: FlacMetadata) {
        _playbackState.update { current ->
            current.copy(
                metadata = newMeta,
                currentFrame = 0L
            )
        }
    }

    suspend fun prepareNextTrackForQueue(context: Context, uri: Uri, formatHint: String): Pair<Int, Int>? =
        withContext(Dispatchers.IO) {
            if (isReleased) return@withContext null
            try {
                val fmt = formatHint.lowercase(java.util.Locale.US)
                val nativeCodec = when {
                    fmt.contains("flac") -> 1
                    fmt.contains("wav") || fmt.contains("wave") -> 2
                    fmt.contains("dsd") || fmt.contains("dsf") || fmt.contains("dff") -> 3
                    fmt.contains("aif") -> 4
                    else -> 0
                }
                if (nativeCodec > 0) {
                    val pfd = context.contentResolver.openFileDescriptor(uri, "r") ?: return@withContext null
                    return@withContext Pair(pfd.detachFd(), nativeCodec)
                }

                val decoded = decodeAudioToWav(
                    context = context,
                    uri = uri,
                    path = null,
                    filePrefix = "resonance_next_queue",
                    isCancelled = { isReleased || !coroutineContext.isActive }
                ) ?: return@withContext null

                if (isReleased || !coroutineContext.isActive) {
                    unregisterAndDeleteTempWav(decoded.file)
                    return@withContext null
                }

                val wavPfd = try {
                    ParcelFileDescriptor.open(decoded.file, ParcelFileDescriptor.MODE_READ_ONLY)
                } catch (e: Exception) {
                    unregisterAndDeleteTempWav(decoded.file)
                    return@withContext null
                }
                replaceQueuedTempWav(decoded.file)
                Pair(wavPfd.detachFd(), 2)
            } catch (e: Exception) {
                android.util.Log.w(TAG, "prepareNextTrackForQueue failed: ${e.message}")
                null
            }
        }

    fun setReplayGain(enabled: Boolean, gainDb: Float) {
        if (!gainDb.isFinite()) return
        val mySeq = replayGainSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == replayGainSeq.get()) {
                        driver.setReplayGain(enabled, gainDb)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setReplayGain error: ${e.message}")
            }
        }
    }

    fun setParametricEq(
        enabled: Boolean,
        preampDb: Float,
        types: IntArray,
        freqsHz: FloatArray,
        gainsDb: FloatArray,
        qFactors: FloatArray
    ) {
        if (!preampDb.isFinite()) return
        val n = freqsHz.size
        if (types.size != n || gainsDb.size != n || qFactors.size != n) return
        val typesCopy = types.copyOf()
        val freqsCopy = freqsHz.copyOf()
        val gainsCopy = gainsDb.copyOf()
        val qCopy = qFactors.copyOf()
        val mySeq = peqSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == peqSeq.get()) {
                        driver.setParametricEq(enabled, preampDb, typesCopy, freqsCopy, gainsCopy, qCopy)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setParametricEq error: ${e.message}")
            }
        }
    }

    fun loadConvolverIr(context: Context, uri: Uri): Boolean {
        if (isReleased) return false
        val pfd = try {
            context.contentResolver.openFileDescriptor(uri, "r") ?: return false
        } catch (e: Exception) {
            android.util.Log.w(TAG, "loadConvolverIr open error: ${e.message}")
            return false
        }
        val fd = try {
            pfd.detachFd()
        } catch (e: Exception) {
            try { pfd.close() } catch (_: Exception) {}
            return false
        }
        val fdTransferred = AtomicBoolean(false)
        return try {
            runBlocking(Dispatchers.IO) {
                withTimeoutOrNull(8000L) {
                    operationMutex.withLock {
                        if (isReleased || !fdTransferred.compareAndSet(false, true)) {
                            false
                        } else {
                            driver.loadConvolverIrFd(fd)
                        }
                    }
                } ?: false
            }
        } catch (e: Exception) {
            if (e is InterruptedException) Thread.currentThread().interrupt()
            android.util.Log.w(TAG, "loadConvolverIr error: ${e.message}")
            false
        } finally {
            if (fdTransferred.compareAndSet(false, true)) {
                closeDetachedFd(fd)
            }
        }
    }

    fun setConvolverEnabled(enabled: Boolean, gainDb: Float = 0f) {
        if (!gainDb.isFinite()) return
        val mySeq = convolverSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == convolverSeq.get()) {
                        driver.setConvolverEnabled(enabled, gainDb)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setConvolverEnabled error: ${e.message}")
            }
        }
    }

    fun setCrossfadeMs(crossfadeMs: Int) {
        val safeMs = crossfadeMs.coerceAtLeast(0)
        val mySeq = crossfadeSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == crossfadeSeq.get()) {
                        driver.setCrossfadeMs(safeMs)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setCrossfadeMs error: ${e.message}")
            }
        }
    }

    fun setEqualizerEnabled(enabled: Boolean) {
        isEqualizerEnabled = enabled
        val mySeq = eqEnabledSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == eqEnabledSeq.get()) {
                        driver.setEqualizerEnabled(enabled)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setEqualizerEnabled error: ${e.message}")
            }
        }
        try {
            synchronized(sharedPlayerLock) {
                sharedEqualizer?.enabled = enabled
            }
        } catch (_: Exception) {
        }
    }

    fun setEqualizerBands(preampDb: Float, bandGains: FloatArray) {
        if (bandGains.size != 10 || !preampDb.isFinite()) return
        val gainsCopy = bandGains.copyOf()
        eqPreampDb = preampDb
        eqBandGains = gainsCopy
        val mySeq = eqBandsSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == eqBandsSeq.get()) {
                        driver.setEqualizerBands(preampDb, gainsCopy)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setEqualizerBands error: ${e.message}")
            }
        }
        val eq = synchronized(sharedPlayerLock) { sharedEqualizer } ?: return
        try {
            val numBands = eq.numberOfBands
            val minLevel = eq.bandLevelRange[0]
            val maxLevel = eq.bandLevelRange[1]
            for (i in 0 until numBands.toInt()) {
                val mappedIdx = ((i.toFloat() / (numBands - 1).coerceAtLeast(1)) * 9).toInt().coerceIn(0, 9)
                val gainDb = gainsCopy[mappedIdx] + preampDb
                val mb = (gainDb * 100).toInt().coerceIn(minLevel.toInt(), maxLevel.toInt())
                eq.setBandLevel(i.toShort(), mb.toShort())
            }
        } catch (_: Exception) {
        }
    }

    fun setChannelBalance(balance: Float) {
        if (!balance.isFinite()) return
        val clamped = balance.coerceIn(-1.0f, 1.0f)
        channelBalance = clamped
        val mySeq = balanceSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == balanceSeq.get()) {
                        driver.setChannelBalance(clamped)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setChannelBalance error: ${e.message}")
            }
        }
        applySharedPlayerVolume()
    }

    fun setCutoffFilter(
        enabled: Boolean,
        hpFreqHz: Float,
        hpGainDb: Float,
        lpFreqHz: Float,
        lpGainDb: Float
    ) {
        if (!hpFreqHz.isFinite() || !hpGainDb.isFinite() || !lpFreqHz.isFinite() || !lpGainDb.isFinite()) {
            return
        }
        val mySeq = cutoffSeq.incrementAndGet()
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    if (mySeq == cutoffSeq.get()) {
                        driver.setCutoffFilter(enabled, hpFreqHz, hpGainDb, lpFreqHz, lpGainDb)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.w(TAG, "setCutoffFilter error: ${e.message}")
            }
        }
    }

    private fun applySharedEqualizer(audioSessionId: Int) {
        try {
            synchronized(sharedPlayerLock) {
                sharedEqualizer?.release()
                sharedEqualizer = null
                if (audioSessionId > 0) {
                    val eq = Equalizer(0, audioSessionId)
                    val numBands = eq.numberOfBands
                    val minLevel = eq.bandLevelRange[0]
                    val maxLevel = eq.bandLevelRange[1]
                    eq.enabled = isEqualizerEnabled
                    if (isEqualizerEnabled) {
                        val gainsSnapshot = eqBandGains
                        val preampSnapshot = eqPreampDb
                        for (i in 0 until numBands.toInt()) {
                            val mappedIdx = ((i.toFloat() / (numBands - 1).coerceAtLeast(1)) * 9).toInt().coerceIn(0, 9)
                            val gainDb = gainsSnapshot[mappedIdx] + preampSnapshot
                            val mb = (gainDb * 100).toInt().coerceIn(minLevel.toInt(), maxLevel.toInt())
                            eq.setBandLevel(i.toShort(), mb.toShort())
                        }
                    }
                    sharedEqualizer = eq
                }
            }
        } catch (e: Exception) {
            android.util.Log.w(TAG, "applySharedEqualizer: ${e.message}")
        }
    }

    fun getSpectrumBands(outBands: FloatArray): Boolean {
        if (outBands.size < 24) return false
        return if (isUsingNativeDac()) {
            driver.getSpectrumBands(outBands)
        } else false
    }

    fun release() {
        isReleased = true
        pausedByFocusLoss = false
        abandonAudioFocus()
        playbackEpoch.incrementAndGet()
        stopProgressTicker()
        releaseSharedPlayer()
        val scopeJob = playerScope.coroutineContext[Job]
        playerScope.cancel()
        val finalizeRelease = {
            try {
                runBlocking(Dispatchers.IO) {
                    withTimeoutOrNull(3000L) {
                        scopeJob?.join()
                        operationMutex.withLock {
                            driver.stopPlayback()
                            driver.closeDevice()
                        }
                    }
                }
            } catch (_: Exception) {
            }
            deleteAllActiveTempWavs()
            driver.release()
        }
        if (Looper.myLooper() == Looper.getMainLooper()) {
            Thread(finalizeRelease, "BitPerfectRelease").start()
        } else {
            finalizeRelease()
        }
    }
}
