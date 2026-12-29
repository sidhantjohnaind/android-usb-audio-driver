package com.audiophile.bitperfect.usb

import android.os.ParcelFileDescriptor
import com.audiophile.bitperfect.player.FlacMetadata
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.locks.ReentrantReadWriteLock

/**
 * Kotlin interface to the native C USB Audio Class (UAC1 & UAC2) driver and audio decoders.
 */
class UsbAudioDriver {

    private val nativeContext = AtomicLong(0L)
    private val contextLock = ReentrantReadWriteLock()

    companion object {
        @Volatile
        private var isLibraryLoaded: Boolean = false

        init {
            isLibraryLoaded = try {
                System.loadLibrary("usb_audio_driver")
                true
            } catch (e: UnsatisfiedLinkError) {
                System.err.println("Failed to load native library usb_audio_driver: ${e.message}")
                false
            }
        }

        private fun closeDetachedFd(fd: Int) {
            if (fd < 0) return
            try {
                ParcelFileDescriptor.adoptFd(fd).close()
            } catch (_: Exception) {
            }
        }

        @JvmStatic
        fun resetDeviceFd(fd: Int): Boolean {
            if (!isLibraryLoaded || fd < 0) return false
            return nativeResetDeviceFd(fd)
        }

        @JvmStatic
        private external fun nativeResetDeviceFd(fd: Int): Boolean

        @JvmStatic
        fun resetBus(fd: Int): Boolean {
            if (!isLibraryLoaded || fd < 0) return false
            return nativeResetBus(fd)
        }

        @JvmStatic
        private external fun nativeResetBus(fd: Int): Boolean
    }

    init {
        if (isLibraryLoaded) {
            try {
                nativeContext.set(nativeInit())
            } catch (e: UnsatisfiedLinkError) {
                System.err.println("Failed to invoke nativeInit: ${e.message}")
                nativeContext.set(0L)
            }
        }
    }

    private inline fun <T> withNativeContext(defaultValue: T, block: (Long) -> T): T {
        if (!isLibraryLoaded) return defaultValue
        val lock = contextLock.readLock()
        lock.lock()
        return try {
            val ctx = nativeContext.get()
            if (ctx == 0L) defaultValue else block(ctx)
        } finally {
            lock.unlock()
        }
    }

    fun isOpen(): Boolean = isLibraryLoaded && nativeContext.get() != 0L

    fun isDeviceOpen(): Boolean = withNativeContext(false) { ctx ->
        nativeIsDeviceOpen(ctx)
    }

    fun openDevice(fd: Int, rawDescriptors: ByteArray, vendorId: Int = 0, productId: Int = 0): Boolean {
        if (fd < 0) return false
        return withNativeContext(false) { ctx ->
            nativeOpenDevice(ctx, fd, rawDescriptors, vendorId, productId) == 0
        }
    }

    fun getDeviceDump(): String = withNativeContext("Driver not initialized") { ctx ->
        nativeGetDeviceDump(ctx)
    }

    fun getDacCapabilities(): DacCapabilities? = withNativeContext(null) { ctx ->
        nativeGetDacCapabilities(ctx)
    }

    fun loadFlac(path: String): Boolean = withNativeContext(false) { ctx ->
        nativeLoadFlacPath(ctx, path)
    }

    fun loadFlac(fd: Int): Boolean {
        if (fd < 0) return false
        var passedToNative = false
        val result = withNativeContext(false) { ctx ->
            passedToNative = true
            nativeLoadFlacFd(ctx, fd)
        }
        if (!passedToNative) {
            closeDetachedFd(fd)
        }
        return result
    }

    fun getFlacMetadata(): FlacMetadata? = withNativeContext(null) { ctx ->
        nativeGetFlacMetadata(ctx)
    }

    fun startPlayback(): Boolean = withNativeContext(false) { ctx ->
        nativeStartPlayback(ctx)
    }

    fun pausePlayback(): Boolean = withNativeContext(false) { ctx ->
        nativePausePlayback(ctx)
    }

    fun resumePlayback(): Boolean = withNativeContext(false) { ctx ->
        nativeResumePlayback(ctx)
    }

    fun seek(frameIndex: Long): Boolean = withNativeContext(false) { ctx ->
        nativeSeek(ctx, frameIndex.coerceAtLeast(0L))
    }

