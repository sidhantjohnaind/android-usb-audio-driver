package com.audiophile.bitperfect.usb

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.os.Build
import android.os.Handler
import android.os.Looper

interface UsbDacListener {
    fun onDacAttached(device: UsbDacDevice)
    fun onDacDetached(device: UsbDacDevice)
    fun onPermissionDenied(device: UsbDevice)
    fun onError(message: String)
}

class UsbDeviceReceiver(
    private val context: Context,
    private val listener: UsbDacListener
) {
    companion object {
        const val ACTION_USB_PERMISSION = "com.audiophile.bitperfect.USB_PERMISSION"
    }

    private val usbManager = context.getSystemService(Context.USB_SERVICE) as UsbManager
    private val audioManager = context.getSystemService(Context.AUDIO_SERVICE) as? AudioManager
    private var connectedDac: UsbDacDevice? = null
    private var currentUsbDevice: UsbDevice? = null
    var isReleasedToAndroid: Boolean = false
        private set
    var isManuallyReleased: Boolean = false

    private val mainHandler = Handler(Looper.getMainLooper())
    private var isPolling = false
    private var lastPermissionRequestTime = 0L

    // Real-time audio hardware callback from Android AudioManager
    private val audioDeviceCallback = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(addedDevices: Array<out AudioDeviceInfo>?) {
            var hasUsb = false
            addedDevices?.forEach { info ->
                if (info.type == AudioDeviceInfo.TYPE_USB_DEVICE ||
                    info.type == AudioDeviceInfo.TYPE_USB_HEADSET ||
                    info.type == AudioDeviceInfo.TYPE_USB_ACCESSORY) {
                    hasUsb = true
                    android.util.Log.i("BitPerfectDriver", "AudioDeviceCallback: USB audio device added (${info.productName}, type=${info.type})")
                }
            }
            if (hasUsb) {
                mainHandler.post { scanForConnectedAudioDevices() }
            }
        }

        override fun onAudioDevicesRemoved(removedDevices: Array<out AudioDeviceInfo>?) {
            var hasUsb = false
            removedDevices?.forEach { info ->
                if (info.type == AudioDeviceInfo.TYPE_USB_DEVICE ||
                    info.type == AudioDeviceInfo.TYPE_USB_HEADSET ||
                    info.type == AudioDeviceInfo.TYPE_USB_ACCESSORY) {
                    hasUsb = true
                    android.util.Log.i("BitPerfectDriver", "AudioDeviceCallback: USB audio device removed (${info.productName}, type=${info.type})")
                }
            }
            if (hasUsb) {
                mainHandler.post {
                    val remaining = getAvailableAudioDevice()
                    if (remaining == null && connectedDac != null) {
                        val detached = connectedDac
                        connectedDac = null
                        currentUsbDevice = null
                        isReleasedToAndroid = false
                        isManuallyReleased = false
                        try {
                            detached?.connection?.close()
                        } catch (e: Exception) {}
                        detached?.let { listener.onDacDetached(it) }
                    }
                }
            }
        }
    }

    // Active foreground poller ensures zero-delay detection even before ALSA probe finishes
    private val pollRunnable = object : Runnable {
        override fun run() {
            if (connectedDac == null && !isReleasedToAndroid) {
                val dev = getAvailableAudioDevice()
                if (dev != null) {
                    android.util.Log.i("BitPerfectDriver", "Active poller detected USB audio device: ${dev.productName}")
                    checkAndRequestDevice(dev)
                }
            } else {
                // Verify currently connected DAC is still physically enumerated
                val currentId = connectedDac?.usbDevice?.deviceId
                if (currentId != null && usbManager.deviceList.values.none { it.deviceId == currentId }) {
                    android.util.Log.i("BitPerfectDriver", "Active poller detected physical disconnect of DAC")
                    val detached = connectedDac
                    connectedDac = null
                    currentUsbDevice = null
                    isReleasedToAndroid = false
                    isManuallyReleased = false
                    try {
                        detached?.connection?.close()
                    } catch (e: Exception) {}
                    detached?.let { listener.onDacDetached(it) }
                }
            }
            if (isPolling) {
                mainHandler.postDelayed(this, 1000L)
            }
        }
    }

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            when (intent.action) {
                ACTION_USB_PERMISSION -> {
                    synchronized(this) {
                        val device: UsbDevice? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                        } else {
                            @Suppress("DEPRECATION")
                            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                        }

                        if (intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                            device?.let { handleDeviceConnected(it) }
                        } else {
                            device?.let { listener.onPermissionDenied(it) }
                        }
                    }
                }
                UsbManager.ACTION_USB_DEVICE_ATTACHED -> {
                    val device: UsbDevice? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                        intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                    } else {
                        @Suppress("DEPRECATION")
                        intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                    }
                    isReleasedToAndroid = false
                    isManuallyReleased = false
                    device?.let { checkAndRequestDevice(it) }
                }
                UsbManager.ACTION_USB_DEVICE_DETACHED -> {
                    val device: UsbDevice? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                        intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                    } else {
                        @Suppress("DEPRECATION")
                        intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                    }
                    device?.let {
                        if (connectedDac?.usbDevice?.deviceId == it.deviceId || currentUsbDevice?.deviceId == it.deviceId) {
                            val detached = connectedDac
                            connectedDac = null
                            currentUsbDevice = null
                            isReleasedToAndroid = false
                            isManuallyReleased = false
                            try {
                                detached?.connection?.close()
                            } catch (e: Exception) {}
                            detached?.let { d -> listener.onDacDetached(d) }
                        }
                    }
                }
            }
        }
    }

    fun register() {
        val filter = IntentFilter().apply {
            addAction(ACTION_USB_PERMISSION)
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            context.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            context.registerReceiver(receiver, filter)
        }

        // Register AudioDeviceCallback for instant OS audio device events
        try {
            audioManager?.registerAudioDeviceCallback(audioDeviceCallback, mainHandler)
        } catch (e: Exception) {
            android.util.Log.w("BitPerfectDriver", "Failed to register audioDeviceCallback: ${e.message}")
        }

        startPolling()
        scanForConnectedAudioDevices()
    }

    fun unregister() {
        stopPolling()
        try {
            audioManager?.unregisterAudioDeviceCallback(audioDeviceCallback)
        } catch (e: Exception) {}
        try {
            context.unregisterReceiver(receiver)
        } catch (e: Exception) {}
        try {
            connectedDac?.connection?.close()
        } catch (e: Exception) {}
        connectedDac = null
        currentUsbDevice = null
    }

    fun startPolling() {
        if (!isPolling) {
            isPolling = true
            mainHandler.post(pollRunnable)
        }
    }

    fun stopPolling() {
        isPolling = false
        mainHandler.removeCallbacks(pollRunnable)
    }

    fun scanForConnectedAudioDevices(): Boolean {
        val deviceList = usbManager.deviceList
        android.util.Log.i("BitPerfectDriver", "scanForConnectedAudioDevices: found ${deviceList.size} USB devices")

        // Clean up stale connectedDac if no longer present in device list
        connectedDac?.let { dac ->
            if (deviceList.values.none { it.deviceId == dac.usbDevice.deviceId }) {
                android.util.Log.i("BitPerfectDriver", "scanForConnectedAudioDevices: connectedDac no longer in deviceList, clearing")
                val detached = connectedDac
                connectedDac = null
                currentUsbDevice = null
                try {
                    detached?.connection?.close()
                } catch (e: Exception) {}
                detached?.let { listener.onDacDetached(it) }
            }
        }

        for ((name, device) in deviceList) {
            val isAudio = isAudioDevice(device)
            val hasPerm = usbManager.hasPermission(device)
            android.util.Log.i(
                "BitPerfectDriver",
                "  Device: $name (VID=0x${Integer.toHexString(device.vendorId)}, PID=0x${Integer.toHexString(device.productId)}, class=${device.deviceClass}, ifCount=${device.interfaceCount}, isAudio=$isAudio, hasPerm=$hasPerm, prod=${device.productName})"
            )
            if (isAudio) {
                checkAndRequestDevice(device)
                return true
            }
        }
        return false
    }

    fun isAudioDevice(device: UsbDevice): Boolean {
        if (device.deviceClass == UsbConstants.USB_CLASS_AUDIO) return true
        for (i in 0 until device.interfaceCount) {
            if (device.getInterface(i).interfaceClass == UsbConstants.USB_CLASS_AUDIO) {
                return true
            }
        }
        // Known DAC vendor IDs: Moondrop/TTGK (0x3302 = 13058), FiiO (0x2972), iFi (0x20b1), Shanling (0x2fc6), Realtek (0x0bda), etc.
        val knownAudioVendors = setOf(0x3302, 0x2972, 0x20b1, 0x2fc6, 0x3262, 0x152a, 0x17ef, 0x04ca, 0x0bda, 0x262a)
        if (device.vendorId in knownAudioVendors) return true

        // Check if composite/IAD device (class 239 = 0xEF) or vendor-specific (class 255 = 0xFF)
        if (device.deviceClass == 239 || device.deviceClass == 0 || device.deviceClass == 255) {
            val name = ((device.productName ?: "") + " " + (device.manufacturerName ?: "")).lowercase()
            if (name.contains("audio") ||
                name.contains("dac") ||
                name.contains("sound") ||
                name.contains("headphone") ||
                name.contains("hifi") ||
                name.contains("ttgk") ||
                name.contains("moondrop")) {
                return true
            }
        }
        return false
    }

    fun checkAndRequestDevice(device: UsbDevice) {
        if (!isAudioDevice(device)) return

        if (usbManager.hasPermission(device)) {
            android.util.Log.i("BitPerfectDriver", "checkAndRequestDevice: already has permission, opening ${device.productName}")
            handleDeviceConnected(device)
        } else {
            val now = System.currentTimeMillis()
            if (now - lastPermissionRequestTime < 4000L) {
                return
            }
            lastPermissionRequestTime = now
            android.util.Log.i("BitPerfectDriver", "checkAndRequestDevice: requesting USB permission for ${device.productName}")
            val flags = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
            } else {
                PendingIntent.FLAG_UPDATE_CURRENT
            }
            val intent = Intent(ACTION_USB_PERMISSION).setPackage(context.packageName)
            val permissionIntent = PendingIntent.getBroadcast(context, 0, intent, flags)
            usbManager.requestPermission(device, permissionIntent)
        }
    }

    private fun handleDeviceConnected(device: UsbDevice) {
        try {
            android.util.Log.i("BitPerfectDriver", "handleDeviceConnected: opening device ${device.productName}")
            // If already connected to this exact device instance and connection is valid, skip redundant re-opening
            if (connectedDac?.usbDevice?.deviceId == device.deviceId && connectedDac?.connection != null) {
                android.util.Log.i("BitPerfectDriver", "handleDeviceConnected: device already open and connected")
                return
            }
            if (connectedDac != null) {
                try {
                    connectedDac?.connection?.close()
                } catch (e: Exception) {}
                connectedDac = null
            }
            currentUsbDevice = device
            isReleasedToAndroid = false

            val connection = usbManager.openDevice(device)
            if (connection == null) {
                android.util.Log.e("BitPerfectDriver", "handleDeviceConnected: openDevice returned null!")
                listener.onError("Failed to open USB connection to ${device.productName}")
                return
            }

            val fd = connection.fileDescriptor
            val dacDevice = UsbDacDevice(
                usbDevice = device,
                connection = connection,
                fileDescriptor = fd,
                vendorId = device.vendorId,
                productId = device.productId,
                deviceName = device.productName ?: "USB Audio DAC",
                manufacturerName = device.manufacturerName ?: "Generic Audio"
            )
            connectedDac = dacDevice
            listener.onDacAttached(dacDevice)
        } catch (e: Exception) {
            listener.onError("Error accessing USB DAC: ${e.message}")
        }
    }

    fun releaseExclusiveControl(isManual: Boolean = true, beforeClose: (() -> Unit)? = null): Boolean {
        val dac = connectedDac
        try {
            beforeClose?.invoke()
            if (dac != null) {
                try {
                    UsbAudioDriver.resetDeviceFd(dac.fileDescriptor)
                    android.util.Log.i("BitPerfectDriver", "releaseExclusiveControl: resetDeviceFd completed")
                } catch (e: Exception) {
                    android.util.Log.w("BitPerfectDriver", "releaseExclusiveControl: resetDeviceFd error: ${e.message}")
                }
                try {
                    dac.connection?.close()
                } catch (e: Exception) {}
                connectedDac = null
                android.util.Log.i("BitPerfectDriver", "USB exclusive streaming released to Android OS (connection closed)")
            }
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "Error releasing exclusive control: ${e.message}")
        }
        isReleasedToAndroid = true
        if (isManual) {
            isManuallyReleased = true
        }
        return true
    }

    fun markReleasedToAndroid(isManual: Boolean = false) {
        releaseExclusiveControl(isManual = isManual)
    }

    fun reacquireExclusiveControl(): Boolean {
        isManuallyReleased = false
        isReleasedToAndroid = false
        if (connectedDac != null && connectedDac?.connection != null) {
            android.util.Log.i("BitPerfectDriver", "reacquireExclusiveControl: DAC connection already active, restored instantly")
            return true
        }
        val dev = getAvailableAudioDevice()
        if (dev != null) {
            currentUsbDevice = dev
            if (usbManager.hasPermission(dev)) {
                handleDeviceConnected(dev)
                return connectedDac != null
            } else {
                checkAndRequestDevice(dev)
                return true
            }
        } else {
            scanForConnectedAudioDevices()
            return connectedDac != null
        }
    }

    fun getAvailableAudioDevice(): UsbDevice? {
        val deviceList = usbManager.deviceList
        for ((_, device) in deviceList) {
            if (isAudioDevice(device)) return device
        }
        return null
    }

    fun getConnectedDac(): UsbDacDevice? = connectedDac
}
