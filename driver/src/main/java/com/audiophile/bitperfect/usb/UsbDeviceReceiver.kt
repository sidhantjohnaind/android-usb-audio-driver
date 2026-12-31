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
import androidx.core.content.ContextCompat

interface UsbDacListener {
    fun onDacAttached(device: UsbDacDevice)
    fun onDacDetached(device: UsbDacDevice)
    fun onPermissionDenied(device: UsbDevice)
    fun onError(message: String)
    /** Optional hook invoked right before closing the USB connection fd on detach/replace/unregister. */
    fun onBeforeDacClose(device: UsbDacDevice) {}
}

class UsbDeviceReceiver(
    private val context: Context,
    private val listener: UsbDacListener
) {
    companion object {
        const val ACTION_USB_PERMISSION = "com.audiophile.bitperfect.USB_PERMISSION"
        private const val PERMISSION_REQUEST_COOLDOWN_MS = 4000L
    }

    private val usbManager = context.getSystemService(Context.USB_SERVICE) as UsbManager
    private val audioManager = context.getSystemService(Context.AUDIO_SERVICE) as? AudioManager
    private val stateLock = Any()
    private val closeLock = Any()

    @Volatile
    private var connectedDac: UsbDacDevice? = null
    @Volatile
    private var currentUsbDevice: UsbDevice? = null
    private var lastReleasedDeviceId: Int? = null
    private var connectionGen: Long = 0L
    @Volatile
    var isReleasedToAndroid: Boolean = false
        private set
    @Volatile
    var isManuallyReleased: Boolean = false

    private val mainHandler = Handler(Looper.getMainLooper())
    @Volatile
    private var isRegistered = false
    @Volatile
    private var isPolling = false
    private val lastPermissionRequestTimes = HashMap<Int, Long>()
    private val deniedDeviceIds = HashSet<Int>()

    private fun safeProductName(device: UsbDevice): String {
        return try {
            device.productName?.takeIf { it.isNotBlank() } ?: "USB Audio DAC"
        } catch (_: SecurityException) {
            "USB Audio DAC"
        } catch (_: Exception) {
            "USB Audio DAC"
        }
    }

    private fun safeManufacturerName(device: UsbDevice): String {
        return try {
            device.manufacturerName?.takeIf { it.isNotBlank() } ?: "Generic Audio"
        } catch (_: SecurityException) {
            "Generic Audio"
        } catch (_: Exception) {
            "Generic Audio"
        }
    }

    private fun extractUsbDevice(intent: Intent): UsbDevice? {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
        } else {
            @Suppress("DEPRECATION")
            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
        }
    }

    private fun notifyBeforeDacClose(device: UsbDacDevice) {
        try {
            listener.onBeforeDacClose(device)
        } catch (e: Exception) {
            android.util.Log.w("BitPerfectDriver", "onBeforeDacClose error: ${e.message}")
        }
    }

    private fun notifyDacDetached(device: UsbDacDevice) {
        try {
            listener.onDacDetached(device)
        } catch (e: Exception) {
            android.util.Log.w("BitPerfectDriver", "onDacDetached error: ${e.message}")
        }
    }

    private fun selectPreferredAudioDevice(deviceList: Collection<UsbDevice>): UsbDevice? {
        val audioDevices = deviceList.filter { isAudioDevice(it) }
        if (audioDevices.isEmpty()) return null
        // Prefer a device we already have permission for so a denied first device doesn't block a second DAC
        return audioDevices.firstOrNull { usbManager.hasPermission(it) }
            ?: audioDevices.firstOrNull { dev ->
                synchronized(stateLock) { !deniedDeviceIds.contains(dev.deviceId) }
            }
    }

    private fun closeDacConnection(
        dac: UsbDacDevice,
        beforeClose: (() -> Unit)? = null,
        resetFdIfNoCallback: Boolean = false
    ) {
        synchronized(closeLock) {
            if (beforeClose != null) {
                try {
                    beforeClose.invoke()
                } catch (e: Exception) {
                    android.util.Log.e("BitPerfectDriver", "beforeClose error: ${e.message}")
                }
            } else {
                notifyBeforeDacClose(dac)
                if (resetFdIfNoCallback) {
                    val activeFd = dac.activeFileDescriptor
                    if (activeFd >= 0) {
                        try {
                            UsbAudioDriver.resetDeviceFd(activeFd)
                            android.util.Log.i("BitPerfectDriver", "releaseExclusiveControl: resetDeviceFd completed")
                        } catch (e: Exception) {
                            android.util.Log.w("BitPerfectDriver", "releaseExclusiveControl: resetDeviceFd error: ${e.message}")
                        }
                    }
                }
            }
            try {
                dac.connection?.close()
            } catch (_: Exception) {}
        }
    }

    private fun detachCurrentIfMissing(reason: String) {
        val trackedId: Int
        val checkGen: Long
        synchronized(stateLock) {
            trackedId = connectedDac?.usbDevice?.deviceId
                ?: currentUsbDevice?.deviceId
                ?: lastReleasedDeviceId
                ?: return
            checkGen = connectionGen
        }
        val stillPresent = usbManager.deviceList.values.any { it.deviceId == trackedId }
        if (stillPresent) return

        val detached: UsbDacDevice?
        synchronized(stateLock) {
            if (connectionGen != checkGen) return
            val currentId = connectedDac?.usbDevice?.deviceId
                ?: currentUsbDevice?.deviceId
                ?: lastReleasedDeviceId
                ?: return
            if (currentId != trackedId) return

            detached = connectedDac
            connectedDac = null
            currentUsbDevice = null
            lastReleasedDeviceId = null
            isReleasedToAndroid = false
            isManuallyReleased = false
            connectionGen++
            deniedDeviceIds.remove(trackedId)
            lastPermissionRequestTimes.remove(trackedId)
        }
        android.util.Log.i("BitPerfectDriver", reason)
        if (detached != null) {
            closeDacConnection(detached)
            notifyDacDetached(detached)
        }
    }

    // Real-time audio hardware callback from Android AudioManager
    private val audioDeviceCallback = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(addedDevices: Array<out AudioDeviceInfo>?) {
            val skip = synchronized(stateLock) { !isRegistered || isReleasedToAndroid || isManuallyReleased }
            if (skip) return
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
                mainHandler.post {
                    val active = synchronized(stateLock) { isRegistered && !isReleasedToAndroid && !isManuallyReleased }
                    if (active) {
                        scanForConnectedAudioDevices()
                    }
                }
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
                    detachCurrentIfMissing("AudioDeviceCallback: connected DAC is no longer enumerated")
                }
            }
        }
    }

    // Active foreground poller ensures zero-delay detection even before ALSA probe finishes
    private val pollRunnable = object : Runnable {
        override fun run() {
            val shouldScan: Boolean
            val hasTrackedDevice: Boolean
            synchronized(stateLock) {
                shouldScan = connectedDac == null && !isReleasedToAndroid && !isManuallyReleased
                hasTrackedDevice = connectedDac != null || currentUsbDevice != null || lastReleasedDeviceId != null
            }

            if (shouldScan) {
                val dev = getAvailableAudioDevice()
                if (dev != null) {
                    android.util.Log.i("BitPerfectDriver", "Active poller detected USB audio device: ${safeProductName(dev)}")
                    checkAndRequestDevice(dev)
                }
            } else if (hasTrackedDevice) {
                // Verify currently connected (or released) DAC is still physically enumerated
                detachCurrentIfMissing("Active poller detected physical disconnect of DAC")
            }

            val continuePolling = synchronized(stateLock) { isPolling }
            if (continuePolling) {
                mainHandler.postDelayed(this, 1000L)
            }
        }
    }

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            when (intent.action) {
                ACTION_USB_PERMISSION -> {
                    val device = extractUsbDevice(intent) ?: return
                    val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
                    if (granted) {
                        synchronized(stateLock) {
                            deniedDeviceIds.remove(device.deviceId)
                            lastPermissionRequestTimes.remove(device.deviceId)
                        }
                        handleDeviceConnected(device)
                    } else {
                        synchronized(stateLock) {
                            deniedDeviceIds.add(device.deviceId)
                        }
                        listener.onPermissionDenied(device)
                    }
                }
                UsbManager.ACTION_USB_DEVICE_ATTACHED -> {
                    val device = extractUsbDevice(intent) ?: return
                    if (isAudioDevice(device)) {
                        synchronized(stateLock) {
                            deniedDeviceIds.remove(device.deviceId)
                            lastPermissionRequestTimes.remove(device.deviceId)
                            lastReleasedDeviceId = null
                            isReleasedToAndroid = false
                            isManuallyReleased = false
                        }
                        checkAndRequestDevice(device)
                    }
                }
                UsbManager.ACTION_USB_DEVICE_DETACHED -> {
                    val device = extractUsbDevice(intent) ?: return
                    val detached: UsbDacDevice?
                    val matchedTracked: Boolean
                    synchronized(stateLock) {
                        deniedDeviceIds.remove(device.deviceId)
                        lastPermissionRequestTimes.remove(device.deviceId)
                        matchedTracked = connectedDac?.usbDevice?.deviceId == device.deviceId ||
                            currentUsbDevice?.deviceId == device.deviceId ||
                            lastReleasedDeviceId == device.deviceId
                        if (matchedTracked) {
                            detached = connectedDac
                            connectedDac = null
                            currentUsbDevice = null
                            lastReleasedDeviceId = null
                            isReleasedToAndroid = false
                            isManuallyReleased = false
                            connectionGen++
                        } else {
                            detached = null
                        }
                    }
                    if (detached != null) {
                        closeDacConnection(detached)
                        notifyDacDetached(detached)
                    }
                }
            }
        }
    }

    fun register() {
        synchronized(stateLock) {
            if (isRegistered) return
            isRegistered = true
        }

        val filter = IntentFilter().apply {
            addAction(ACTION_USB_PERMISSION)
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }
        ContextCompat.registerReceiver(context, receiver, filter, ContextCompat.RECEIVER_NOT_EXPORTED)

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
        val wasRegistered: Boolean
        val detached: UsbDacDevice?
        synchronized(stateLock) {
            wasRegistered = isRegistered
            isRegistered = false
            isPolling = false
            connectionGen++
            detached = connectedDac
            connectedDac = null
            currentUsbDevice = null
            lastReleasedDeviceId = null
            deniedDeviceIds.clear()
            lastPermissionRequestTimes.clear()
        }
        mainHandler.removeCallbacksAndMessages(null)
        if (wasRegistered) {
            try {
                audioManager?.unregisterAudioDeviceCallback(audioDeviceCallback)
            } catch (_: Exception) {}
            try {
                context.unregisterReceiver(receiver)
            } catch (_: Exception) {}
        }
        if (detached != null) {
            closeDacConnection(detached)
        }
    }

    fun startPolling() {
        val shouldStart = synchronized(stateLock) {
            if (!isPolling) {
                isPolling = true
                true
            } else {
                false
            }
        }
        if (shouldStart) {
            mainHandler.post(pollRunnable)
        }
    }

    fun stopPolling() {
        synchronized(stateLock) {
            isPolling = false
        }
        mainHandler.removeCallbacks(pollRunnable)
    }

    fun scanForConnectedAudioDevices(): Boolean {
        val deviceList = usbManager.deviceList
        android.util.Log.i("BitPerfectDriver", "scanForConnectedAudioDevices: found ${deviceList.size} USB devices")

        // Clean up stale connectedDac or released device record if no longer present
        val staleDetached: UsbDacDevice? = synchronized(stateLock) {
            val dac = connectedDac
            if (dac != null) {
                val stillPresent = deviceList.values.any { it.deviceId == dac.usbDevice.deviceId }
                if (!stillPresent || !isAudioDevice(dac.usbDevice)) {
                    connectedDac = null
                    currentUsbDevice = null
                    lastReleasedDeviceId = null
                    isReleasedToAndroid = false
                    isManuallyReleased = false
                    connectionGen++
                    dac
                } else null
            } else {
                val releasedId = lastReleasedDeviceId
                if (releasedId != null && deviceList.values.none { it.deviceId == releasedId }) {
                    lastReleasedDeviceId = null
                    isReleasedToAndroid = false
                    isManuallyReleased = false
                    deniedDeviceIds.remove(releasedId)
                    lastPermissionRequestTimes.remove(releasedId)
                }
                null
            }
        }
        if (staleDetached != null) {
            android.util.Log.i("BitPerfectDriver", "scanForConnectedAudioDevices: connectedDac no longer valid audio device, clearing")
            closeDacConnection(staleDetached)
            notifyDacDetached(staleDetached)
        }

        if (synchronized(stateLock) { isReleasedToAndroid || isManuallyReleased }) {
            android.util.Log.d("BitPerfectDriver", "scanForConnectedAudioDevices: skipped while released to Android")
            return false
        }

        val audioDevices = ArrayList<UsbDevice>()
        for ((name, device) in deviceList) {
            val isAudio = isAudioDevice(device)
            val hasPerm = usbManager.hasPermission(device)
            android.util.Log.i(
                "BitPerfectDriver",
                "  Device: $name (VID=0x${Integer.toHexString(device.vendorId)}, PID=0x${Integer.toHexString(device.productId)}, class=${device.deviceClass}, ifCount=${device.interfaceCount}, isAudio=$isAudio, hasPerm=$hasPerm, prod=${safeProductName(device)})"
            )
            if (isAudio) {
                audioDevices.add(device)
            }
        }
        if (audioDevices.isEmpty()) return false

        val candidate = selectPreferredAudioDevice(audioDevices)
        if (candidate != null) {
            checkAndRequestDevice(candidate)
            return true
        }
        return false
    }

    fun isAudioDevice(device: UsbDevice): Boolean {
        // Fast reject Realtek Ethernet chips (RTL8150 - RTL8159, RTL8050)
        if (device.vendorId == 0x0bda && (device.productId in 0x8150..0x8159 || device.productId == 0x8050)) {
            return false
        }

        // Require standard USB Audio Class (class 1) on the device or at least one interface.
        // This covers standalone, composite IAD (239), per-interface (0), and hybrid vendor-specific (255)
        // USB DACs while avoiding false matches on non-audio devices via product/vendor name heuristics.
        if (device.deviceClass == UsbConstants.USB_CLASS_AUDIO) return true
        for (i in 0 until device.interfaceCount) {
            if (device.getInterface(i).interfaceClass == UsbConstants.USB_CLASS_AUDIO) {
                return true
            }
        }
        return false
    }

    fun checkAndRequestDevice(device: UsbDevice) {
        if (!isAudioDevice(device)) return
        if (synchronized(stateLock) { isReleasedToAndroid || isManuallyReleased }) return

        if (usbManager.hasPermission(device)) {
            synchronized(stateLock) {
                deniedDeviceIds.remove(device.deviceId)
                lastPermissionRequestTimes.remove(device.deviceId)
            }
            android.util.Log.i("BitPerfectDriver", "checkAndRequestDevice: already has permission, opening ${safeProductName(device)}")
            handleDeviceConnected(device)
        } else {
            val now = System.currentTimeMillis()
            val shouldRequest = synchronized(stateLock) {
                if (deniedDeviceIds.contains(device.deviceId)) {
                    false
                } else {
                    val lastTime = lastPermissionRequestTimes[device.deviceId] ?: 0L
                    if (now - lastTime < PERMISSION_REQUEST_COOLDOWN_MS) {
                        false
                    } else {
                        lastPermissionRequestTimes[device.deviceId] = now
                        true
                    }
                }
            }
            if (!shouldRequest) return

            android.util.Log.i("BitPerfectDriver", "checkAndRequestDevice: requesting USB permission for ${safeProductName(device)}")
            val flags = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                PendingIntent.FLAG_MUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
            } else {
                PendingIntent.FLAG_UPDATE_CURRENT
            }
            val intent = Intent(ACTION_USB_PERMISSION).setPackage(context.packageName)
            val permissionIntent = PendingIntent.getBroadcast(context, device.deviceId, intent, flags)
            usbManager.requestPermission(device, permissionIntent)
        }
    }

    private fun handleDeviceConnected(device: UsbDevice) {
        val prodName = safeProductName(device)
        val mfgName = safeManufacturerName(device)
        val replacedDac: UsbDacDevice?
        val myGen: Long
        synchronized(stateLock) {
            if (!isRegistered || isReleasedToAndroid || isManuallyReleased) return
            val existing = connectedDac
            if (existing?.usbDevice?.deviceId == device.deviceId && existing.isConnectionValid) {
                android.util.Log.i("BitPerfectDriver", "handleDeviceConnected: device already open and connected")
                return
            }
            replacedDac = existing
            connectedDac = null
            currentUsbDevice = device
            lastReleasedDeviceId = null
            isReleasedToAndroid = false
            myGen = ++connectionGen
        }

        if (replacedDac != null) {
            closeDacConnection(replacedDac)
            notifyDacDetached(replacedDac)
        }

        val connection = try {
            usbManager.openDevice(device)
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "handleDeviceConnected: openDevice threw: ${e.message}")
            val stillCurrent = synchronized(stateLock) { isRegistered && myGen == connectionGen }
            if (stillCurrent) {
                listener.onError("Error accessing USB DAC: ${e.message}")
            }
            return
        }

        if (connection == null) {
            android.util.Log.e("BitPerfectDriver", "handleDeviceConnected: openDevice returned null!")
            val stillCurrent = synchronized(stateLock) {
                val active = isRegistered && myGen == connectionGen
                if (active && currentUsbDevice?.deviceId == device.deviceId) {
                    currentUsbDevice = null
                }
                active
            }
            if (stillCurrent) {
                listener.onError("Failed to open USB connection to $prodName")
            }
            return
        }

        val dacDevice = UsbDacDevice(
            usbDevice = device,
            connection = connection,
            vendorId = device.vendorId,
            productId = device.productId,
            deviceName = prodName,
            manufacturerName = mfgName
        )

        val committed = synchronized(stateLock) {
            if (!isRegistered || myGen != connectionGen) {
                false
            } else {
                connectedDac = dacDevice
                currentUsbDevice = device
                lastReleasedDeviceId = null
                isReleasedToAndroid = false
                true
            }
        }
        if (!committed) {
            android.util.Log.i("BitPerfectDriver", "handleDeviceConnected: open aborted because receiver unregistered or connection superseded")
            try {
                connection.close()
            } catch (_: Exception) {}
            return
        }

        try {
            listener.onDacAttached(dacDevice)
        } catch (e: Exception) {
            android.util.Log.e("BitPerfectDriver", "handleDeviceConnected: onDacAttached threw: ${e.message}")
            val shouldClose = synchronized(stateLock) {
                if (connectedDac === dacDevice) {
                    connectedDac = null
                    if (currentUsbDevice?.deviceId == device.deviceId) {
                        currentUsbDevice = null
                    }
                    connectionGen++
                    true
                } else {
                    false
                }
            }
            if (shouldClose) {
                closeDacConnection(dacDevice)
            }
            listener.onError("Error initializing USB DAC: ${e.message}")
        }
    }

    fun releaseExclusiveControl(isManual: Boolean = true, beforeClose: (() -> Unit)? = null): Boolean {
        val hadDevice: Boolean
        val dac: UsbDacDevice?
        // Atomically capture & clear connectedDac under stateLock BEFORE running beforeClose/close outside the lock.
        synchronized(stateLock) {
            val trackedId = connectedDac?.usbDevice?.deviceId ?: currentUsbDevice?.deviceId
            dac = connectedDac
            hadDevice = dac != null || currentUsbDevice != null || lastReleasedDeviceId != null
            connectedDac = null
            currentUsbDevice = null
            connectionGen++
            if (hadDevice) {
                if (trackedId != null) {
                    lastReleasedDeviceId = trackedId
                }
                isReleasedToAndroid = true
                if (isManual) {
                    isManuallyReleased = true
                }
            }
        }

        if (dac != null) {
            closeDacConnection(
                dac = dac,
                beforeClose = beforeClose,
                resetFdIfNoCallback = (beforeClose == null)
            )
            android.util.Log.i("BitPerfectDriver", "USB exclusive streaming released to Android OS (connection closed)")
        } else if (beforeClose != null) {
            synchronized(closeLock) {
                try {
                    beforeClose.invoke()
                } catch (e: Exception) {
                    android.util.Log.e("BitPerfectDriver", "releaseExclusiveControl beforeClose error: ${e.message}")
                }
            }
        }
        return hadDevice
    }

    fun markReleasedToAndroid(isManual: Boolean = false) {
        releaseExclusiveControl(isManual = isManual)
    }

    fun reacquireExclusiveControl(): Boolean {
        synchronized(stateLock) {
            isManuallyReleased = false
            isReleasedToAndroid = false
            lastReleasedDeviceId = null
            val existing = connectedDac
            if (existing != null && existing.isConnectionValid) {
                android.util.Log.i("BitPerfectDriver", "reacquireExclusiveControl: DAC connection already active, restored instantly")
                return true
            }
        }
        val dev = getAvailableAudioDevice()
            ?: usbManager.deviceList.values.firstOrNull { isAudioDevice(it) }
        if (dev != null) {
            synchronized(stateLock) {
                currentUsbDevice = dev
                deniedDeviceIds.remove(dev.deviceId)
                lastPermissionRequestTimes.remove(dev.deviceId)
            }
            if (usbManager.hasPermission(dev)) {
                handleDeviceConnected(dev)
                return synchronized(stateLock) { connectedDac != null }
            } else {
                checkAndRequestDevice(dev)
                return false
            }
        } else {
            scanForConnectedAudioDevices()
            return synchronized(stateLock) { connectedDac != null }
        }
    }

    fun getAvailableAudioDevice(): UsbDevice? {
        return selectPreferredAudioDevice(usbManager.deviceList.values)
    }

    fun getConnectedDac(): UsbDacDevice? = synchronized(stateLock) { connectedDac }
}