    fun stopPlayback(keepStreamerForSwitch: Boolean = false): Boolean = withNativeContext(false) { ctx ->
        nativeStopPlaybackCustom(ctx, keepStreamerForSwitch)
    }

    fun setKeepDacOn(enabled: Boolean): Boolean = withNativeContext(false) { ctx ->
        nativeSetKeepDacOn(ctx, enabled)
    }

    fun setVolume(volume: Float, isHardware: Boolean = false): Boolean {
        if (!volume.isFinite()) return false
        return withNativeContext(false) { ctx ->
            nativeSetVolume(ctx, volume.coerceIn(0.0f, 1.0f), isHardware)
        }
    }

    fun getCurrentFrame(): Long = withNativeContext(0L) { ctx ->
        nativeGetCurrentFrame(ctx)
    }

    fun resetDevice(): Boolean = withNativeContext(false) { ctx ->
        nativeResetDevice(ctx)
    }

    fun closeDevice() {
        withNativeContext(Unit) { ctx ->
            nativeCloseDevice(ctx)
        }
    }

    fun fastReleaseToKernel(): Boolean = withNativeContext(false) { ctx ->
        nativeFastReleaseToKernel(ctx)
    }

    fun release() {
        val lock = contextLock.writeLock()
        lock.lock()
        try {
            val ctx = nativeContext.getAndSet(0L)
            if (isLibraryLoaded && ctx != 0L) {
                nativeRelease(ctx)
            }
        } finally {
            lock.unlock()
        }
    }

    fun setRepeat(enabled: Boolean): Boolean = withNativeContext(false) { ctx ->
        nativeSetRepeat(ctx, enabled)
    }

    fun setPersistHwVolOnRelease(persist: Boolean): Boolean = withNativeContext(false) { ctx ->
        nativeSetPersistHwVolOnRelease(ctx, persist)
    }

    fun takeExclusiveControl(): Boolean = withNativeContext(false) { ctx ->
        nativeTakeExclusiveControl(ctx)
    }

    fun setBufferPreset(preset: Int): Boolean = withNativeContext(false) { ctx ->
        nativeSetBufferPreset(ctx, preset.coerceIn(0, 2))
    }

    fun getTelemetry(): DriverTelemetry? = withNativeContext(null) { ctx ->
        val arr = nativeGetDriverTelemetry(ctx) ?: return@withNativeContext null
        if (arr.size < 8) return@withNativeContext null
        DriverTelemetry(
            nominalRateHz = arr[0],
            actualFrequencyHz = arr[1],
            driftPpm = arr[2],
            totalFramesStreamed = arr[3].toLong(),
            underrunCount = arr[4].toLong(),
            feedbackUpdates = arr[5].toLong(),
            activeUrbs = arr[6].toLong(),
            hasFeedback = arr[7] > 0.5
        )
    }

    fun setCrossfeedEnabled(enabled: Boolean): Boolean = withNativeContext(false) { ctx ->
        nativeSetCrossfeedEnabled(ctx, enabled)
    }

    fun setEqualizerEnabled(enabled: Boolean): Boolean = withNativeContext(false) { ctx ->
        nativeSetEqualizerEnabled(ctx, enabled)
    }

    fun setEqualizerBands(preampDb: Float, bandGains: FloatArray): Boolean {
        if (bandGains.size != 10 || !preampDb.isFinite()) return false
        return withNativeContext(false) { ctx ->
            nativeSetEqualizerBands(ctx, preampDb, bandGains)
        }
    }

    fun setChannelBalance(balance: Float): Boolean {
        if (!balance.isFinite()) return false
        return withNativeContext(false) { ctx ->
            nativeSetChannelBalance(ctx, balance.coerceIn(-1.0f, 1.0f))
        }
    }

    fun setCutoffFilter(
        enabled: Boolean,
        hpFreqHz: Float,
        hpGainDb: Float,
        lpFreqHz: Float,
        lpGainDb: Float
    ): Boolean {
        if (!hpFreqHz.isFinite() || !hpGainDb.isFinite() || !lpFreqHz.isFinite() || !lpGainDb.isFinite()) {
            return false
        }
        return withNativeContext(false) { ctx ->
            nativeSetCutoffFilter(ctx, enabled, hpFreqHz, hpGainDb, lpFreqHz, lpGainDb)
        }
    }

