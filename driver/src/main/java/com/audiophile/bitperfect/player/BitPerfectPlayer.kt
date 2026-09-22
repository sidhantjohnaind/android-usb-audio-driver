package com.audiophile.bitperfect.player

import android.content.Context
import android.net.Uri
import com.audiophile.bitperfect.usb.UsbAudioDriver
import com.audiophile.bitperfect.usb.UsbDacDevice
import com.audiophile.bitperfect.usb.DriverTelemetry
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock

class BitPerfectPlayer(private val driver: UsbAudioDriver) {

    private val _playbackState = MutableStateFlow(PlaybackState())
    val playbackState: StateFlow<PlaybackState> = _playbackState.asStateFlow()

    private var currentDac: UsbDacDevice? = null
    var isExclusiveMode: Boolean = true
        private set
    var bufferPreset: Int = 1
        private set
    private var sharedMediaPlayer: android.media.MediaPlayer? = null
    private var currentUri: Uri? = null
    private var currentPath: String? = null
    private var appContext: Context? = null

    fun setBufferPreset(preset: Int) {
        bufferPreset = preset.coerceIn(0, 2)
        driver.setBufferPreset(bufferPreset)
    }

    var isRepeatEnabled: Boolean = false
    var currentHwVolumeFraction: Float = 1.0f
    var currentSwVolumeFraction: Float = 1.0f
    var isHardwareVolume: Boolean = false
    var followActiveModeForVolKeys: Boolean = true
    var onVolumeChanged: ((step: Int, isHardware: Boolean) -> Unit)? = null
    private var progressJob: Job? = null
    private val playerScope = CoroutineScope(Dispatchers.Main + SupervisorJob())
    private val operationMutex = Mutex()

    fun attachDac(dac: UsbDacDevice) {
        currentDac = dac
        if (!isExclusiveMode) {
            val currentMeta = _playbackState.value.metadata
            _playbackState.value = _playbackState.value.copy(
                status = if (currentMeta != null) PlayerStatus.TRACK_LOADED else PlayerStatus.DAC_CONNECTED,
                dacOutputDescription = "${dac.deviceName} (Shared Mode - Android Audio)",
                errorMessage = null
            )
            return
        }
        val isDeviceAlreadyOpen = driver.isDeviceOpen()
        if (currentDac?.fileDescriptor == dac.fileDescriptor && isDeviceAlreadyOpen && _playbackState.value.status != PlayerStatus.NO_DAC && _playbackState.value.status != PlayerStatus.ERROR) {
            return
        }
        val connection = dac.connection
        if (connection != null) {
            val rawDesc = connection.rawDescriptors ?: ByteArray(0)
            val success = driver.openDevice(dac.fileDescriptor, rawDesc, dac.vendorId, dac.productId)
            android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer.attachDac: openDevice returned $success")
            if (success) {
                dac.capabilities = driver.getDacCapabilities()
                val cap = dac.capabilities
                val maxRateKhz = cap?.supportedRates?.maxOrNull()?.let { "${it / 1000} kHz" } ?: "384 kHz"
                val bitRes = cap?.bitResolution ?: 24
                val currentMeta = _playbackState.value.metadata
                _playbackState.value = _playbackState.value.copy(
                    status = if (currentMeta != null) PlayerStatus.TRACK_LOADED else PlayerStatus.DAC_CONNECTED,
                    dacOutputDescription = "${dac.deviceName} ($maxRateKhz / $bitRes-bit Locked)",
                    errorMessage = null
                )
            } else {
                _playbackState.value = _playbackState.value.copy(
                    status = PlayerStatus.ERROR,
                    errorMessage = "Failed to parse USB Audio Class descriptors for ${dac.deviceName}"
                )
            }
        }
    }

    fun detachDac() {
        stop()
        driver.closeDevice()
        currentDac = null
        _playbackState.value = PlaybackState(
            status = PlayerStatus.NO_DAC,
            dacOutputDescription = "No DAC Connected"
        )
    }

