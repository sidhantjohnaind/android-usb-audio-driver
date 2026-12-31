package com.audiophile.bitperfect.usb

import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import java.util.Locale

data class UsbDacDevice(
    val usbDevice: UsbDevice,
    val connection: UsbDeviceConnection?,
    @Deprecated(
        message = "Snapshot FD may become stale after connection.close(); prefer activeFileDescriptor.",
        replaceWith = ReplaceWith("activeFileDescriptor")
    )
    val fileDescriptor: Int = safeConnectionFd(connection),
    val vendorId: Int = usbDevice.vendorId,
    val productId: Int = usbDevice.productId,
    val deviceName: String = safeDeviceProperty({ usbDevice.productName }, "USB Audio DAC"),
    val manufacturerName: String = safeDeviceProperty({ usbDevice.manufacturerName }, "Generic Audio"),
    @Volatile
    var capabilities: DacCapabilities? = null
) {
    /** Current live file descriptor from [connection], or -1 if closed/unavailable. */
    val activeFileDescriptor: Int
        get() = safeConnectionFd(connection)

    val isConnectionValid: Boolean
        get() = activeFileDescriptor >= 0

    val hexId: String
        get() = String.format(Locale.US, "VID: 0x%04X | PID: 0x%04X", vendorId, productId)

    companion object {
        internal fun safeConnectionFd(connection: UsbDeviceConnection?): Int {
            if (connection == null) return -1
            return try {
                connection.fileDescriptor
            } catch (_: Exception) {
                -1
            }
        }

        internal fun safeDeviceProperty(getter: () -> String?, fallback: String): String {
            return try {
                getter()?.takeIf { it.isNotBlank() } ?: fallback
            } catch (_: SecurityException) {
                fallback
            } catch (_: Exception) {
                fallback
            }
        }
    }
}