    fun queueNextTrack(nextFd: Int, codecType: Int): Boolean {
        if (nextFd < 0) return false
        var passedToNative = false
        val result = withNativeContext(false) { ctx ->
            passedToNative = true
            nativeQueueNextTrack(ctx, nextFd, codecType)
        }
        if (!passedToNative) {
            closeDetachedFd(nextFd)
        }
        return result
    }

    fun setReplayGain(enabled: Boolean, gainDb: Float): Boolean {
        if (!gainDb.isFinite()) return false
        return withNativeContext(false) { ctx ->
            nativeSetReplayGain(ctx, enabled, gainDb)
        }
    }

    fun setParametricEq(
        enabled: Boolean,
        preampDb: Float,
        types: IntArray,
        freqsHz: FloatArray,
        gainsDb: FloatArray,
        qFactors: FloatArray
    ): Boolean {
        if (!preampDb.isFinite()) return false
        val n = freqsHz.size
        if (types.size != n || gainsDb.size != n || qFactors.size != n) return false
        return withNativeContext(false) { ctx ->
            nativeSetParametricEq(ctx, enabled, preampDb, types, freqsHz, gainsDb, qFactors)
        }
    }

    fun loadConvolverIrFd(fd: Int): Boolean {
        if (fd < 0) return false
        var passedToNative = false
        val result = withNativeContext(false) { ctx ->
            passedToNative = true
            nativeLoadConvolverIrFd(ctx, fd)
        }
        if (!passedToNative) {
            closeDetachedFd(fd)
        }
        return result
    }

    fun setConvolverEnabled(enabled: Boolean, gainDb: Float = 0f): Boolean {
        if (!gainDb.isFinite()) return false
        return withNativeContext(false) { ctx ->
            nativeSetConvolverEnabled(ctx, enabled, gainDb)
        }
    }

    fun setPlaybackSpeed(speed: Float): Boolean {
        if (!speed.isFinite()) return false
        return withNativeContext(false) { ctx ->
            nativeSetPlaybackSpeed(ctx, speed.coerceIn(0.25f, 3.0f))
        }
    }

    fun setCrossfadeMs(crossfadeMs: Int): Boolean = withNativeContext(false) { ctx ->
        nativeSetCrossfadeMs(ctx, crossfadeMs.coerceAtLeast(0))
    }

    fun consumeGaplessAdvance(): Int = withNativeContext(0) { ctx ->
        nativeConsumeGaplessAdvance(ctx)
    }

    fun getSpectrumBands(outBands: FloatArray): Boolean {
        if (outBands.size < 24) return false
        return withNativeContext(false) { ctx ->
            nativeGetSpectrumBands(ctx, outBands)
        }
    }

    /** Standalone shared-mode native decoder (independent of USB DAC context). Takes ownership of [fd]. */
    fun sharedPcmOpenFd(fd: Int): Long {
        if (fd < 0) return 0L
        if (!isLibraryLoaded) {
            closeDetachedFd(fd)
            return 0L
        }
        return try {
            nativeSharedPcmOpenFd(fd)
        } catch (_: UnsatisfiedLinkError) {
            closeDetachedFd(fd)
            0L
        }
    }

    fun sharedPcmGetInfo(handle: Long): LongArray? {
        if (handle == 0L || !isLibraryLoaded) return null
        return try {
            nativeSharedPcmGetInfo(handle)
        } catch (_: UnsatisfiedLinkError) {
            null
        }
    }

    fun sharedPcmSeek(handle: Long, frameIndex: Long): Int {
        if (handle == 0L || !isLibraryLoaded) return -1
        return try {
            nativeSharedPcmSeek(handle, frameIndex.coerceAtLeast(0L))
        } catch (_: UnsatisfiedLinkError) {
            -1
        }
    }

    fun sharedPcmReadPcm16(handle: Long, outBuf: ByteArray, maxFrames: Int): Int {
        if (handle == 0L || !isLibraryLoaded || maxFrames <= 0) return -1
        return try {
            nativeSharedPcmReadPcm16(handle, outBuf, maxFrames)
        } catch (_: UnsatisfiedLinkError) {
            -1
        }
    }

    fun sharedPcmClose(handle: Long) {
        if (handle == 0L || !isLibraryLoaded) return
        try {
            nativeSharedPcmClose(handle)
        } catch (_: UnsatisfiedLinkError) {
        }
    }

