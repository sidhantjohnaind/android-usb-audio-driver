package com.audiophile.bitperfect.usb

import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection

data class UsbDacDevice(
    val usbDevice: UsbDevice,
    val connection: UsbDeviceConnection?,
    val fileDescriptor: Int,
    val vendorId: Int = usbDevice.vendorId,
    val productId: Int = usbDevice.productId,
    val deviceName: String = usbDevice.productName ?: "USB Audio DAC",
    val manufacturerName: String = usbDevice.manufacturerName ?: "Generic Audio",
    var capabilities: DacCapabilities? = null
) {
    val hexId: String
        get() = String.format("VID: 0x%04X | PID: 0x%04X", vendorId, productId)
}
