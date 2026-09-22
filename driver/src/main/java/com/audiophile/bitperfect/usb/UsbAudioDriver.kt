package com.audiophile.bitperfect.usb

import com.audiophile.bitperfect.player.FlacMetadata

/**
 * Kotlin interface to the native C USB Audio Class (UAC1 & UAC2) driver and FLAC decoder.
 */
class UsbAudioDriver {

    private var nativeContext: Long = 0L

    companion object {
        init {
            try {
                System.loadLibrary("usb_audio_driver")
            } catch (e: UnsatisfiedLinkError) {
                System.err.println("Failed to load native library usb_audio_driver: ${e.message}")
            }
        }

        @JvmStatic
        fun resetDeviceFd(fd: Int): Boolean {
            if (fd < 0) return false
            return nativeResetDeviceFd(fd)
        }

        @JvmStatic
        private external fun nativeResetDeviceFd(fd: Int): Boolean

        @JvmStatic
        fun resetBus(fd: Int): Boolean {
            if (fd < 0) return false
            return nativeResetBus(fd)
        }

        @JvmStatic
        private external fun nativeResetBus(fd: Int): Boolean
    }

    init {
        nativeContext = nativeInit()
    }

    fun isOpen(): Boolean = nativeContext != 0L

    fun isDeviceOpen(): Boolean {
        if (nativeContext == 0L) return false
        return nativeIsDeviceOpen(nativeContext)
    }

    fun openDevice(fd: Int, rawDescriptors: ByteArray, vendorId: Int = 0, productId: Int = 0): Boolean {
        if (nativeContext == 0L || fd < 0) return false
        val res = nativeOpenDevice(nativeContext, fd, rawDescriptors, vendorId, productId)
        return res == 0
    }

    fun getDeviceDump(): String {
        if (nativeContext == 0L) return "Driver not initialized"
        return nativeGetDeviceDump(nativeContext)
    }

    fun getDacCapabilities(): DacCapabilities? {
        if (nativeContext == 0L) return null
        return nativeGetDacCapabilities(nativeContext)
    }

    fun loadFlac(path: String): Boolean {
        if (nativeContext == 0L) return false
        return nativeLoadFlacPath(nativeContext, path)
    }

    fun loadFlac(fd: Int): Boolean {
        if (nativeContext == 0L || fd < 0) return false
        return nativeLoadFlacFd(nativeContext, fd)
    }

    fun getFlacMetadata(): FlacMetadata? {
        if (nativeContext == 0L) return null
        return nativeGetFlacMetadata(nativeContext)
    }

    fun startPlayback(): Boolean {
        if (nativeContext == 0L) return false
        return nativeStartPlayback(nativeContext)
    }

    fun pausePlayback(): Boolean {
        if (nativeContext == 0L) return false
        return nativePausePlayback(nativeContext)
    }

    fun resumePlayback(): Boolean {
        if (nativeContext == 0L) return false
        return nativeResumePlayback(nativeContext)
    }

    fun seek(frameIndex: Long): Boolean {
        if (nativeContext == 0L) return false
        return nativeSeek(nativeContext, frameIndex)
    }

    fun stopPlayback(): Boolean {
        if (nativeContext == 0L) return false
        return nativeStopPlayback(nativeContext)
    }

    fun setVolume(volume: Float, isHardware: Boolean = false): Boolean {
        if (nativeContext == 0L) return false
        return nativeSetVolume(nativeContext, volume.coerceIn(0.0f, 1.0f), isHardware)
    }

    fun getCurrentFrame(): Long {
        if (nativeContext == 0L) return 0L
        return nativeGetCurrentFrame(nativeContext)
    }

    fun resetDevice(): Boolean {
        if (nativeContext == 0L) return false
        return nativeResetDevice(nativeContext)
    }

    fun closeDevice() {
        if (nativeContext != 0L) {
            nativeCloseDevice(nativeContext)
        }
    }

    fun fastReleaseToKernel(): Boolean {
        if (nativeContext == 0L) return false
        return nativeFastReleaseToKernel(nativeContext)
    }

    fun release() {
        if (nativeContext != 0L) {
            nativeRelease(nativeContext)
            nativeContext = 0L
        }
    }

    fun setRepeat(enabled: Boolean): Boolean {
        if (nativeContext == 0L) return false
        return nativeSetRepeat(nativeContext, enabled)
    }

    fun setPersistHwVolOnRelease(persist: Boolean): Boolean {
        if (nativeContext == 0L) return false
        return nativeSetPersistHwVolOnRelease(nativeContext, persist)
    }

    fun takeExclusiveControl(): Boolean {
        if (nativeContext == 0L) return false
        return nativeTakeExclusiveControl(nativeContext)
    }

    fun setBufferPreset(preset: Int): Boolean {
        if (nativeContext == 0L) return false
        return nativeSetBufferPreset(nativeContext, preset.coerceIn(0, 2))
    }

    fun getTelemetry(): DriverTelemetry? {
        if (nativeContext == 0L) return null
        val arr = nativeGetDriverTelemetry(nativeContext) ?: return null
        if (arr.size < 8) return null
        return DriverTelemetry(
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

    fun setCrossfeedEnabled(enabled: Boolean): Boolean {
        if (nativeContext == 0L) return false
        return nativeSetCrossfeedEnabled(nativeContext, enabled)
    }

    fun queueNextTrack(nextFd: Int, codecType: Int): Boolean {
        if (nativeContext == 0L || nextFd < 0) return false
        return nativeQueueNextTrack(nativeContext, nextFd, codecType)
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
    private external fun nativeQueueNextTrack(context: Long, nextFd: Int, codecType: Int): Boolean
    private external fun nativeGetDacCapabilities(context: Long): DacCapabilities?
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
