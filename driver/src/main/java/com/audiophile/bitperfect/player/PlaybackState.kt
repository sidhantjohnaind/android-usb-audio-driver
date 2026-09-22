package com.audiophile.bitperfect.player

enum class PlayerStatus {
    NO_DAC,
    DAC_CONNECTED,
    TRACK_LOADED,
    PLAYING,
    PAUSED,
    STOPPED,
    ERROR
}

data class PlaybackState(
    val status: PlayerStatus = PlayerStatus.NO_DAC,
    val metadata: FlacMetadata? = null,
    val currentFrame: Long = 0L,
    val errorMessage: String? = null,
    val isBitPerfectLocked: Boolean = false,
    val dacOutputDescription: String = "No DAC Connected"
)
