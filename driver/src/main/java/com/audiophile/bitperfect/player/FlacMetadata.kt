package com.audiophile.bitperfect.player

import java.util.Locale

/**
 * Metadata and technical audio stream attributes extracted from an audio file.
 */
data class FlacMetadata(
    val sampleRate: Int,
    val bitsPerSample: Int,
    val channels: Int,
    val totalFrames: Long,
    val currentFrame: Long,
    val title: String,
    val artist: String,
    val album: String,
    val format: String = ""
) {
    // Explicit 8-arg constructor kept for JNI (jni_bridge.c) and binary backwards compatibility.
    constructor(
        sampleRate: Int,
        bitsPerSample: Int,
        channels: Int,
        totalFrames: Long,
        currentFrame: Long,
        title: String,
        artist: String,
        album: String
    ) : this(sampleRate, bitsPerSample, channels, totalFrames, currentFrame, title, artist, album, "")

    val durationSeconds: Double
        get() = if (sampleRate > 0) totalFrames.toDouble() / sampleRate else 0.0

    val currentSeconds: Double
        get() = if (sampleRate > 0) currentFrame.toDouble() / sampleRate else 0.0

    val formatDescription: String
        get() {
            val rateStr = String.format(Locale.US, "%.1f kHz", sampleRate / 1000.0)
            val chLabel = when (channels) {
                1 -> "Mono"
                2 -> "Stereo"
                else -> "$channels Ch"
            }
            val fmtSuffix = format.trim().takeIf { it.isNotEmpty() }?.let { " $it" } ?: ""
            return "$rateStr / $bitsPerSample-bit $chLabel$fmtSuffix"
        }
}
