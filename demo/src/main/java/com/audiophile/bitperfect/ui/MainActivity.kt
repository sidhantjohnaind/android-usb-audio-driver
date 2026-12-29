package com.audiophile.bitperfect.ui

import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.ServiceConnection
import android.content.pm.ApplicationInfo
import android.content.res.ColorStateList
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import android.net.Uri
import android.os.Bundle
import android.os.IBinder
import android.util.Log
import android.view.KeyEvent
import android.view.View
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.lifecycleScope
import com.audiophile.bitperfect.demo.R
import com.audiophile.bitperfect.player.BitPerfectPlayer
import com.audiophile.bitperfect.player.BitPerfectService
import com.audiophile.bitperfect.player.CallAudioHandler
import com.audiophile.bitperfect.player.CallAudioListener
import com.audiophile.bitperfect.player.FlacMetadata
import com.audiophile.bitperfect.player.PlayerStatus
import com.audiophile.bitperfect.usb.UsbAudioDriver
import com.audiophile.bitperfect.usb.UsbDacDevice
import com.audiophile.bitperfect.usb.UsbDacListener
import com.audiophile.bitperfect.usb.UsbDeviceReceiver
import com.google.android.material.button.MaterialButton
import com.google.android.material.switchmaterial.SwitchMaterial
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import java.io.File
import java.util.Locale

class MainActivity : AppCompatActivity(), UsbDacListener, CallAudioListener {

    private lateinit var usbDriver: UsbAudioDriver
    private lateinit var player: BitPerfectPlayer
    private lateinit var usbReceiver: UsbDeviceReceiver
    private lateinit var callAudioHandler: CallAudioHandler
    private val usbTransitionMutex = Mutex()
    private var lastAttachedDac: UsbDacDevice? = null
    @Volatile
    private var wasPlayingBeforeCall: Boolean = false
    @Volatile
    private var wasPlayingBeforeMedia: Boolean = false
    private var isSimReceiverRegistered: Boolean = false
    private var isUserDraggingSeekBar: Boolean = false

    private fun safeUsbName(dev: UsbDevice): String {
        return try {
            dev.productName ?: "USB Device"
        } catch (_: SecurityException) {
            "USB Device"
        }
    }

    private fun safeUsbMfg(dev: UsbDevice): String {
        return try {
            dev.manufacturerName ?: "Unknown"
        } catch (_: SecurityException) {
            "Unknown"
        }
    }

    private fun isDsdMetadata(meta: FlacMetadata): Boolean {
        return meta.format.contains("DSD", ignoreCase = true) ||
            DSD_ARTIST_REGEX.containsMatchIn(meta.artist.trim())
    }