    suspend fun pauseAndReleaseUsbToAndroid() {
        val wasPlaying = (_playbackState.value.status == PlayerStatus.PLAYING)
        val cur = if (wasPlaying) driver.getCurrentFrame() else _playbackState.value.currentFrame
        stopProgressTicker()
        withContext(Dispatchers.Main) {
            val currentMeta = _playbackState.value.metadata
            _playbackState.value = _playbackState.value.copy(
                status = if (currentMeta != null) PlayerStatus.PAUSED else PlayerStatus.DAC_CONNECTED,
                currentFrame = cur,
                isBitPerfectLocked = false,
                dacOutputDescription = "Released to Android OS (System Audio Active)"
            )
        }
        withContext(Dispatchers.IO) {
            try {
                withTimeout(8000) {
                    operationMutex.withLock {
                        driver.pausePlayback()
                        driver.closeDevice()
                        android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer: pauseAndReleaseUsbToAndroid completed, driver closed and interfaces released")
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "BitPerfectPlayer: pauseAndReleaseUsbToAndroid error: ${e.message}")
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
        val savedFrame = _playbackState.value.currentFrame
        stopProgressTicker()
        val currentMeta = _playbackState.value.metadata
        _playbackState.value = _playbackState.value.copy(
            status = if (currentMeta != null) PlayerStatus.PAUSED else PlayerStatus.DAC_CONNECTED,
            currentFrame = savedFrame,
            isBitPerfectLocked = false,
            dacOutputDescription = "Released to Android OS (System Audio Active)"
        )
        playerScope.launch(Dispatchers.IO) {
            try {
                withTimeout(8000) {
                    operationMutex.withLock {
                        driver.pausePlayback()
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "BitPerfectPlayer.releaseExclusiveControl error: ${e.message}")
            }
        }
    }

    fun loadTrack(context: Context, uri: Uri): Boolean {
        if (_playbackState.value.status == PlayerStatus.PLAYING || _playbackState.value.status == PlayerStatus.PAUSED) {
            stop()
        }
        currentUri = uri
        currentPath = null
        appContext = context.applicationContext

        return try {
            val pfd = context.contentResolver.openFileDescriptor(uri, "r")
            if (pfd != null) {
                val fd = pfd.detachFd()
                val loaded = driver.loadFlac(fd)
                android.util.Log.i("BitPerfectDriver", "loadTrack: loaded=$loaded, fd=$fd")
                if (loaded) {
                    val meta = driver.getFlacMetadata()
                    _playbackState.value = _playbackState.value.copy(
                        status = PlayerStatus.TRACK_LOADED,
                        metadata = meta,
                        currentFrame = 0L,
                        errorMessage = null
                    )
                    true
                } else {
                    _playbackState.value = _playbackState.value.copy(
                        status = PlayerStatus.ERROR,
                        errorMessage = "Failed to decode audio stream from URI"
                    )
                    false
                }
            } else {
                false
            }
        } catch (e: Exception) {
            _playbackState.value = _playbackState.value.copy(
                status = PlayerStatus.ERROR,
                errorMessage = "Error opening file: ${e.message}"
            )
            false
        }
    }

    fun loadTrack(path: String): Boolean {
        if (_playbackState.value.status == PlayerStatus.PLAYING || _playbackState.value.status == PlayerStatus.PAUSED) {
            stop()
        }
        currentPath = path
        currentUri = null
        val loaded = driver.loadFlac(path)
        android.util.Log.i("BitPerfectDriver", "loadTrack path: loaded=$loaded, path=$path")
        if (loaded) {
            val meta = driver.getFlacMetadata()
            _playbackState.value = _playbackState.value.copy(
                status = PlayerStatus.TRACK_LOADED,
                metadata = meta,
                currentFrame = 0L,
                errorMessage = null
            )
            return true
        } else {
            _playbackState.value = _playbackState.value.copy(
                status = PlayerStatus.ERROR,
                errorMessage = "Failed to load audio file: $path"
            )
            return false
        }
    }

    fun play() {
        android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer.play() called: exclusive=$isExclusiveMode, dac=$currentDac, status=${_playbackState.value.status}")
        val currentState = _playbackState.value
        if (currentState.metadata == null) {
            _playbackState.value = currentState.copy(errorMessage = "Cannot play: No audio track loaded")
            return
        }

        if (!isExclusiveMode) {
            playSharedMode()
            return
        }

        val dac = currentDac
        if (dac == null) {
            _playbackState.value = currentState.copy(errorMessage = "Cannot play in Exclusive Mode: No USB DAC attached")
            return
        }

        if (!driver.isDeviceOpen()) {
            val conn = dac.connection
            if (conn != null) {
                val rawDesc = conn.rawDescriptors ?: ByteArray(0)
                val reopened = driver.openDevice(dac.fileDescriptor, rawDesc, dac.vendorId, dac.productId)
                android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer.play: re-opened device returned $reopened")
            }
        }

        playerScope.launch(Dispatchers.IO) {
            try {
                withTimeout(10000) {
                    operationMutex.withLock {
                        android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer.play: acquired lock, starting playback...")
                        val resumeFrame = _playbackState.value.currentFrame
                        if (resumeFrame > 0) {
                            driver.seek(resumeFrame)
                            android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer.play: pre-seeked to frame $resumeFrame BEFORE startPlayback")
                        }
                        // Pre-apply volume before startPlayback so DAC registers are configured while muted
                        driver.setVolume(currentHwVolumeFraction, isHardware = true)
                        if (!isHardwareVolume) {
                            driver.setVolume(currentSwVolumeFraction, isHardware = false)
                        } else {
                            driver.setVolume(1.0f, isHardware = false)
                        }
                        driver.setBufferPreset(bufferPreset)
                        val started = driver.startPlayback()
                        android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer.play: driver.startPlayback returned $started")
                        if (started) {
                            driver.setRepeat(isRepeatEnabled)
                        } else {
                            driver.stopPlayback()
                        }
                        withContext(Dispatchers.Main) {
                            val state = _playbackState.value
                            if (started) {
                                val meta = state.metadata
                                val isDsd = meta?.artist?.contains("DSD") == true
                                val desc = if (isDsd && meta != null) {
                                    "Bit-Perfect Direct: ${meta.artist} (DoP 1.1 @ ${meta.sampleRate / 1000.0} kHz)"
                                } else {
                                    "Bit-Perfect Direct: ${meta?.let { it.sampleRate / 1000.0 } ?: 48.0} kHz / ${meta?.bitsPerSample ?: 24}-bit PCM"
                                }
                                _playbackState.value = state.copy(
                                    status = PlayerStatus.PLAYING,
                                    isBitPerfectLocked = true,
                                    errorMessage = null,
                                    dacOutputDescription = desc
                                )
                                startProgressTicker()
                            } else {
                                _playbackState.value = state.copy(
                                    status = PlayerStatus.ERROR,
                                    errorMessage = "Failed to negotiate DAC alternate setting or start isochronous streamer"
                                )
                            }
                        }
                    }
                }
            } catch (e: TimeoutCancellationException) {
                android.util.Log.e("BitPerfectDriver", "BitPerfectPlayer.play timed out waiting for operationMutex!")
                withContext(Dispatchers.Main) {
                    _playbackState.value = _playbackState.value.copy(
                        status = PlayerStatus.ERROR,
                        errorMessage = "Player operation timed out. Please try again."
                    )
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "BitPerfectPlayer.play error: ${e.message}", e)
            }
        }
    }

    private fun playSharedMode() {
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    // Release exclusive USB interfaces back to Android OS kernel snd-usb-audio
                    driver.stopPlayback()
                    driver.closeDevice()

                    withContext(Dispatchers.Main) {
                        try {
                            sharedMediaPlayer?.release()
                        } catch (e: Exception) {}

                        val mp = android.media.MediaPlayer().apply {
                            setAudioAttributes(
                                android.media.AudioAttributes.Builder()
                                    .setContentType(android.media.AudioAttributes.CONTENT_TYPE_MUSIC)
                                    .setUsage(android.media.AudioAttributes.USAGE_MEDIA)
                                    .build()
                            )
                            val uri = currentUri
                            val ctx = appContext
                            val path = currentPath
                            if (uri != null && ctx != null) {
                                setDataSource(ctx, uri)
                            } else if (path != null) {
                                setDataSource(path)
                            } else {
                                _playbackState.value = _playbackState.value.copy(
                                    status = PlayerStatus.ERROR,
                                    errorMessage = "No audio source available for shared playback"
                                )
                                return@withContext
                            }

                            setOnCompletionListener {
                                if (isRepeatEnabled) {
                                    seekTo(0)
                                    start()
                                } else {
                                    stop()
                                }
                            }
                            prepare()

                            val curFrame = _playbackState.value.currentFrame
                            val meta = _playbackState.value.metadata
                            if (curFrame > 0 && meta != null && meta.sampleRate > 0) {
                                val seekMs = (curFrame * 1000L / meta.sampleRate).toInt()
                                seekTo(seekMs)
                            }
                            val swVol = if (isHardwareVolume) 1.0f else currentSwVolumeFraction
                            setVolume(swVol, swVol)
                            start()
                        }
                        sharedMediaPlayer = mp

                        val desc = if (currentDac != null) {
                            "Shared Audio (Mixed via AudioFlinger -> ${currentDac?.deviceName})"
                        } else {
                            "Shared Audio (Standard Android System Output)"
                        }

                        _playbackState.value = _playbackState.value.copy(
                            status = PlayerStatus.PLAYING,
                            isBitPerfectLocked = false,
                            errorMessage = null,
                            dacOutputDescription = desc
                        )
                        startProgressTicker()
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "playSharedMode error: ${e.message}", e)
                withContext(Dispatchers.Main) {
                    _playbackState.value = _playbackState.value.copy(
                        status = PlayerStatus.ERROR,
                        errorMessage = "Shared playback error: ${e.message}"
                    )
                }
            }
        }
    }

    fun pause() {
        if (_playbackState.value.status == PlayerStatus.PLAYING) {
            if (!isExclusiveMode) {
                try {
                    sharedMediaPlayer?.pause()
                } catch (e: Exception) {}
                stopProgressTicker()
                val meta = _playbackState.value.metadata
                val currentMs = try { sharedMediaPlayer?.currentPosition?.toLong() ?: 0L } catch (e: Exception) { 0L }
                val curFrame = if (meta != null && meta.sampleRate > 0) {
                    (currentMs * meta.sampleRate / 1000L)
                } else {
                    _playbackState.value.currentFrame
                }
                _playbackState.value = _playbackState.value.copy(
                    status = PlayerStatus.PAUSED,
                    currentFrame = curFrame,
                    isBitPerfectLocked = false,
                    dacOutputDescription = "Shared Mode (Paused)"
                )
                return
            }
            val cur = driver.getCurrentFrame()
            stopProgressTicker()
            _playbackState.value = _playbackState.value.copy(
                status = PlayerStatus.PAUSED,
                currentFrame = cur,
                isBitPerfectLocked = false,
                dacOutputDescription = "Bit-Perfect Standby (Released to Android)"
            )
            // Actually stop the native streamer and release USB interfaces back to kernel
            playerScope.launch(Dispatchers.IO) {
                try {
                    withTimeout(8000) {
                        operationMutex.withLock {
                            driver.pausePlayback()
                            android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer.pause: native pausePlayback completed, interfaces released to kernel")
                        }
                    }
                } catch (e: Exception) {
                    android.util.Log.e("BitPerfectDriver", "BitPerfectPlayer.pause error: ${e.message}")
                }
            }
        }
    }

    fun resume() {
        if (_playbackState.value.status == PlayerStatus.PAUSED) {
            if (!isExclusiveMode) {
                try {
                    sharedMediaPlayer?.start()
                } catch (e: Exception) {}
                startProgressTicker()
                val desc = if (currentDac != null) {
                    "Shared Audio (Mixed via AudioFlinger -> ${currentDac?.deviceName})"
                } else {
                    "Shared Audio (Standard Android System Output)"
                }
                _playbackState.value = _playbackState.value.copy(
                    status = PlayerStatus.PLAYING,
                    isBitPerfectLocked = false,
                    errorMessage = null,
                    dacOutputDescription = desc
                )
                return
            }
            playerScope.launch(Dispatchers.IO) {
                try {
                    withTimeout(5000) {
                        operationMutex.withLock {
                            // Pre-apply volume before resumePlayback so DAC registers are configured while muted
                            driver.setVolume(currentHwVolumeFraction, isHardware = true)
                            if (!isHardwareVolume) {
                                driver.setVolume(currentSwVolumeFraction, isHardware = false)
                            } else {
                                driver.setVolume(1.0f, isHardware = false)
                            }
                            val resumed = driver.resumePlayback()
                            withContext(Dispatchers.Main) {
                                if (resumed) {
                                    startProgressTicker()
                                    val meta = _playbackState.value.metadata
                                     val isDsd = meta?.artist?.contains("DSD") == true
                                     val desc = if (isDsd && meta != null) {
                                         "Bit-Perfect Direct: ${meta.artist} (DoP 1.1 @ ${meta.sampleRate / 1000.0} kHz)"
                                     } else {
                                         if (meta != null) "Bit-Perfect Direct: ${meta.sampleRate / 1000.0} kHz / ${meta.bitsPerSample}-bit PCM" else "Bit-Perfect Direct"
                                     }
                                    _playbackState.value = _playbackState.value.copy(
                                        status = PlayerStatus.PLAYING,
                                        isBitPerfectLocked = true,
                                        errorMessage = null,
                                        dacOutputDescription = desc
                                    )
                                } else {
                                    _playbackState.value = _playbackState.value.copy(
                                        status = PlayerStatus.ERROR,
                                        errorMessage = "Failed to resume isochronous streamer"
                                    )
                                }
                            }
                        }
                    }
                } catch (e: Exception) {
                    android.util.Log.e("BitPerfectDriver", "BitPerfectPlayer.resume error: ${e.message}")
                }
            }
        }
    }

    fun seekToPercent(percent: Float) {
        val meta = _playbackState.value.metadata ?: return
        val targetFrame = (meta.totalFrames * percent.coerceIn(0f, 1f)).toLong()
        seekToFrame(targetFrame)
    }

    fun seekToFrame(frameIndex: Long) {
        if (!isExclusiveMode) {
            val meta = _playbackState.value.metadata
            if (meta != null && meta.sampleRate > 0) {
                val seekMs = (frameIndex * 1000L / meta.sampleRate).toInt()
                try {
                    sharedMediaPlayer?.seekTo(seekMs)
                } catch (e: Exception) {}
            }
            _playbackState.value = _playbackState.value.copy(currentFrame = frameIndex)
            return
        }
        driver.seek(frameIndex)
        _playbackState.value = _playbackState.value.copy(currentFrame = frameIndex)
    }

    fun stop() {
        stopProgressTicker()
        if (sharedMediaPlayer != null) {
            try {
                sharedMediaPlayer?.stop()
                sharedMediaPlayer?.release()
            } catch (e: Exception) {}
            sharedMediaPlayer = null
        }
        _playbackState.value = _playbackState.value.copy(
            status = if (currentDac != null) PlayerStatus.DAC_CONNECTED else PlayerStatus.NO_DAC,
            currentFrame = 0L,
            isBitPerfectLocked = false
        )
        playerScope.launch(Dispatchers.IO) {
            try {
                withTimeout(5000) {
                    operationMutex.withLock {
                        driver.stopPlayback()
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "BitPerfectPlayer.stop error: ${e.message}")
            }
        }
    }

    fun setExclusiveMode(enabled: Boolean) {
        if (isExclusiveMode == enabled) return
        isExclusiveMode = enabled
        val wasPlaying = (_playbackState.value.status == PlayerStatus.PLAYING)
        val curFrame = _playbackState.value.currentFrame

        if (enabled) {
            // Switching Shared -> Exclusive
            try {
                sharedMediaPlayer?.stop()
                sharedMediaPlayer?.release()
            } catch (e: Exception) {}
            sharedMediaPlayer = null

            val dac = currentDac
            if (dac != null) {
                val conn = dac.connection
                if (conn != null) {
                    val rawDesc = conn.rawDescriptors ?: ByteArray(0)
                    driver.openDevice(dac.fileDescriptor, rawDesc, dac.vendorId, dac.productId)
                }
            }

            if (wasPlaying) {
                _playbackState.value = _playbackState.value.copy(currentFrame = curFrame)
                play()
            } else {
                _playbackState.value = _playbackState.value.copy(
                    isBitPerfectLocked = false,
                    dacOutputDescription = if (currentDac != null) "${currentDac?.deviceName} (Hardware Bit-Perfect Ready)" else "No DAC Connected"
                )
            }
        } else {
            // Switching Exclusive -> Shared
            val frame = if (wasPlaying) driver.getCurrentFrame() else curFrame
            driver.stopPlayback()
            driver.closeDevice()

            _playbackState.value = _playbackState.value.copy(
                currentFrame = frame,
                isBitPerfectLocked = false,
                dacOutputDescription = if (currentDac != null) "Shared Audio (${currentDac?.deviceName})" else "Shared Android Audio Mode"
            )

            if (wasPlaying) {
                playSharedMode()
            }
        }
    }

    fun setVolume(volume: Float, isHardware: Boolean = false) {
        if (isHardware) {
            currentHwVolumeFraction = volume.coerceIn(0f, 1f)
        } else {
            currentSwVolumeFraction = volume.coerceIn(0f, 1f)
        }
        if (!isExclusiveMode) {
            val swVol = if (isHardwareVolume) 1.0f else currentSwVolumeFraction
            try {
                sharedMediaPlayer?.setVolume(swVol, swVol)
            } catch (e: Exception) {}
        }
        playerScope.launch(Dispatchers.IO) {
            driver.setVolume(volume, isHardware)
        }
    }

    fun adjustVolume(direction: Int, stepDelta: Int = 5) {
        val isHw = if (followActiveModeForVolKeys) isHardwareVolume else true
        val currentStep = if (isHw) {
            Math.round(currentHwVolumeFraction * 100f).toInt()
        } else {
            Math.round(currentSwVolumeFraction * 100f).toInt()
        }
        val delta = if (direction > 0) stepDelta else -stepDelta
        val newStep = (currentStep + delta).coerceIn(0, 100)
        setVolume(newStep / 100.0f, isHardware = isHw)
        android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer.adjustVolume: dir=$direction, isHw=$isHw (followActive=$followActiveModeForVolKeys), step=$newStep")
        onVolumeChanged?.invoke(newStep, isHw)
    }

    fun restoreVolume(hwFraction: Float, swFraction: Float, isHardwareMode: Boolean) {
        currentHwVolumeFraction = hwFraction.coerceIn(0f, 1f)
        currentSwVolumeFraction = swFraction.coerceIn(0f, 1f)
        this.isHardwareVolume = isHardwareMode
        if (!isExclusiveMode) {
            val swVol = if (isHardwareMode) 1.0f else currentSwVolumeFraction
            try {
                sharedMediaPlayer?.setVolume(swVol, swVol)
            } catch (e: Exception) {}
        }
        playerScope.launch(Dispatchers.IO) {
            try {
                operationMutex.withLock {
                    driver.setVolume(currentHwVolumeFraction, isHardware = true)
                    if (!isHardwareMode) {
                        driver.setVolume(currentSwVolumeFraction, isHardware = false)
                    } else {
                        driver.setVolume(1.0f, isHardware = false)
                    }
                }
            } catch (e: Exception) {
                android.util.Log.e("BitPerfectDriver", "restoreVolume error: ${e.message}")
            }
        }
    }

    fun setRepeat(enabled: Boolean) {
        isRepeatEnabled = enabled
        playerScope.launch(Dispatchers.IO) {
            driver.setRepeat(enabled)
        }
    }

    fun setPersistHwVolOnRelease(persist: Boolean) {
        playerScope.launch(Dispatchers.IO) {
            driver.setPersistHwVolOnRelease(persist)
        }
    }

    private fun startProgressTicker() {
        stopProgressTicker()
        progressJob = playerScope.launch {
            while (isActive) {
                val meta = _playbackState.value.metadata
                val currentFrame = if (!isExclusiveMode && sharedMediaPlayer != null) {
                    val ms = try { sharedMediaPlayer?.currentPosition?.toLong() ?: 0L } catch (e: Exception) { 0L }
                    if (meta != null && meta.sampleRate > 0) {
                        (ms * meta.sampleRate / 1000L)
                    } else {
                        ms
                    }
                } else {
                    driver.getCurrentFrame()
                }

                if (meta != null && meta.totalFrames > 0) {
                    if (currentFrame >= meta.totalFrames) {
                        if (isRepeatEnabled) {
                            android.util.Log.i("BitPerfectDriver", "BitPerfectPlayer: Repeat triggered at frame $currentFrame / ${meta.totalFrames}. Seamlessly looping track...")
                            seekToFrame(0L)
                        } else {
                            stop()
                            break
                        }
                    } else {
                        _playbackState.value = _playbackState.value.copy(currentFrame = currentFrame)
                    }
                } else {
                    _playbackState.value = _playbackState.value.copy(currentFrame = currentFrame)
                }
                delay(100)
            }
        }
    }

    private fun stopProgressTicker() {
        progressJob?.cancel()
        progressJob = null
    }

    fun getTelemetry(): DriverTelemetry? {
        return driver.getTelemetry()
    }

    fun setCrossfeedEnabled(enabled: Boolean) {
        playerScope.launch(Dispatchers.IO) {
            driver.setCrossfeedEnabled(enabled)
        }
    }

    fun queueNextTrack(nextFd: Int, codecType: Int): Boolean {
        return driver.queueNextTrack(nextFd, codecType)
    }

    fun release() {
        stop()
        playerScope.cancel()
        driver.release()
    }
}
