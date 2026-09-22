package com.audiophile.bitperfect.player

/**
 * Metadata and technical audio stream attributes extracted from a FLAC file.
 */
data class FlacMetadata(
    val sampleRate: Int,
    val bitsPerSample: Int,
    val channels: Int,
    val totalFrames: Long,
    val currentFrame: Long,
    val title: String,
    val artist: String,
    val album: String
) {
    val durationSeconds: Double
        get() = if (sampleRate > 0) totalFrames.toDouble() / sampleRate else 0.0

    val currentSeconds: Double
        get() = if (sampleRate > 0) currentFrame.toDouble() / sampleRate else 0.0

    val formatDescription: String
        get() = "${sampleRate / 1000.0} kHz / $bitsPerSample-bit ${if (channels == 2) "Stereo" else "$channels Ch"} FLAC"
}