    private val callSimReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            when (intent?.action) {
                "com.audiophile.bitperfect.SIMULATE_CALL" -> {
                    val isEnded = intent.getBooleanExtra("ended", false)
                    val isRinging = intent.getBooleanExtra("ringing", true)
                    if (isEnded) onCallEnded() else onCallDetected(isRinging)
                }
                "com.audiophile.bitperfect.SIMULATE_MEDIA" -> {
                    val isEnded = intent.getBooleanExtra("ended", false)
                    val source = intent.getStringExtra("source") ?: "YouTube / Spotify"
                    if (isEnded) onExternalMediaEnded() else onExternalMediaDetected(source)
                }
                "com.audiophile.bitperfect.SIMULATE_PAUSE" -> {
                    callAudioHandler.clearPiidSuppression()
                    Log.i("BitPerfectDriver", "SIMULATE_PAUSE: piid+global suppression cleared")
                }
                "com.audiophile.bitperfect.ACTION_PLAY" -> btnPlayPause.performClick()
                "com.audiophile.bitperfect.ACTION_PAUSE" -> {
                    if (player.playbackState.value.status == PlayerStatus.PLAYING) {
                        callAudioHandler.abandonAudioFocus()
                        if (player.isExclusiveMode) {
                            releaseUsbToAndroid(isManual = false)
                        } else {
                            player.pause()
                        }
                    }
                }
                "com.audiophile.bitperfect.ACTION_STOP" -> btnStop.performClick()
                "com.audiophile.bitperfect.ACTION_RELEASE" -> releaseUsbToAndroid(isManual = true)
                "com.audiophile.bitperfect.ACTION_CLAIM" -> {
                    if (usbReceiver.isReleasedToAndroid) {
                        toggleUsbExclusiveMode()
                    }
                }
                "com.audiophile.bitperfect.DUMP_USB" -> {
                    lifecycleScope.launch(Dispatchers.IO) {
                        val usbMgr = getSystemService(Context.USB_SERVICE) as UsbManager
                        val devList = usbMgr.deviceList
                        Log.i("BitPerfectDriver", "DUMP_USB: devList size=${devList.size}")
                        for ((name, dev) in devList) {
                            val hasPerm = usbMgr.hasPermission(dev)
                            Log.i(
                                "BitPerfectDriver",
                                "  DUMP_USB dev: name=$name vid=0x${Integer.toHexString(dev.vendorId)} pid=0x${Integer.toHexString(dev.productId)} class=0x${Integer.toHexString(dev.deviceClass)} sub=0x${Integer.toHexString(dev.deviceSubclass)} ifCount=${dev.interfaceCount} hasPerm=$hasPerm prod=${safeUsbName(dev)} mfg=${safeUsbMfg(dev)}"
                            )
                            for (i in 0 until dev.interfaceCount) {
                                val iface = dev.getInterface(i)
                                Log.i("BitPerfectDriver", "     iface[$i]: id=${iface.id} alt=${iface.alternateSetting} cls=0x${Integer.toHexString(iface.interfaceClass)} sub=0x${Integer.toHexString(iface.interfaceSubclass)} epCount=${iface.endpointCount}")
                            }
                            if (!hasPerm) {
                                Log.i("BitPerfectDriver", "  DUMP_USB: requesting permission for dev $name")
                                usbReceiver.scanForConnectedAudioDevices()
                            }
                        }
                    }
                }
                "com.audiophile.bitperfect.TEST_JAVA_SET_INTERFACE" -> {
                    lifecycleScope.launch(Dispatchers.IO) {
                        val usbMgr = getSystemService(Context.USB_SERVICE) as UsbManager
                        val dac = usbReceiver.getConnectedDac()
                        val dev = dac?.usbDevice ?: usbMgr.deviceList.values.firstOrNull { d: UsbDevice ->
                            d.vendorId == 0x3302 || d.deviceClass == UsbConstants.USB_CLASS_AUDIO
                        }
                        if (dev == null) {
                            Log.e("BitPerfectDriver", "TEST_JAVA: no audio USB device found in deviceList (${usbMgr.deviceList.size} devices)")
                            for ((name, d) in usbMgr.deviceList) {
                                Log.e("BitPerfectDriver", "   device $name: VID=0x${Integer.toHexString(d.vendorId)} PID=0x${Integer.toHexString(d.productId)}")
                            }
                            return@launch
                        }
                        Log.i("BitPerfectDriver", "TEST_JAVA: testing dev ${dev.deviceName} (${safeUsbName(dev)}), ifCount=${dev.interfaceCount}")
                        for (i in 0 until dev.interfaceCount) {
                            val ifc = dev.getInterface(i)
                            Log.i("BitPerfectDriver", "   iface[$i]: id=${ifc.id}, alt=${ifc.alternateSetting}, cls=${ifc.interfaceClass}, sub=${ifc.interfaceSubclass}, eps=${ifc.endpointCount}")
                        }
                        val existingConn = dac?.connection
                        val openedHere = existingConn == null
                        val conn = existingConn ?: usbMgr.openDevice(dev)
                        if (conn == null) {
                            Log.e("BitPerfectDriver", "TEST_JAVA: openDevice returned null (hasPermission=${usbMgr.hasPermission(dev)})")
                            return@launch
                        }
                        val claimedIfaces = ArrayList<UsbInterface>()
                        try {
                            val testBuf = ByteArray(64)
                            val t0 = System.currentTimeMillis()
                            val rDevDesc = conn.controlTransfer(0x80, 0x06, 0x0100, 0, testBuf, 18, 500)
                            val dtDevDesc = System.currentTimeMillis() - t0
                            Log.i("BitPerfectDriver", "TEST_STEP 1 (GET_DEVICE_DESC): ret=$rDevDesc in ${dtDevDesc}ms")

                            for (i in 0 until dev.interfaceCount) {
                                val ifc = dev.getInterface(i)
                                if (ifc.interfaceClass == UsbConstants.USB_CLASS_AUDIO && ifc.interfaceSubclass == 2) {
                                    val tClaim = System.currentTimeMillis()
                                    val claimed = conn.claimInterface(ifc, true)
                                    if (claimed) claimedIfaces.add(ifc)
                                    Log.i("BitPerfectDriver", "TEST_STEP (CLAIM iface id=${ifc.id} alt=${ifc.alternateSetting}): claimed=$claimed in ${System.currentTimeMillis() - tClaim}ms")

                                    val tSet = System.currentTimeMillis()
                                    val setRet = conn.setInterface(ifc)
                                    Log.i("BitPerfectDriver", "TEST_STEP (SET_INTERFACE iface id=${ifc.id} alt=${ifc.alternateSetting}): ret=$setRet in ${System.currentTimeMillis() - tSet}ms")
                                }
                            }
                        } finally {
                            for (ifc in claimedIfaces) {
                                try {
                                    conn.releaseInterface(ifc)
                                } catch (_: Exception) {
                                }
                            }
                            if (openedHere) {
                                try {
                                    conn.close()
                                } catch (_: Exception) {
                                }
                            }
                        }
                    }
                }
                "com.audiophile.bitperfect.RESET_USB" -> {
                    lifecycleScope.launch(Dispatchers.IO) {
                        val dac = usbReceiver.getConnectedDac()
                        val fd = dac?.activeFileDescriptor ?: -1
                        if (fd >= 0) {
                            val ret = UsbAudioDriver.resetDeviceFd(fd)
                            Log.i("BitPerfectDriver", "RESET_USB: resetDeviceFd returned $ret")
                        }
                        usbReceiver.scanForConnectedAudioDevices()
                    }
                }
            }
        }
    }

    private var playbackService: BitPerfectService? = null
    private var isBound = false
    private var isActivityInForeground = false

    /* UI Views */
    private lateinit var viewDacIndicator: View
    private lateinit var tvDacName: TextView
    private lateinit var tvDacDetails: TextView
    private lateinit var btnDacInspector: MaterialButton
    private lateinit var tvUsbExclusiveStatus: TextView
    private lateinit var btnToggleUsbExclusive: MaterialButton
    private lateinit var swExclusiveMode: SwitchMaterial
    private lateinit var swAutoReleaseCall: SwitchMaterial
    private lateinit var swAutoReleaseMedia: SwitchMaterial
    private lateinit var swAutoResume: SwitchMaterial
    private lateinit var swLockHwVolOnSw: SwitchMaterial
    private var isLockHwVolOnSwEnabled: Boolean = true
    private lateinit var swPersistHwVolOnRelease: SwitchMaterial
    private var isPersistHwVolOnReleaseEnabled: Boolean = true
    private lateinit var swInterceptVolKeys: SwitchMaterial
    private var isInterceptVolKeysEnabled: Boolean = true
    private lateinit var swVolKeysFollowActiveMode: SwitchMaterial
    private var isVolKeysFollowActiveModeEnabled: Boolean = true
    private lateinit var toggleGroupBuffer: com.google.android.material.button.MaterialButtonToggleGroup
    private lateinit var btnBufferLow: MaterialButton
    private lateinit var btnBufferBalanced: MaterialButton
    private lateinit var btnBufferSafe: MaterialButton
    private lateinit var swCrossfeed: SwitchMaterial
    private lateinit var tvLivePpm: TextView
    private lateinit var tvLiveFreq: TextView
    private lateinit var tvLiveSyncStatus: TextView
    private lateinit var tvLiveBusStats: TextView
    private lateinit var tvBitPerfectBadge: TextView
    private lateinit var tvSourceFormat: TextView
    private lateinit var tvDacFormat: TextView
    private lateinit var tvBypassStatus: TextView
    private lateinit var tvTrackTitle: TextView
    private lateinit var tvTrackArtist: TextView
    private lateinit var seekBarProgress: SeekBar
    private lateinit var tvCurrentTime: TextView
    private lateinit var tvTotalTime: TextView
    private lateinit var btnSelectFlac: MaterialButton
    private lateinit var btnPlayPause: MaterialButton
    private lateinit var btnStop: MaterialButton
    private lateinit var btnRepeat: MaterialButton
    private var isRepeatMode: Boolean = false
    private lateinit var tvStatusMessage: TextView
    private lateinit var seekBarVolume: SeekBar
    private lateinit var tvVolumeLabel: TextView
    private lateinit var btnModeHw: android.widget.Button
    private lateinit var btnModeSw: android.widget.Button
    private lateinit var tvVolumeModeDesc: TextView
    private var isHardwareVolumeMode: Boolean = false
    private var currentHwVolumeStep: Int = 100
    private var currentSwVolumePercent: Int = 100
    @Volatile
    private var currentFlacUriString: String? = null
    @Volatile
    private var currentFlacPath: String? = null

    companion object {
        private val DSD_ARTIST_REGEX = Regex("""^DSD(64|128|256|512)\b""", RegexOption.IGNORE_CASE)
        private const val PREFS_NAME = "bitperfect_player_prefs"
        private const val KEY_LAST_FLAC_URI = "last_flac_uri"
        private const val KEY_LAST_FLAC_PATH = "last_flac_path"
        private const val KEY_LAST_FRAME = "last_frame"
        private const val KEY_REPEAT_ENABLED = "repeat_enabled"
        private const val KEY_VOLUME_MODE_HW = "volume_mode_hw"
        private const val KEY_HW_VOLUME = "hw_volume_step"
        private const val KEY_SW_VOLUME = "sw_volume_percent"
        private const val KEY_EXCLUSIVE_MODE = "exclusive_mode_enabled"
        private const val KEY_AUTO_RELEASE_CALL = "auto_release_call_enabled"
        private const val KEY_AUTO_RELEASE_MEDIA = "auto_release_media_enabled"
        private const val KEY_AUTO_RESUME = "auto_resume_enabled"
        private const val KEY_LOCK_HW_VOL_ON_SW = "lock_hw_vol_on_sw"
        private const val KEY_PERSIST_HW_VOL_ON_RELEASE = "persist_hw_vol_on_release"
        private const val KEY_INTERCEPT_VOL_KEYS = "intercept_vol_keys"
        private const val KEY_VOL_KEYS_FOLLOW_ACTIVE_MODE = "vol_keys_follow_active_mode"
        private const val KEY_BUFFER_PRESET = "usb_buffer_preset"
        private const val KEY_CROSSFEED = "crossfeed_enabled"
    }

    private val serviceConnection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
            val binder = service as BitPerfectService.LocalBinder
            playbackService = binder.getService()
            playbackService?.player = player
            playbackService?.isVolumeKeyInterceptEnabled = isInterceptVolKeysEnabled
            playbackService?.onPauseRequested = {
                runOnUiThread {
                    savePlaybackPosition()
                    callAudioHandler.abandonAudioFocus()
                    if (player.isExclusiveMode) {
                        player.pause()
                        releaseUsbToAndroid(isManual = false)
                    } else {
                        player.pause()
                    }
                }
            }
            playbackService?.onPlayRequested = {
                runOnUiThread {
                    btnPlayPause.performClick()
                }
            }
            isBound = true
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            playbackService = null
            isBound = false
        }
    }

    private val selectFlacLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocument()
    ) { uri: Uri? ->
        uri?.let {
            try {
                contentResolver.takePersistableUriPermission(
                    it, Intent.FLAG_GRANT_READ_URI_PERMISSION
                )
            } catch (_: Exception) {
            }
            lifecycleScope.launch(Dispatchers.IO) {
                val success = player.loadTrack(this@MainActivity, it)
                withContext(Dispatchers.Main) {
                    if (success) {
                        saveLastTrackInfo(uri = it.toString(), path = null, frame = 0L)
                        val format = player.playbackState.value.metadata?.formatDescription ?: "Audio"
                        Toast.makeText(this@MainActivity, "$format Track Loaded Successfully", Toast.LENGTH_SHORT).show()
                    } else {
                        Toast.makeText(this@MainActivity, "Failed to load audio file", Toast.LENGTH_LONG).show()
                    }
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        BitPerfectService.mainActivityClass = MainActivity::class.java
        setContentView(R.layout.activity_main)

        initViews()
        initAudioEngine()
        setupListeners()
        observePlaybackState()

        if (!handleIntent(intent)) {
            restoreLastPlayedTrack()
        }

        val serviceIntent = Intent(this, BitPerfectService::class.java)
        bindService(serviceIntent, serviceConnection, Context.BIND_AUTO_CREATE)

        val isDebuggable = (applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0
        if (isDebuggable) {
            val simFilter = IntentFilter().apply {
                addAction("com.audiophile.bitperfect.SIMULATE_CALL")
                addAction("com.audiophile.bitperfect.SIMULATE_MEDIA")
                addAction("com.audiophile.bitperfect.SIMULATE_PAUSE")
                addAction("com.audiophile.bitperfect.ACTION_PLAY")
                addAction("com.audiophile.bitperfect.ACTION_PAUSE")
                addAction("com.audiophile.bitperfect.ACTION_STOP")
                addAction("com.audiophile.bitperfect.ACTION_RELEASE")
                addAction("com.audiophile.bitperfect.ACTION_CLAIM")
                addAction("com.audiophile.bitperfect.TEST_JAVA_SET_INTERFACE")
                addAction("com.audiophile.bitperfect.DUMP_USB")
                addAction("com.audiophile.bitperfect.RESET_USB")
            }
            ContextCompat.registerReceiver(this, callSimReceiver, simFilter, ContextCompat.RECEIVER_NOT_EXPORTED)
            isSimReceiverRegistered = true
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (intent.action == UsbManager.ACTION_USB_DEVICE_ATTACHED && ::usbReceiver.isInitialized) {
            lifecycleScope.launch(Dispatchers.IO) {
                usbReceiver.scanForConnectedAudioDevices()
            }
        }
        handleIntent(intent)
    }

    private fun handleIntent(intent: Intent): Boolean {
        val path = intent.getStringExtra("filePath")
        if (!path.isNullOrEmpty()) {
            lifecycleScope.launch(Dispatchers.IO) {
                val success = player.loadTrack(path)
                if (success) {
                    saveLastTrackInfo(uri = null, path = path, frame = 0L)
                }
            }
            return true
        }
        val uri = intent.data
        if (uri != null) {
            try {
                contentResolver.takePersistableUriPermission(
                    uri, Intent.FLAG_GRANT_READ_URI_PERMISSION
                )
            } catch (_: Exception) {
            }
            lifecycleScope.launch(Dispatchers.IO) {
                val success = player.loadTrack(this@MainActivity, uri)
                if (success) {
                    saveLastTrackInfo(uri = uri.toString(), path = null, frame = 0L)
                }
            }
            return true
        }
        return false
    }

    private fun saveLastTrackInfo(uri: String?, path: String?, frame: Long? = null) {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val editor = prefs.edit()
        if (uri != null) {
            editor.putString(KEY_LAST_FLAC_URI, uri)
            editor.remove(KEY_LAST_FLAC_PATH)
            currentFlacUriString = uri
            currentFlacPath = null
        } else if (path != null) {
            editor.putString(KEY_LAST_FLAC_PATH, path)
            editor.remove(KEY_LAST_FLAC_URI)
            currentFlacPath = path
            currentFlacUriString = null
        }
        if (frame != null && frame >= 0L) {
            editor.putLong(KEY_LAST_FRAME, frame)
        }
        editor.apply()
    }

    private fun savePlaybackPosition() {
        val curFrame = player.playbackState.value.currentFrame
        if (curFrame >= 0L) {
            val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            prefs.edit().putLong(KEY_LAST_FRAME, curFrame).apply()
        }
    }

    private fun restoreLastPlayedTrack() {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val savedPath = prefs.getString(KEY_LAST_FLAC_PATH, null)
        val savedUriStr = prefs.getString(KEY_LAST_FLAC_URI, null)
        val savedFrame = prefs.getLong(KEY_LAST_FRAME, 0L).coerceAtLeast(0L)

        lifecycleScope.launch(Dispatchers.IO) {
            if (!savedPath.isNullOrEmpty()) {
                val file = File(savedPath)
                if (file.exists() && file.canRead()) {
                    val success = player.loadTrack(savedPath)
                    if (success) {
                        currentFlacPath = savedPath
                        if (savedFrame > 0L) {
                            player.seekToFrame(savedFrame)
                        }
                        Log.i("MainActivity", "Successfully restored last played track from path: $savedPath at frame $savedFrame")
                        return@launch
                    }
                }
            }

            if (!savedUriStr.isNullOrEmpty()) {
                try {
                    val uri = Uri.parse(savedUriStr)
                    try {
                        contentResolver.takePersistableUriPermission(
                            uri, Intent.FLAG_GRANT_READ_URI_PERMISSION
                        )
                    } catch (_: Exception) {
                    }
                    val success = player.loadTrack(this@MainActivity, uri)
                    if (success) {
                        currentFlacUriString = savedUriStr
                        if (savedFrame > 0L) {
                            player.seekToFrame(savedFrame)
                        }
                        Log.i("MainActivity", "Successfully restored last played track from URI: $savedUriStr at frame $savedFrame")
                        return@launch
                    } else {
                        Log.w("MainActivity", "Failed to load saved track URI: $savedUriStr")
                    }
                } catch (e: Exception) {
                    Log.w("MainActivity", "Error restoring saved track URI: ${e.message}", e)
                }
            }

            try {
                val persistedList = contentResolver.persistedUriPermissions
                val lastPerm = persistedList.lastOrNull { it.isReadPermission }
                if (lastPerm != null) {
                    val uri = lastPerm.uri
                    val success = player.loadTrack(this@MainActivity, uri)
                    if (success) {
                        currentFlacUriString = uri.toString()
                        saveLastTrackInfo(uri = uri.toString(), path = null, frame = 0L)
                        Log.i("MainActivity", "Restored track from persistedUriPermissions: $uri")
                    }
                }
            } catch (e: Exception) {
                Log.w("MainActivity", "Error querying persistedUriPermissions: ${e.message}")
            }
        }
    }

    private fun initViews() {
        viewDacIndicator = findViewById(R.id.viewDacIndicator)
        tvDacName = findViewById(R.id.tvDacName)
        tvDacDetails = findViewById(R.id.tvDacDetails)
        btnDacInspector = findViewById(R.id.btnDacInspector)
        tvUsbExclusiveStatus = findViewById(R.id.tvUsbExclusiveStatus)
        btnToggleUsbExclusive = findViewById(R.id.btnToggleUsbExclusive)
        btnToggleUsbExclusive.text = "SCAN FOR DAC"
        btnToggleUsbExclusive.backgroundTintList = ColorStateList.valueOf(getColor(R.color.accent_cyan))
        btnToggleUsbExclusive.setTextColor(getColor(R.color.bg_dark))
        btnToggleUsbExclusive.isEnabled = true
        tvBitPerfectBadge = findViewById(R.id.tvBitPerfectBadge)
        tvSourceFormat = findViewById(R.id.tvSourceFormat)
        tvDacFormat = findViewById(R.id.tvDacFormat)
        tvBypassStatus = findViewById(R.id.tvBypassStatus)
        tvTrackTitle = findViewById(R.id.tvTrackTitle)
        tvTrackArtist = findViewById(R.id.tvTrackArtist)
        seekBarProgress = findViewById(R.id.seekBarProgress)
        tvCurrentTime = findViewById(R.id.tvCurrentTime)
        tvTotalTime = findViewById(R.id.tvTotalTime)
        btnSelectFlac = findViewById(R.id.btnSelectFlac)
        btnPlayPause = findViewById(R.id.btnPlayPause)
        btnStop = findViewById(R.id.btnStop)
        btnRepeat = findViewById(R.id.btnRepeat)
        tvStatusMessage = findViewById(R.id.tvStatusMessage)
        seekBarVolume = findViewById(R.id.seekBarVolume)
        tvVolumeLabel = findViewById(R.id.tvVolumeLabel)
        btnModeHw = findViewById(R.id.btnModeHw)
        btnModeSw = findViewById(R.id.btnModeSw)
        tvVolumeModeDesc = findViewById(R.id.tvVolumeModeDesc)
        swExclusiveMode = findViewById(R.id.swExclusiveMode)
        swAutoReleaseCall = findViewById(R.id.swAutoReleaseCall)
        swAutoReleaseMedia = findViewById(R.id.swAutoReleaseMedia)
        swAutoResume = findViewById(R.id.swAutoResume)
        swLockHwVolOnSw = findViewById(R.id.swLockHwVolOnSw)
        swPersistHwVolOnRelease = findViewById(R.id.swPersistHwVolOnRelease)
        swInterceptVolKeys = findViewById(R.id.swInterceptVolKeys)
        swVolKeysFollowActiveMode = findViewById(R.id.swVolKeysFollowActiveMode)
        toggleGroupBuffer = findViewById(R.id.toggleGroupBuffer)
        btnBufferLow = findViewById(R.id.btnBufferLow)
        btnBufferBalanced = findViewById(R.id.btnBufferBalanced)
        btnBufferSafe = findViewById(R.id.btnBufferSafe)
        swCrossfeed = findViewById(R.id.swCrossfeed)
        tvLivePpm = findViewById(R.id.tvLivePpm)
        tvLiveFreq = findViewById(R.id.tvLiveFreq)
        tvLiveSyncStatus = findViewById(R.id.tvLiveSyncStatus)
        tvLiveBusStats = findViewById(R.id.tvLiveBusStats)
    }

    private fun initAudioEngine() {
        usbDriver = UsbAudioDriver()
        player = BitPerfectPlayer(usbDriver)
        usbReceiver = UsbDeviceReceiver(this, this)
        usbReceiver.register()
        callAudioHandler = CallAudioHandler(this, this).apply {
            isPlayerPlaying = { player.playbackState.value.status == PlayerStatus.PLAYING }
            isHoldingDac = { player.isUsbBitPerfectActive() }
            isManuallyReleased = { usbReceiver.isManuallyReleased }
            onFastReleaseUsb = {
                lifecycleScope.launch(Dispatchers.IO) {
                    player.fastReleaseToKernel()
                }
            }
        }
    }

    private fun setupListeners() {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

        // Load ALL saved preferences BEFORE applying volume mode or touching the DAC.
        isRepeatMode = prefs.getBoolean(KEY_REPEAT_ENABLED, false)
        player.setRepeat(isRepeatMode)
        updateRepeatUi(isRepeatMode)

        isLockHwVolOnSwEnabled = prefs.getBoolean(KEY_LOCK_HW_VOL_ON_SW, true)
        swLockHwVolOnSw.isChecked = isLockHwVolOnSwEnabled

        isPersistHwVolOnReleaseEnabled = prefs.getBoolean(KEY_PERSIST_HW_VOL_ON_RELEASE, true)
        swPersistHwVolOnRelease.isChecked = isPersistHwVolOnReleaseEnabled
        player.setPersistHwVolOnRelease(isPersistHwVolOnReleaseEnabled)

        isInterceptVolKeysEnabled = prefs.getBoolean(KEY_INTERCEPT_VOL_KEYS, true)
        swInterceptVolKeys.isChecked = isInterceptVolKeysEnabled
        playbackService?.isVolumeKeyInterceptEnabled = isInterceptVolKeysEnabled

        isVolKeysFollowActiveModeEnabled = prefs.getBoolean(KEY_VOL_KEYS_FOLLOW_ACTIVE_MODE, true)
        swVolKeysFollowActiveMode.isChecked = isVolKeysFollowActiveModeEnabled
        player.followActiveModeForVolKeys = isVolKeysFollowActiveModeEnabled

        isHardwareVolumeMode = prefs.getBoolean(KEY_VOLUME_MODE_HW, false)
        currentHwVolumeStep = prefs.getInt(KEY_HW_VOLUME, 90).coerceIn(0, 100)
        currentSwVolumePercent = prefs.getInt(KEY_SW_VOLUME, 100).coerceIn(0, 100)

        val dacHeaderClickListener = View.OnClickListener {
            if (usbReceiver.getConnectedDac() == null) {
                Toast.makeText(this, "Scanning for USB DAC...", Toast.LENGTH_SHORT).show()
                lifecycleScope.launch(Dispatchers.IO) {
                    val found = usbReceiver.scanForConnectedAudioDevices()
                    if (!found) {
                        withContext(Dispatchers.Main) {
                            Toast.makeText(this@MainActivity, "No USB DAC detected. Check OTG cable.", Toast.LENGTH_SHORT).show()
                        }
                    }
                }
            } else {
                showDacInspector()
            }
        }
        viewDacIndicator.setOnClickListener(dacHeaderClickListener)
        tvDacName.setOnClickListener(dacHeaderClickListener)
        tvDacDetails.setOnClickListener(dacHeaderClickListener)

        btnSelectFlac.setOnClickListener {
            selectFlacLauncher.launch(arrayOf("audio/*", "application/octet-stream", "*/*"))
        }

        btnToggleUsbExclusive.setOnClickListener {
            toggleUsbExclusiveMode()
        }

        val exclusiveModeEnabled = prefs.getBoolean(KEY_EXCLUSIVE_MODE, true)
        swExclusiveMode.isChecked = exclusiveModeEnabled
        player.setExclusiveMode(exclusiveModeEnabled)
        updateExclusiveModeUi(exclusiveModeEnabled)

        swExclusiveMode.setOnCheckedChangeListener { _, isChecked ->
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_EXCLUSIVE_MODE, isChecked).apply()
            player.setExclusiveMode(isChecked)
            updateExclusiveModeUi(isChecked)
            val msg = if (isChecked) "Exclusive Mode: Direct USB Bit-Perfect (AudioFlinger Bypassed)" else "Shared Mode: Standard Android Audio (Mixes with YouTube/System)"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        val autoReleaseCall = prefs.getBoolean(KEY_AUTO_RELEASE_CALL, true)
        swAutoReleaseCall.isChecked = autoReleaseCall
        callAudioHandler.autoReleaseCallEnabled = autoReleaseCall

        val autoReleaseMedia = prefs.getBoolean(KEY_AUTO_RELEASE_MEDIA, true)
        swAutoReleaseMedia.isChecked = autoReleaseMedia
        callAudioHandler.autoReleaseMediaEnabled = autoReleaseMedia

        val autoResume = prefs.getBoolean(KEY_AUTO_RESUME, true)
        swAutoResume.isChecked = autoResume
        callAudioHandler.autoResumeEnabled = autoResume

        val bufferPreset = prefs.getInt(KEY_BUFFER_PRESET, 1).coerceIn(0, 2)
        player.setBufferPreset(bufferPreset)
        when (bufferPreset) {
            0 -> toggleGroupBuffer.check(R.id.btnBufferLow)
            2 -> toggleGroupBuffer.check(R.id.btnBufferSafe)
            else -> toggleGroupBuffer.check(R.id.btnBufferBalanced)
        }

        toggleGroupBuffer.addOnButtonCheckedListener { _, checkedId, isChecked ->
            if (isChecked) {
                val newPreset = when (checkedId) {
                    R.id.btnBufferLow -> 0
                    R.id.btnBufferSafe -> 2
                    else -> 1
                }
                player.setBufferPreset(newPreset)
                getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putInt(KEY_BUFFER_PRESET, newPreset).apply()
                val isHs = usbReceiver.getConnectedDac()?.capabilities?.isHighSpeed ?: true
                val presetName = if (isHs) {
                    when (newPreset) {
                        0 -> "4ms Low Latency (High-Speed)"
                        2 -> "64ms High Stability (High-Speed)"
                        else -> "16ms Balanced (High-Speed)"
                    }
                } else {
                    when (newPreset) {
                        0 -> "32ms Low Latency (Full-Speed)"
                        2 -> "128ms High Stability (Full-Speed)"
                        else -> "64ms Balanced (Full-Speed)"
                    }
                }
                Toast.makeText(this, "USB Buffer: $presetName", Toast.LENGTH_SHORT).show()
            }
        }

        val savedCrossfeed = prefs.getBoolean(KEY_CROSSFEED, false)
        swCrossfeed.isChecked = savedCrossfeed
        player.setCrossfeedEnabled(savedCrossfeed)
        swCrossfeed.setOnCheckedChangeListener { _, isChecked ->
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CROSSFEED, isChecked).apply()
            player.setCrossfeedEnabled(isChecked)
            val msg = if (isChecked) "Bauer Crossfeed ENABLED (Natural Headphone Acoustics)" else "Bauer Crossfeed DISABLED (Bit-Perfect Pure Direct)"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        player.onVolumeChanged = { step, isHw ->
            runOnUiThread {
                applyVolume(step, savePref = true, setPlayer = false, targetIsHw = isHw)
            }
        }

        swAutoReleaseCall.setOnCheckedChangeListener { _, isChecked ->
            callAudioHandler.autoReleaseCallEnabled = isChecked
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_AUTO_RELEASE_CALL, isChecked).apply()
            val msg = if (isChecked) "Auto-release for calls ENABLED" else "Auto-release for calls DISABLED"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        swAutoReleaseMedia.setOnCheckedChangeListener { _, isChecked ->
            callAudioHandler.autoReleaseMediaEnabled = isChecked
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_AUTO_RELEASE_MEDIA, isChecked).apply()
            val msg = if (isChecked) "Auto-release for other media ENABLED" else "Auto-release for other media DISABLED"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        swAutoResume.setOnCheckedChangeListener { _, isChecked ->
            callAudioHandler.autoResumeEnabled = isChecked
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_AUTO_RESUME, isChecked).apply()
            val msg = if (isChecked) "Auto-resume playback after call / media ENABLED" else "Auto-resume playback DISABLED"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        swLockHwVolOnSw.setOnCheckedChangeListener { _, isChecked ->
            isLockHwVolOnSwEnabled = isChecked
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_LOCK_HW_VOL_ON_SW, isChecked).apply()
            if (!isHardwareVolumeMode) {
                setVolumeMode(isHw = false, savePref = false)
            }
            val msg = if (isChecked) "HW DAC volume locked at current step in SW mode" else "HW DAC volume resets to 0 dB Unity Gain in SW mode"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        swPersistHwVolOnRelease.setOnCheckedChangeListener { _, isChecked ->
            isPersistHwVolOnReleaseEnabled = isChecked
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_PERSIST_HW_VOL_ON_RELEASE, isChecked).apply()
            player.setPersistHwVolOnRelease(isChecked)
            val msg = if (isChecked) "HW volume persistent on release (keeps current dB for YouTube/calls)" else "HW volume resets to 0 dBFS Unity Gain on release"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        swInterceptVolKeys.setOnCheckedChangeListener { _, isChecked ->
            isInterceptVolKeysEnabled = isChecked
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_INTERCEPT_VOL_KEYS, isChecked).apply()
            playbackService?.isVolumeKeyInterceptEnabled = isChecked
            val msg = if (isChecked) "Hardware volume buttons control DAC volume" else "Hardware volume buttons control system volume"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        swVolKeysFollowActiveMode.setOnCheckedChangeListener { _, isChecked ->
            isVolKeysFollowActiveModeEnabled = isChecked
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_VOL_KEYS_FOLLOW_ACTIVE_MODE, isChecked).apply()
            player.followActiveModeForVolKeys = isChecked
            val msg = if (isChecked) "Volume keys adjust active mode (HW or SW)" else "Volume keys always adjust HW volume"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        btnPlayPause.setOnClickListener {
            val state = player.playbackState.value
            when (state.status) {
                PlayerStatus.PLAYING -> {
                    wasPlayingBeforeCall = false
                    wasPlayingBeforeMedia = false
                    savePlaybackPosition()
                    callAudioHandler.abandonAudioFocus()
                    if (player.isExclusiveMode) {
                        releaseUsbToAndroid(isManual = false)
                    } else {
                        player.pause()
                    }
                }
                PlayerStatus.PAUSED -> {
                    currentFlacUriString?.let { saveLastTrackInfo(uri = it, path = null) }
                    currentFlacPath?.let { saveLastTrackInfo(uri = null, path = it) }
                    callAudioHandler.suppressExternalDetection(800L)
                    callAudioHandler.resetMediaActive()
                    callAudioHandler.requestAudioFocus()
                    if (player.isExclusiveMode) {
                        reacquireAndPlay()
                    } else {
                        restoreVolumeStateToPlayer()
                        player.resume()
                    }
                }
                else -> {
                    currentFlacUriString?.let { saveLastTrackInfo(uri = it, path = null) }
                    currentFlacPath?.let { saveLastTrackInfo(uri = null, path = it) }
                    callAudioHandler.suppressExternalDetection(800L)
                    callAudioHandler.resetMediaActive()
                    callAudioHandler.requestAudioFocus()
                    if (player.isExclusiveMode) {
                        if (state.metadata == null) {
                            Toast.makeText(this, "Select an audio track to play", Toast.LENGTH_SHORT).show()
                        } else {
                            reacquireAndPlay()
                        }
                    } else {
                        if (state.metadata == null) {
                            Toast.makeText(this, "Select an audio track to play", Toast.LENGTH_SHORT).show()
                        } else {
                            restoreVolumeStateToPlayer()
                            player.play()
                        }
                    }
                }
            }
        }

        btnStop.setOnClickListener {
            wasPlayingBeforeCall = false
            wasPlayingBeforeMedia = false
            player.stop()
            callAudioHandler.abandonAudioFocus()
            if (player.isExclusiveMode) {
                releaseUsbToAndroid(isManual = false)
            }
            val prefsStop = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            prefsStop.edit().putLong(KEY_LAST_FRAME, 0L).apply()
        }

        btnRepeat.setOnClickListener {
            isRepeatMode = !isRepeatMode
            player.setRepeat(isRepeatMode)
            updateRepeatUi(isRepeatMode)
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_REPEAT_ENABLED, isRepeatMode).apply()
            val msg = if (isRepeatMode) "Repeat: ON (Seamless Loop)" else "Repeat: OFF"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        btnDacInspector.setOnClickListener { showDacInspector() }

        btnModeHw.setOnClickListener { setVolumeMode(isHw = true) }

        btnModeSw.setOnClickListener { setVolumeMode(isHw = false) }

        seekBarProgress.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                if (fromUser) {
                    val meta = player.playbackState.value.metadata
                    if (meta != null) {
                        val previewSec = (meta.durationSeconds * (progress / 1000.0)).toLong()
                        tvCurrentTime.text = formatTime(previewSec)
                    }
                    if (!isUserDraggingSeekBar) {
                        player.seekToPercent(progress / 1000.0f)
                        savePlaybackPosition()
                    }
                }
            }

            override fun onStartTrackingTouch(seekBar: SeekBar?) {
                isUserDraggingSeekBar = true
            }

            override fun onStopTrackingTouch(seekBar: SeekBar?) {
                isUserDraggingSeekBar = false
                val progress = seekBar?.progress ?: return
                player.seekToPercent(progress / 1000.0f)
                savePlaybackPosition()
            }
        })

        seekBarVolume.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                if (fromUser) {
                    applyVolume(progress)
                }
            }

            override fun onStartTrackingTouch(seekBar: SeekBar?) {}
            override fun onStopTrackingTouch(seekBar: SeekBar?) {}
        })

        // Apply loaded saved volume mode once, without sending transient 100% beforehand.
        setVolumeMode(isHw = isHardwareVolumeMode, savePref = false)
    }

    private fun showDacInspector() {
        lifecycleScope.launch(Dispatchers.IO) {
            val dump = usbDriver.getDeviceDump()
            withContext(Dispatchers.Main) {
                if (!isFinishing && !isDestroyed) {
                    AlertDialog.Builder(this@MainActivity)
                        .setTitle("USB Audio Class Inspector")
                        .setMessage(dump)
                        .setPositiveButton("Close", null)
                        .show()
                }
            }
        }
    }

    private fun reacquireAndPlay() {
        lifecycleScope.launch(Dispatchers.IO) {
            val dac = usbTransitionMutex.withLock {
                if (usbReceiver.isReleasedToAndroid || usbReceiver.getConnectedDac() == null) {
                    val success = usbReceiver.reacquireExclusiveControl()
                    if (!success) return@withLock null
                }
                val connected = usbReceiver.getConnectedDac()
                if (connected != null && (lastAttachedDac !== connected || !usbDriver.isDeviceOpen())) {
                    player.attachDac(connected)
                    lastAttachedDac = connected
                }
                connected
            }
            if (dac != null) {
                withContext(Dispatchers.Main) {
                    if (isFinishing || isDestroyed) return@withContext
                    updateUsbExclusiveUi(isExclusive = true)
                    restoreVolumeStateToPlayer()
                    player.play()
                }
            } else {
                withContext(Dispatchers.Main) {
                    if (isFinishing || isDestroyed) return@withContext
                    Toast.makeText(this@MainActivity, "Connect a USB DAC or tap SCAN FOR DAC", Toast.LENGTH_SHORT).show()
                }
            }
        }
    }

    private fun setVolumeMode(isHw: Boolean, savePref: Boolean = true) {
        isHardwareVolumeMode = isHw
        player.isHardwareVolume = isHw
        if (savePref) {
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_VOLUME_MODE_HW, isHw).apply()
        }
        btnModeHw.text = "🎛️ HW VOL ($currentHwVolumeStep)"
        btnModeSw.text = "💻 SW VOL ($currentSwVolumePercent)"
        if (isHw) {
            btnModeHw.setBackgroundColor(getColor(R.color.accent_gold))
            btnModeHw.setTextColor(getColor(R.color.bg_dark))
            btnModeSw.setBackgroundColor(getColor(R.color.card_stroke))
            btnModeSw.setTextColor(getColor(R.color.text_secondary))
            seekBarVolume.max = 100
            seekBarVolume.progress = currentHwVolumeStep
            tvVolumeModeDesc.text = "100-step hardware DAC gain (0.5 dB/step) via USB Feature Unit (100% Bit-Perfect Direct Stream)"
            player.setVolume(1.0f, isHardware = false)
            applyVolume(currentHwVolumeStep, savePref = false, targetIsHw = true)
        } else {
            btnModeSw.setBackgroundColor(getColor(R.color.accent_cyan))
            btnModeSw.setTextColor(getColor(R.color.bg_dark))
            btnModeHw.setBackgroundColor(getColor(R.color.card_stroke))
            btnModeHw.setTextColor(getColor(R.color.text_secondary))
            seekBarVolume.max = 100
            seekBarVolume.progress = currentSwVolumePercent
            if (isLockHwVolOnSwEnabled) {
                val hwFraction = currentHwVolumeStep / 100.0f
                player.setVolume(hwFraction, isHardware = true)
                val hwDb = -50.0f + (currentHwVolumeStep * 0.50f)
                val hwStatus = if (currentHwVolumeStep == 100) "0.0 dB" else String.format(Locale.US, "%.1f dB", hwDb)
                tvVolumeModeDesc.text = String.format(
                    Locale.US,
                    "100-step 64-bit software volume (HW DAC Volume locked at Level %d / %s)",
                    currentHwVolumeStep, hwStatus
                )
            } else {
                player.setVolume(1.0f, isHardware = true)
                tvVolumeModeDesc.text = "100-step 64-bit software volume (HW DAC Volume reset to Level 100 / 0.0 dB Unity Gain)"
            }
            applyVolume(currentSwVolumePercent, savePref = false, targetIsHw = false)
        }
    }

    private fun applyVolume(value: Int, savePref: Boolean = true, setPlayer: Boolean = true, targetIsHw: Boolean = isHardwareVolumeMode) {
        val clamped = value.coerceIn(0, 100)
        if (targetIsHw) {
            currentHwVolumeStep = clamped
            btnModeHw.text = "🎛️ HW VOL ($currentHwVolumeStep)"
            if (isHardwareVolumeMode) {
                seekBarVolume.progress = currentHwVolumeStep
                if (setPlayer) {
                    player.setVolume(currentHwVolumeStep / 100.0f, isHardware = true)
                }
                val db = -50.0f + (currentHwVolumeStep * 0.50f)
                tvVolumeLabel.text = if (currentHwVolumeStep == 100) {
                    "Level 100 / 100 (0.0 dB - Hardware DAC)"
                } else {
                    String.format(Locale.US, "Level %d / 100 (%.1f dB - Hardware DAC)", currentHwVolumeStep, db)
                }
            } else {
                if (setPlayer) {
                    player.setVolume(currentHwVolumeStep / 100.0f, isHardware = true)
                }
                if (isLockHwVolOnSwEnabled) {
                    val hwDb = -50.0f + (currentHwVolumeStep * 0.50f)
                    val hwStatus = if (currentHwVolumeStep == 100) "0.0 dB" else String.format(Locale.US, "%.1f dB", hwDb)
                    tvVolumeLabel.text = if (currentSwVolumePercent == 100) {
                        "100% (Bit-Perfect Direct • HW Locked: Lvl $currentHwVolumeStep [$hwStatus])"
                    } else {
                        "$currentSwVolumePercent% (64-bit Scaled • HW Locked: Lvl $currentHwVolumeStep [$hwStatus])"
                    }
                    tvVolumeModeDesc.text = String.format(
                        Locale.US,
                        "100-step 64-bit software volume (HW DAC Volume locked at Level %d / %s)",
                        currentHwVolumeStep, hwStatus
                    )
                }
            }
            if (savePref) {
                getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putInt(KEY_HW_VOLUME, currentHwVolumeStep).apply()
            }
        } else {
            currentSwVolumePercent = clamped
            btnModeSw.text = "💻 SW VOL ($currentSwVolumePercent)"
            if (!isHardwareVolumeMode) {
                seekBarVolume.progress = currentSwVolumePercent
                if (setPlayer) {
                    player.setVolume(currentSwVolumePercent / 100.0f, isHardware = false)
                }
                if (isLockHwVolOnSwEnabled) {
                    val hwDb = -50.0f + (currentHwVolumeStep * 0.50f)
                    val hwStatus = if (currentHwVolumeStep == 100) "0.0 dB" else String.format(Locale.US, "%.1f dB", hwDb)
                    tvVolumeLabel.text = if (currentSwVolumePercent == 100) {
                        "100% (Bit-Perfect Direct • HW Locked: Lvl $currentHwVolumeStep [$hwStatus])"
                    } else {
                        "$currentSwVolumePercent% (64-bit Scaled • HW Locked: Lvl $currentHwVolumeStep [$hwStatus])"
                    }
                } else {
                    tvVolumeLabel.text = if (currentSwVolumePercent == 100) {
                        "100% (Bit-Perfect Direct • HW: Unity Gain 0.0 dB)"
                    } else {
                        "$currentSwVolumePercent% (64-bit Scaled • HW: Unity Gain 0.0 dB)"
                    }
                }
            } else {
                if (setPlayer) {
                    player.setVolume(currentSwVolumePercent / 100.0f, isHardware = false)
                }
            }
            if (savePref) {
                getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putInt(KEY_SW_VOLUME, currentSwVolumePercent).apply()
            }
        }
        if (targetIsHw == isHardwareVolumeMode) {
            playbackService?.syncVolumeProvider(clamped)
        }
    }

    private fun restoreVolumeStateToPlayer() {
        val hwFraction = if (isHardwareVolumeMode || isLockHwVolOnSwEnabled) (currentHwVolumeStep / 100.0f) else 1.0f
        val swFraction = currentSwVolumePercent / 100.0f
        player.restoreVolume(hwFraction, swFraction, isHardwareVolumeMode)
    }

    private fun toggleUsbExclusiveMode() {
        if (!player.isExclusiveMode) {
            Toast.makeText(this, "Shared Mode is active. Toggle 'Exclusive USB Direct Mode' switch above to enable bit-perfect USB control.", Toast.LENGTH_SHORT).show()
            return
        }

        if (usbReceiver.isReleasedToAndroid) {
            btnToggleUsbExclusive.isEnabled = false
            lifecycleScope.launch(Dispatchers.IO) {
                val pair = usbTransitionMutex.withLock {
                    val success = usbReceiver.reacquireExclusiveControl()
                    val dac = usbReceiver.getConnectedDac()
                    if (success && dac != null && (lastAttachedDac !== dac || !usbDriver.isDeviceOpen())) {
                        player.attachDac(dac)
                        lastAttachedDac = dac
                    }
                    Pair(success, dac)
                }
                withContext(Dispatchers.Main) {
                    if (isFinishing || isDestroyed) return@withContext
                    btnToggleUsbExclusive.isEnabled = true
                    if (pair.first && pair.second != null) {
                        updateUsbExclusiveUi(isExclusive = true)
                        restoreVolumeStateToPlayer()
                        Toast.makeText(this@MainActivity, "Exclusive USB Bit-Perfect Control Re-acquired!", Toast.LENGTH_SHORT).show()
                    } else {
                        Toast.makeText(this@MainActivity, "Failed to re-acquire USB DAC. Is it plugged in?", Toast.LENGTH_SHORT).show()
                    }
                }
            }
            return
        }

        if (usbReceiver.getConnectedDac() == null) {
            Toast.makeText(this, "Scanning for USB DAC...", Toast.LENGTH_SHORT).show()
            lifecycleScope.launch(Dispatchers.IO) {
                val found = usbReceiver.scanForConnectedAudioDevices()
                if (!found) {
                    withContext(Dispatchers.Main) {
                        if (isFinishing || isDestroyed) return@withContext
                        Toast.makeText(this@MainActivity, "No USB DAC detected. Check OTG cable connection.", Toast.LENGTH_SHORT).show()
                    }
                }
            }
            return
        }

        releaseUsbToAndroid(isManual = true)
        Toast.makeText(this, "USB DAC released. Android OS and other apps can now use the DAC!", Toast.LENGTH_LONG).show()
    }

    private fun releaseUsbToAndroid(isManual: Boolean = false) {
        if (usbReceiver.getConnectedDac() != null && !usbReceiver.isReleasedToAndroid) {
            updateUsbExclusiveUi(isExclusive = false)
            lifecycleScope.launch(Dispatchers.IO) {
                usbTransitionMutex.withLock {
                    player.pauseAndReleaseUsbToAndroid()
                    usbReceiver.releaseExclusiveControl(isManual = isManual, beforeClose = {})
                    lastAttachedDac = null
                    callAudioHandler.refreshSystemAudioRouting()
                }
            }
        }
    }

    private fun updateExclusiveModeUi(isExclusive: Boolean) {
        if (isExclusive) {
            swExclusiveMode.text = "⚡ Exclusive USB Direct Mode (Bit-Perfect)"
            swExclusiveMode.setTextColor(getColor(R.color.accent_green))
            btnToggleUsbExclusive.isEnabled = true
            updateUsbExclusiveUi(isExclusive = !usbReceiver.isReleasedToAndroid)
        } else {
            swExclusiveMode.text = "🌐 Shared Android OS Mode (Non-Exclusive)"
            swExclusiveMode.setTextColor(getColor(R.color.accent_cyan))
            tvUsbExclusiveStatus.text = "Shared Android Audio (AudioFlinger Active)"
            tvUsbExclusiveStatus.setTextColor(getColor(R.color.accent_cyan))
            tvBitPerfectBadge.text = "SHARED ANDROID AUDIO (NON-EXCLUSIVE)"
            tvBitPerfectBadge.setTextColor(getColor(R.color.accent_cyan))
            tvBypassStatus.text = "Standard Android Audio Mixer (YouTube & Apps Mix Freely)"
            btnToggleUsbExclusive.text = "SHARED MODE ACTIVE"
            btnToggleUsbExclusive.backgroundTintList = ColorStateList.valueOf(getColor(R.color.card_stroke))
            btnToggleUsbExclusive.setTextColor(getColor(R.color.text_muted))
            btnToggleUsbExclusive.isEnabled = false
        }
    }

    private fun updateUsbExclusiveUi(isExclusive: Boolean) {
        if (!player.isExclusiveMode) {
            tvUsbExclusiveStatus.text = "Shared Android Audio (AudioFlinger Active)"
            tvUsbExclusiveStatus.setTextColor(getColor(R.color.accent_cyan))
            btnToggleUsbExclusive.text = "SHARED MODE ACTIVE"
            btnToggleUsbExclusive.backgroundTintList = ColorStateList.valueOf(getColor(R.color.card_stroke))
            btnToggleUsbExclusive.setTextColor(getColor(R.color.text_muted))
            btnToggleUsbExclusive.isEnabled = false
            viewDacIndicator.setBackgroundResource(if (usbReceiver.getConnectedDac() != null) R.drawable.indicator_dot_green else R.drawable.indicator_dot_grey)
            tvBypassStatus.text = "Standard Android Audio Mixer (YouTube & Apps Mix Freely)"
            return
        }

        if (usbReceiver.getConnectedDac() == null && !usbReceiver.isReleasedToAndroid) {
            tvUsbExclusiveStatus.text = "No DAC Connected"
            tvUsbExclusiveStatus.setTextColor(getColor(R.color.text_muted))
            btnToggleUsbExclusive.text = "SCAN FOR DAC"
            btnToggleUsbExclusive.backgroundTintList = ColorStateList.valueOf(getColor(R.color.accent_cyan))
            btnToggleUsbExclusive.setTextColor(getColor(R.color.bg_dark))
            btnToggleUsbExclusive.isEnabled = true
            viewDacIndicator.setBackgroundResource(R.drawable.indicator_dot_grey)
            tvBypassStatus.text = "Connect USB DAC via OTG to enable bit-perfect stream"
            return
        }

        if (isExclusive) {
            tvUsbExclusiveStatus.text = "Exclusive Direct (Bit-Perfect)"
            tvUsbExclusiveStatus.setTextColor(getColor(R.color.accent_green))
            btnToggleUsbExclusive.text = "RELEASE TO ANDROID"
            btnToggleUsbExclusive.backgroundTintList = ColorStateList.valueOf(getColor(R.color.accent_gold))
            btnToggleUsbExclusive.setTextColor(getColor(R.color.bg_dark))
            btnToggleUsbExclusive.isEnabled = true
            viewDacIndicator.setBackgroundResource(R.drawable.indicator_dot_green)
            tvBypassStatus.text = "✓ Android AudioFlinger Bypassed  •  0 Resampling  •  0 Dither"
        } else {
            tvUsbExclusiveStatus.text = "Released (Android OS / Apps active)"
            tvUsbExclusiveStatus.setTextColor(getColor(R.color.accent_gold))
            btnToggleUsbExclusive.text = "CLAIM EXCLUSIVE"
            btnToggleUsbExclusive.backgroundTintList = ColorStateList.valueOf(getColor(R.color.accent_cyan))
            btnToggleUsbExclusive.setTextColor(getColor(R.color.bg_dark))
            btnToggleUsbExclusive.isEnabled = true
            viewDacIndicator.setBackgroundResource(R.drawable.indicator_dot_grey)
            tvBypassStatus.text = "USB Released to Android System Audio"
            tvBitPerfectBadge.text = "BIT-PERFECT STANDBY (DAC RELEASED)"
            tvBitPerfectBadge.setTextColor(getColor(R.color.text_muted))
        }
    }

    private fun updateRepeatUi(enabled: Boolean) {
        if (enabled) {
            btnRepeat.text = "🔂 ON"
            btnRepeat.setTextColor(getColor(R.color.bg_dark))
            btnRepeat.backgroundTintList = ColorStateList.valueOf(getColor(R.color.accent_cyan))
            btnRepeat.strokeColor = ColorStateList.valueOf(getColor(R.color.accent_cyan))
        } else {
            btnRepeat.text = "🔁 OFF"
            btnRepeat.setTextColor(getColor(R.color.text_secondary))
            btnRepeat.backgroundTintList = ColorStateList.valueOf(android.R.color.transparent)
            btnRepeat.strokeColor = ColorStateList.valueOf(getColor(R.color.card_stroke))
        }
    }

    private fun shouldInterceptVolumeKeys(): Boolean {
        return isInterceptVolKeysEnabled &&
            player.isExclusiveMode &&
            usbReceiver.getConnectedDac() != null &&
            !usbReceiver.isReleasedToAndroid
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (shouldInterceptVolumeKeys() &&
            (event.keyCode == KeyEvent.KEYCODE_VOLUME_UP || event.keyCode == KeyEvent.KEYCODE_VOLUME_DOWN)
        ) {
            if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                val direction = if (event.keyCode == KeyEvent.KEYCODE_VOLUME_UP) +1 else -1
                player.adjustVolume(direction, stepDelta = 5)
            }
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if (shouldInterceptVolumeKeys() && (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN)) {
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent?): Boolean {
        if (shouldInterceptVolumeKeys() && (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN)) {
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    private fun observePlaybackState() {
        lifecycleScope.launch {
            var lastStatus: PlayerStatus? = null
            player.playbackState.collectLatest { state ->
                if (state.status != lastStatus) {
                    lastStatus = state.status
                    if (state.status == PlayerStatus.PLAYING) {
                        btnPlayPause.text = getString(R.string.btn_pause)
                        playbackService?.startForegroundWithNotification(state.metadata, true)
                    } else {
                        btnPlayPause.text = getString(R.string.btn_play)
                        if (state.status == PlayerStatus.PAUSED || state.status == PlayerStatus.STOPPED) {
                            playbackService?.updateNotification(state.metadata, false)
                        }
                    }
                }

                val meta = state.metadata
                if (state.isBitPerfectLocked && meta != null) {
                    if (isDsdMetadata(meta)) {
                        val dsdLabel = meta.format.takeIf { it.isNotBlank() } ?: meta.artist
                        tvBitPerfectBadge.text = "BIT-PERFECT DSD LOCKED (DoP 1.1)"
                        tvBitPerfectBadge.setTextColor(getColor(R.color.accent_green))
                        tvSourceFormat.text = "$dsdLabel (DoP 1.1)"
                        tvDacFormat.text = String.format(Locale.US, "%.1f kHz / 24-bit DoP PCM", meta.sampleRate / 1000.0)
                        tvBypassStatus.text = "✓ Android AudioFlinger Bypassed  •  DoP 1.1 Active  •  0 Resampling"
                    } else {
                        tvBitPerfectBadge.text = "BIT-PERFECT LOCKED (DIRECT HARDWARE)"
                        tvBitPerfectBadge.setTextColor(getColor(R.color.accent_green))
                        tvSourceFormat.text = String.format(Locale.US, "%.1f kHz / %d-bit", meta.sampleRate / 1000.0, meta.bitsPerSample)
                        tvDacFormat.text = String.format(Locale.US, "%.1f kHz / %d-bit PCM", meta.sampleRate / 1000.0, meta.bitsPerSample)
                        tvBypassStatus.text = "✓ Android AudioFlinger Bypassed  •  0 Resampling  •  0 Dither"
                    }
                } else if (!player.isExclusiveMode ||
                    ((state.status == PlayerStatus.PLAYING ||
                        (state.status == PlayerStatus.PAUSED && usbReceiver.getConnectedDac() != null && !usbReceiver.isReleasedToAndroid)) &&
                        !player.isUsingNativeDac())
                ) {
                    tvBitPerfectBadge.text = "SHARED ANDROID AUDIO (NON-EXCLUSIVE)"
                    tvBitPerfectBadge.setTextColor(getColor(R.color.accent_cyan))
                    tvSourceFormat.text = meta?.let { String.format(Locale.US, "%.1f kHz / %d-bit", it.sampleRate / 1000.0, it.bitsPerSample) } ?: "-- kHz / -- bit"
                    tvDacFormat.text = state.dacOutputDescription
                    tvBypassStatus.text = "Standard Android Audio Mixer (YouTube & Apps Mix Freely)"
                } else {
                    tvBitPerfectBadge.text = getString(R.string.bit_perfect_badge)
                    tvSourceFormat.text = meta?.let { String.format(Locale.US, "%.1f kHz / %d-bit", it.sampleRate / 1000.0, it.bitsPerSample) } ?: "-- kHz / -- bit"
                    tvDacFormat.text = state.dacOutputDescription
                    if (!usbReceiver.isReleasedToAndroid) {
                        tvBypassStatus.text = "Direct USB Hardware Stream"
                    }
                }

                // Update Live Hardware Oscillator Telemetry HUD
                if (state.status == PlayerStatus.PLAYING && player.isExclusiveMode && state.isBitPerfectLocked) {
                    val telem = withContext(Dispatchers.IO) { player.getTelemetry() }
                    if (telem != null && telem.actualFrequencyHz > 0.0) {
                        tvLiveFreq.text = String.format(Locale.US, "%,.2f Hz", telem.actualFrequencyHz)
                        tvLivePpm.text = String.format(Locale.US, "%+.1f PPM", telem.driftPpm)
                        if (Math.abs(telem.driftPpm) <= 15.0) {
                            tvLivePpm.setTextColor(getColor(R.color.accent_green))
                        } else if (Math.abs(telem.driftPpm) <= 50.0) {
                            tvLivePpm.setTextColor(getColor(R.color.accent_gold))
                        } else {
                            tvLivePpm.setTextColor(getColor(R.color.text_secondary))
                        }

                        tvLiveSyncStatus.text = if (telem.hasFeedback) {
                            "• Feedback Locked (${telem.feedbackUpdates} syn)"
                        } else {
                            "• Host Master Clock"
                        }

                        val isHighSpeed = usbReceiver.getConnectedDac()?.capabilities?.isHighSpeed ?: true
                        val bufferMs = if (isHighSpeed) {
                            when (telem.activeUrbs.toInt()) {
                                4 -> "4ms"
                                16 -> "64ms"
                                else -> "16ms"
                            }
                        } else {
                            when (telem.activeUrbs.toInt()) {
                                4 -> "32ms"
                                16 -> "128ms"
                                else -> "64ms"
                            }
                        }
                        tvLiveBusStats.text = "${telem.underrunCount} Underruns  •  $bufferMs Pipeline  •  ${telem.totalFramesStreamed} Frames"
                    } else {
                        tvLiveFreq.text = meta?.let { String.format(Locale.US, "%,.2f Hz", it.sampleRate.toDouble()) } ?: "-- Hz"
                        tvLivePpm.text = "±0.0 PPM"
                        tvLivePpm.setTextColor(getColor(R.color.accent_green))
                        tvLiveSyncStatus.text = "• Hardware Clock Active"
                        tvLiveBusStats.text = "0 Underruns  •  Direct Hardware Stream"
                    }
                } else {
                    tvLiveFreq.text = "-- Hz"
                    tvLivePpm.text = "±0.0 PPM"
                    tvLivePpm.setTextColor(getColor(R.color.text_secondary))
                    tvLiveSyncStatus.text = "• Stream Inactive"
                    tvLiveBusStats.text = "0 Underruns  •  Standby"
                }

                // Update Track Info
                meta?.let { m ->
                    tvTrackTitle.text = m.title.ifEmpty { "${m.formatDescription} Track" }
                    tvTrackArtist.text = if (m.artist.isNotEmpty()) {
                        "${m.artist} • ${m.album}"
                    } else {
                        m.formatDescription
                    }

                    val totalSec = m.durationSeconds.toLong()
                    tvTotalTime.text = formatTime(totalSec)

                    if (!isUserDraggingSeekBar) {
                        val currSec = (m.durationSeconds * (state.currentFrame.toDouble() / (m.totalFrames.coerceAtLeast(1)))).toLong()
                        tvCurrentTime.text = formatTime(currSec)
                        if (m.totalFrames > 0) {
                            val progress = ((state.currentFrame.toDouble() / m.totalFrames) * 1000).toInt().coerceIn(0, 1000)
                            seekBarProgress.progress = progress
                        }
                    }
                }

                tvStatusMessage.text = state.errorMessage ?: ""
            }
        }
    }

    private fun formatTime(seconds: Long): String {
        val safeSec = seconds.coerceAtLeast(0L)
        val m = safeSec / 60
        val s = safeSec % 60
        return String.format(Locale.US, "%02d:%02d", m, s)
    }

    override fun onDacAttached(device: UsbDacDevice) {
        lifecycleScope.launch(Dispatchers.IO) {
            val attachedHere = usbTransitionMutex.withLock {
                if (usbReceiver.getConnectedDac() !== device) return@withLock false
                if (lastAttachedDac === device && usbDriver.isDeviceOpen()) {
                    false
                } else {
                    player.attachDac(device)
                    lastAttachedDac = device
                    true
                }
            }
            withContext(Dispatchers.Main) {
                if (isFinishing || isDestroyed) return@withContext
                if (usbReceiver.getConnectedDac() !== device) return@withContext
                viewDacIndicator.setBackgroundResource(R.drawable.indicator_dot_green)
                tvDacName.text = device.deviceName
                val cap = device.capabilities
                if (cap != null) {
                    val maxRate = cap.supportedRates.maxOrNull()?.let { "${it / 1000} kHz" } ?: ""
                    val speed = if (cap.isHighSpeed) "High-Speed 480M" else "Full-Speed 12M"
                    tvDacDetails.text = "${device.manufacturerName} • ${cap.bitResolution}-bit $maxRate • $speed"
                } else {
                    tvDacDetails.text = "${device.manufacturerName} • ${device.hexId}"
                }
                if (attachedHere) {
                    updateUsbExclusiveUi(isExclusive = player.isExclusiveMode)
                    restoreVolumeStateToPlayer()
                    val activeStep = if (isHardwareVolumeMode) currentHwVolumeStep else currentSwVolumePercent
                    applyVolume(activeStep, savePref = false, setPlayer = false, targetIsHw = isHardwareVolumeMode)
                    Toast.makeText(this@MainActivity, "Bit-Perfect DAC Connected: ${device.deviceName}", Toast.LENGTH_SHORT).show()
                }
            }
        }
    }

    override fun onDacDetached(device: UsbDacDevice) {
        lifecycleScope.launch(Dispatchers.IO) {
            usbTransitionMutex.withLock {
                if (lastAttachedDac === device) {
                    lastAttachedDac = null
                }
                player.detachDacAndWait()
            }
            withContext(Dispatchers.Main) {
                if (isFinishing || isDestroyed) return@withContext
                if (usbReceiver.getConnectedDac() != null) return@withContext
                viewDacIndicator.setBackgroundResource(R.drawable.indicator_dot_grey)
                tvDacName.text = getString(R.string.no_dac_connected)
                tvDacDetails.text = getString(R.string.connect_dac_prompt)
                tvUsbExclusiveStatus.text = "No DAC Connected"
                tvUsbExclusiveStatus.setTextColor(getColor(R.color.text_muted))
                btnToggleUsbExclusive.text = "SCAN FOR DAC"
                btnToggleUsbExclusive.backgroundTintList = ColorStateList.valueOf(getColor(R.color.accent_cyan))
                btnToggleUsbExclusive.setTextColor(getColor(R.color.bg_dark))
                btnToggleUsbExclusive.isEnabled = true
                tvBypassStatus.text = "Connect USB DAC via OTG to enable bit-perfect stream"
                Toast.makeText(this@MainActivity, "DAC Disconnected", Toast.LENGTH_SHORT).show()
            }
        }
    }

    override fun onPermissionDenied(device: UsbDevice) {
        runOnUiThread {
            Toast.makeText(this, "USB DAC permission denied for ${safeUsbName(device)}", Toast.LENGTH_LONG).show()
        }
    }

    override fun onError(message: String) {
        runOnUiThread {
            Toast.makeText(this, message, Toast.LENGTH_SHORT).show()
        }
    }

    private fun releaseForExternalAudio(source: String, isCall: Boolean, isRinging: Boolean = false) {
        if (!player.isExclusiveMode) return
        runOnUiThread {
            val isPlaying = (player.playbackState.value.status == PlayerStatus.PLAYING)
            if (isCall) {
                if (isPlaying) wasPlayingBeforeCall = true
            } else {
                if (isPlaying) wasPlayingBeforeMedia = true
            }

            callAudioHandler.abandonAudioFocus()

            val callDesc = if (isRinging) "Incoming Ringing" else "Call Active"
            val statusDesc = if (isCall) "Released for Call ($callDesc)" else "Released for $source"

            updateUsbExclusiveUi(isExclusive = false)
            tvUsbExclusiveStatus.text = statusDesc
            tvUsbExclusiveStatus.setTextColor(getColor(R.color.accent_gold))

            lifecycleScope.launch(Dispatchers.IO) {
                player.fastReleaseToKernel()
                usbTransitionMutex.withLock {
                    player.pauseAndReleaseUsbToAndroid()
                    usbReceiver.releaseExclusiveControl(isManual = false, beforeClose = {})
                    lastAttachedDac = null
                    callAudioHandler.refreshSystemAudioRouting()
                }
            }
        }
    }

    override fun onCallDetected(isRinging: Boolean) {
        releaseForExternalAudio(source = "Call", isCall = true, isRinging = isRinging)
    }

    override fun onCallEnded() {
        if (!player.isExclusiveMode) return
        if (usbReceiver.isManuallyReleased) {
            wasPlayingBeforeCall = false
            return
        }
        runOnUiThread {
            val shouldResume = callAudioHandler.autoResumeEnabled && wasPlayingBeforeCall
            wasPlayingBeforeCall = false
            val msg = if (shouldResume) "📞 Call ended: Re-acquiring USB & auto-resuming playback..." else "📞 Call ended: Re-acquiring exclusive USB control..."
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
            lifecycleScope.launch(Dispatchers.IO) {
                val pair = usbTransitionMutex.withLock {
                    if (usbReceiver.isManuallyReleased) return@withLock Pair(false, null)
                    if (shouldResume) player.takeExclusiveControl()
                    val success = usbReceiver.reacquireExclusiveControl()
                    val dac = usbReceiver.getConnectedDac()
                    if (success && dac != null && (lastAttachedDac !== dac || !usbDriver.isDeviceOpen())) {
                        player.attachDac(dac)
                        lastAttachedDac = dac
                    }
                    Pair(success, dac)
                }
                if (pair.first && pair.second != null) {
                    withContext(Dispatchers.Main) {
                        if (isFinishing || isDestroyed) return@withContext
                        updateUsbExclusiveUi(isExclusive = true)
                        restoreVolumeStateToPlayer()
                        if (shouldResume) {
                            callAudioHandler.suppressExternalDetection(1500L)
                            callAudioHandler.resetMediaActive()
                            callAudioHandler.requestAudioFocus()
                            Toast.makeText(this@MainActivity, "Bit-perfect playback resumed", Toast.LENGTH_SHORT).show()
                            player.play()
                        }
                    }
                }
            }
        }
    }

    override fun onExternalMediaDetected(source: String) {
        releaseForExternalAudio(source = source, isCall = false)
    }

    override fun onResume() {
        super.onResume()
        isActivityInForeground = true
        if (::usbReceiver.isInitialized) {
            usbReceiver.startPolling()
            if (usbReceiver.getConnectedDac() == null && !usbReceiver.isReleasedToAndroid && !usbReceiver.isManuallyReleased) {
                lifecycleScope.launch(Dispatchers.IO) {
                    usbReceiver.scanForConnectedAudioDevices()
                }
            }
        }
    }

    override fun onPause() {
        super.onPause()
        isActivityInForeground = false
        savePlaybackPosition()
        callAudioHandler.clearPiidSuppression()
        if (::usbReceiver.isInitialized) {
            usbReceiver.stopPolling()
        }
    }

    override fun onStop() {
        super.onStop()
        isActivityInForeground = false
        savePlaybackPosition()
        val state = player.playbackState.value
        val externalReleaseInProgress = wasPlayingBeforeMedia || wasPlayingBeforeCall
        if (player.isExclusiveMode && state.status != PlayerStatus.PLAYING && !usbReceiver.isReleasedToAndroid && !externalReleaseInProgress) {
            Log.i("BitPerfectDriver", "MainActivity onStop: App hidden and not playing; auto-releasing DAC to Android")
            releaseUsbToAndroid(isManual = false)
        }
    }

    override fun onExternalMediaEnded() {
        if (!player.isExclusiveMode) return
        if (usbReceiver.isManuallyReleased) {
            wasPlayingBeforeMedia = false
            return
        }
        runOnUiThread {
            val shouldResume = callAudioHandler.autoResumeEnabled && wasPlayingBeforeMedia
            wasPlayingBeforeMedia = false
            if (shouldResume) {
                Log.i("BitPerfectDriver", "External media ended and auto-resume is ENABLED. Re-acquiring USB exclusive control and resuming playback...")
                Toast.makeText(this, "▶️ Media ended: Re-acquiring USB DAC & auto-resuming playback...", Toast.LENGTH_SHORT).show()
                callAudioHandler.suppressExternalDetection(1500L)
                callAudioHandler.suppressLastReleasedPiid(callAudioHandler.getLastReleasedPiid(), 3000L)
                lifecycleScope.launch(Dispatchers.IO) {
                    val pair = usbTransitionMutex.withLock {
                        if (usbReceiver.isManuallyReleased) return@withLock Pair(false, null)
                        val success = usbReceiver.reacquireExclusiveControl()
                        val dac = usbReceiver.getConnectedDac()
                        if (success && dac != null && (lastAttachedDac !== dac || !usbDriver.isDeviceOpen())) {
                            player.attachDac(dac)
                            lastAttachedDac = dac
                        }
                        Pair(success, dac)
                    }
                    if (pair.first && pair.second != null) {
                        withContext(Dispatchers.Main) {
                            if (isFinishing || isDestroyed) return@withContext
                            updateUsbExclusiveUi(isExclusive = true)
                            restoreVolumeStateToPlayer()
                            callAudioHandler.resetMediaActive()
                            callAudioHandler.requestAudioFocus()
                            Toast.makeText(this@MainActivity, "Bit-perfect playback resumed", Toast.LENGTH_SHORT).show()
                            player.play()
                        }
                    }
                }
            } else {
                Log.i("BitPerfectDriver", "External media ended (autoResume=$shouldResume); keeping DAC released to Android OS until user taps PLAY.")
            }
        }
    }

    override fun onDestroy() {
        super.onDestroy()
        savePlaybackPosition()
        if (isSimReceiverRegistered) {
            try {
                unregisterReceiver(callSimReceiver)
            } catch (_: Exception) {
            }
            isSimReceiverRegistered = false
        }
        callAudioHandler.release()
        usbReceiver.unregister()
        playbackService?.let { svc ->
            svc.onPauseRequested = null
            svc.onPlayRequested = null
            svc.onNextRequested = null
            svc.onPreviousRequested = null
            svc.onSeekRequested = null
            if (svc.player === player) {
                svc.player = null
            }
        }
        playbackService = null
        if (isBound) {
            unbindService(serviceConnection)
            isBound = false
        }
        player.onVolumeChanged = null
        player.release()
    }
}
