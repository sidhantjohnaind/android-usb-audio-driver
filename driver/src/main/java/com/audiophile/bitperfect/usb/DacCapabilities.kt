package com.audiophile.bitperfect.usb

data class DacCapabilities(
    val uacVersion: Int, // 0 = UAC 1.0, 0x20 = UAC 2.0
    val isHighSpeed: Boolean,
    val hasHardwareVolume: Boolean,
    val supportedRates: List<Int>,
    val subslotSize: Int,
    val bitResolution: Int,
    val rawDump: String
) {
    val versionString: String
        get() = if (uacVersion == 0x20) "USB Audio Class 2.0 (High-Resolution)" else "USB Audio Class 1.0 (Standard)"

    val speedString: String
        get() = if (isHighSpeed) "High-Speed 480 Mbps (8,000 µframes/s)" else "Full-Speed 12 Mbps (1,000 frames/s)"
}