    /* Native JNI method declarations */
    private external fun nativeInit(): Long
    private external fun nativeRelease(context: Long)
    private external fun nativeCloseDevice(context: Long)
    private external fun nativeResetDevice(context: Long): Boolean
    private external fun nativeOpenDevice(context: Long, fd: Int, rawDescriptors: ByteArray, vendorId: Int, productId: Int): Int
    private external fun nativeGetDeviceDump(context: Long): String
    private external fun nativeLoadFlacPath(context: Long, path: String): Boolean
    private external fun nativeLoadFlacFd(context: Long, fd: Int): Boolean
    private external fun nativeGetFlacMetadata(context: Long): FlacMetadata?
    private external fun nativeStartPlayback(context: Long): Boolean
    private external fun nativePausePlayback(context: Long): Boolean
    private external fun nativeResumePlayback(context: Long): Boolean
    private external fun nativeSeek(context: Long, frameIndex: Long): Boolean
    private external fun nativeStopPlayback(context: Long): Boolean
    private external fun nativeStopPlaybackCustom(context: Long, keepStreamerForSwitch: Boolean): Boolean
    private external fun nativeSetKeepDacOn(context: Long, enabled: Boolean): Boolean
    private external fun nativeSetVolume(context: Long, vol: Float, isHardware: Boolean): Boolean
    private external fun nativeSetRepeat(context: Long, enabled: Boolean): Boolean
    private external fun nativeGetCurrentFrame(context: Long): Long
    private external fun nativeIsDeviceOpen(context: Long): Boolean
    private external fun nativeFastReleaseToKernel(context: Long): Boolean
    private external fun nativeSetPersistHwVolOnRelease(context: Long, persist: Boolean): Boolean
    private external fun nativeTakeExclusiveControl(context: Long): Boolean
    private external fun nativeSetBufferPreset(context: Long, preset: Int): Boolean
    private external fun nativeGetDriverTelemetry(context: Long): DoubleArray?
    private external fun nativeSetCrossfeedEnabled(context: Long, enabled: Boolean): Boolean
    private external fun nativeSetEqualizerEnabled(context: Long, enabled: Boolean): Boolean
    private external fun nativeSetEqualizerBands(context: Long, preampDb: Float, bandGains: FloatArray): Boolean
    private external fun nativeSetChannelBalance(context: Long, balance: Float): Boolean
    private external fun nativeSetCutoffFilter(context: Long, enabled: Boolean, hpFreqHz: Float, hpGainDb: Float, lpFreqHz: Float, lpGainDb: Float): Boolean
    private external fun nativeQueueNextTrack(context: Long, nextFd: Int, codecType: Int): Boolean
    private external fun nativeSetReplayGain(context: Long, enabled: Boolean, gainDb: Float): Boolean
    private external fun nativeSetParametricEq(context: Long, enabled: Boolean, preampDb: Float, types: IntArray, freqs: FloatArray, gains: FloatArray, qFactors: FloatArray): Boolean
    private external fun nativeLoadConvolverIrFd(context: Long, fd: Int): Boolean
    private external fun nativeSetConvolverEnabled(context: Long, enabled: Boolean, gainDb: Float): Boolean
    private external fun nativeSetPlaybackSpeed(context: Long, speed: Float): Boolean
    private external fun nativeSetCrossfadeMs(context: Long, crossfadeMs: Int): Boolean
    private external fun nativeConsumeGaplessAdvance(context: Long): Int
    private external fun nativeGetSpectrumBands(context: Long, outBands: FloatArray): Boolean
    private external fun nativeGetDacCapabilities(context: Long): DacCapabilities?
    private external fun nativeSharedPcmOpenFd(fd: Int): Long
    private external fun nativeSharedPcmGetInfo(handle: Long): LongArray?
    private external fun nativeSharedPcmSeek(handle: Long, frameIndex: Long): Int
    private external fun nativeSharedPcmReadPcm16(handle: Long, outBuf: ByteArray, maxFrames: Int): Int
    private external fun nativeSharedPcmClose(handle: Long)
}

data class DriverTelemetry(
    val nominalRateHz: Double,
    val actualFrequencyHz: Double,
    val driftPpm: Double,
    val totalFramesStreamed: Long,
    val underrunCount: Long,
    val feedbackUpdates: Long,
    val activeUrbs: Long,
    val hasFeedback: Boolean
)
