package com.audiophile.bitperfect.ui

import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.ServiceConnection
import android.content.res.ColorStateList
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.hardware.usb.UsbConstants
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.IBinder
import android.view.KeyEvent
import android.view.View
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.lifecycle.lifecycleScope
import com.audiophile.bitperfect.demo.R
import com.audiophile.bitperfect.player.BitPerfectPlayer
import com.audiophile.bitperfect.player.BitPerfectService
import com.audiophile.bitperfect.player.CallAudioHandler
import com.audiophile.bitperfect.player.CallAudioListener
import com.audiophile.bitperfect.player.PlayerStatus
import com.audiophile.bitperfect.usb.UsbAudioDriver
import com.audiophile.bitperfect.usb.UsbDacDevice
import com.audiophile.bitperfect.usb.UsbDacListener
import com.audiophile.bitperfect.usb.UsbDeviceReceiver
import android.util.Log
import com.google.android.material.button.MaterialButton
import com.google.android.material.switchmaterial.SwitchMaterial
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.util.Locale

class MainActivity : AppCompatActivity(), UsbDacListener, CallAudioListener {

    private lateinit var usbDriver: UsbAudioDriver
    private lateinit var player: BitPerfectPlayer
    private lateinit var usbReceiver: UsbDeviceReceiver
    private lateinit var callAudioHandler: CallAudioHandler
    private var wasPlayingBeforeCall: Boolean = false
    private var wasPlayingBeforeMedia: Boolean = false

    private val callSimReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            when (intent?.action) {
                "com.audiophile.bitperfect.SIMULATE_CALL" -> {
                    val isEnded = intent.getBooleanExtra("ended", false)
                    val isRinging = intent.getBooleanExtra("ringing", true)
                    if (isEnded) {
                        onCallEnded()
                    } else {
                        onCallDetected(isRinging)
                    }
                }
                "com.audiophile.bitperfect.SIMULATE_MEDIA" -> {
                    val isEnded = intent.getBooleanExtra("ended", false)
                    val source = intent.getStringExtra("source") ?: "YouTube / Spotify"
                    if (isEnded) {
                        onExternalMediaEnded()
                    } else {
                        onExternalMediaDetected(source)
                    }
                }
                "com.audiophile.bitperfect.SIMULATE_PAUSE" -> {
                    // Simulates onPause (user leaving the app) for ADB testing
                    callAudioHandler.clearPiidSuppression()
                    Log.i("BitPerfectDriver", "SIMULATE_PAUSE: piid+global suppression cleared")
                }
                "com.audiophile.bitperfect.ACTION_PLAY" -> {
                    btnPlayPause.performClick()
                }
                "com.audiophile.bitperfect.ACTION_PAUSE" -> {
                    if (player.playbackState.value.status == PlayerStatus.PLAYING) {
                        callAudioHandler.abandonAudioFocus()
                        releaseUsbToAndroid(isManual = false)
                    }
                }
                "com.audiophile.bitperfect.ACTION_STOP" -> {
                    btnStop.performClick()
                }
                "com.audiophile.bitperfect.ACTION_RELEASE" -> {
                    releaseUsbToAndroid(isManual = true)
                }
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
                            Log.i("BitPerfectDriver", "  DUMP_USB dev: name=$name vid=0x${Integer.toHexString(dev.vendorId)} pid=0x${Integer.toHexString(dev.productId)} class=0x${Integer.toHexString(dev.deviceClass)} sub=0x${Integer.toHexString(dev.deviceSubclass)} ifCount=${dev.interfaceCount} hasPerm=$hasPerm prod=${dev.productName} mfg=${dev.manufacturerName}")
                            for (i in 0 until dev.interfaceCount) {
                                val iface = dev.getInterface(i)
                                Log.i("BitPerfectDriver", "     iface[$i]: id=${iface.id} alt=${iface.alternateSetting} cls=0x${Integer.toHexString(iface.interfaceClass)} sub=0x${Integer.toHexString(iface.interfaceSubclass)} epCount=${iface.endpointCount}")
                            }
                            if (!hasPerm) {
                                Log.i("BitPerfectDriver", "  DUMP_USB: requesting permission for dev $name")
                                withContext(Dispatchers.Main) {
                                    usbReceiver.scanForConnectedAudioDevices()
                                }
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
                        Log.i("BitPerfectDriver", "TEST_JAVA: testing dev ${dev.deviceName} (${dev.productName}), ifCount=${dev.interfaceCount}")
                        for (i in 0 until dev.interfaceCount) {
                            val ifc = dev.getInterface(i)
                            Log.i("BitPerfectDriver", "   iface[$i]: id=${ifc.id}, alt=${ifc.alternateSetting}, cls=${ifc.interfaceClass}, sub=${ifc.interfaceSubclass}, eps=${ifc.endpointCount}")
                        }
                        val conn = dac?.connection ?: usbMgr.openDevice(dev)
                        if (conn == null) {
                            Log.e("BitPerfectDriver", "TEST_JAVA: openDevice returned null (hasPermission=${usbMgr.hasPermission(dev)})")
                            return@launch
                        }
                        val testBuf = ByteArray(64)
                        val t0 = System.currentTimeMillis()
                        val rDevDesc = conn.controlTransfer(0x80, 0x06, 0x0100, 0, testBuf, 18, 500)
                        val dtDevDesc = System.currentTimeMillis() - t0
                        Log.i("BitPerfectDriver", "TEST_STEP 1 (GET_DEVICE_DESC): ret=$rDevDesc in ${dtDevDesc}ms")

                        // Test each audio streaming interface
                        for (i in 0 until dev.interfaceCount) {
                            val ifc = dev.getInterface(i)
                            if (ifc.interfaceClass == UsbConstants.USB_CLASS_AUDIO && ifc.interfaceSubclass == 2) {
                                val tClaim = System.currentTimeMillis()
                                val claimed = conn.claimInterface(ifc, true)
                                Log.i("BitPerfectDriver", "TEST_STEP (CLAIM iface id=${ifc.id} alt=${ifc.alternateSetting}): claimed=$claimed in ${System.currentTimeMillis() - tClaim}ms")

                                val tSet = System.currentTimeMillis()
                                val setRet = conn.setInterface(ifc)
                                Log.i("BitPerfectDriver", "TEST_STEP (SET_INTERFACE iface id=${ifc.id} alt=${ifc.alternateSetting}): ret=$setRet in ${System.currentTimeMillis() - tSet}ms")
                            }
                        }
                    }
                }
                "com.audiophile.bitperfect.RESET_USB" -> {
                    lifecycleScope.launch(Dispatchers.IO) {
                        val dac = usbReceiver.getConnectedDac()
                        if (dac != null) {
                            val ret = UsbAudioDriver.resetDeviceFd(dac.fileDescriptor)
                            Log.i("BitPerfectDriver", "RESET_USB: resetDeviceFd returned $ret")
                        }
                        withContext(Dispatchers.Main) {
                            usbReceiver.scanForConnectedAudioDevices()
                        }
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
    private var currentFlacUriString: String? = null
    private var currentFlacPath: String? = null

    companion object {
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
                    player.pause()
                    savePlaybackPosition()
                    callAudioHandler.abandonAudioFocus()
                    releaseUsbToAndroid(isManual = false)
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
            } catch (e: Exception) {
                // Ignore if provider does not support persistable permissions
            }
            val success = player.loadTrack(this, it)
            if (success) {
                saveLastTrackInfo(uri = it.toString(), path = null, frame = 0L)
                val format = player.playbackState.value.metadata?.formatDescription ?: "Audio"
                Toast.makeText(this, "$format Track Loaded Successfully", Toast.LENGTH_SHORT).show()
            } else {
                Toast.makeText(this, "Failed to load audio file", Toast.LENGTH_LONG).show()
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

        val handled = handleIntent(intent)
        if (!handled) {
            restoreLastPlayedTrack()
        } else {
            val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            isRepeatMode = prefs.getBoolean(KEY_REPEAT_ENABLED, false)
            player.setRepeat(isRepeatMode)
            updateRepeatUi(isRepeatMode)
            isHardwareVolumeMode = prefs.getBoolean(KEY_VOLUME_MODE_HW, false)
            currentHwVolumeStep = prefs.getInt(KEY_HW_VOLUME, 90).coerceAtLeast(30)
            currentSwVolumePercent = prefs.getInt(KEY_SW_VOLUME, 100)
            setVolumeMode(isHardwareVolumeMode, savePref = false)
        }

        // Bind Foreground Playback Service
        val serviceIntent = Intent(this, BitPerfectService::class.java)
        bindService(serviceIntent, serviceConnection, Context.BIND_AUTO_CREATE)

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
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(callSimReceiver, simFilter, RECEIVER_EXPORTED)
        } else {
            registerReceiver(callSimReceiver, simFilter)
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (intent.action == UsbManager.ACTION_USB_DEVICE_ATTACHED) {
            if (::usbReceiver.isInitialized) {
                usbReceiver.scanForConnectedAudioDevices()
            }
        }
        handleIntent(intent)
    }

    private fun handleIntent(intent: Intent): Boolean {
        val path = intent.getStringExtra("filePath")
        if (!path.isNullOrEmpty()) {
            val success = player.loadTrack(path)
            if (success) {
                saveLastTrackInfo(uri = null, path = path, frame = 0L)
            }
            return success
        } else if (intent.data != null) {
            val uri = intent.data!!
            try {
                contentResolver.takePersistableUriPermission(
                    uri, Intent.FLAG_GRANT_READ_URI_PERMISSION
                )
            } catch (e: Exception) {}
            val success = player.loadTrack(this, uri)
            if (success) {
                saveLastTrackInfo(uri = uri.toString(), path = null, frame = 0L)
            }
            return success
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
        val state = player.playbackState.value
        val curFrame = state.currentFrame
        if (curFrame > 0L) {
            val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            prefs.edit().putLong(KEY_LAST_FRAME, curFrame).apply()
        }
    }

    private fun restoreLastPlayedTrack() {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

        // 1. Restore Repeat Mode
        isRepeatMode = prefs.getBoolean(KEY_REPEAT_ENABLED, false)
        player.setRepeat(isRepeatMode)
        updateRepeatUi(isRepeatMode)

        // 2. Restore Volume mode and levels
        isHardwareVolumeMode = prefs.getBoolean(KEY_VOLUME_MODE_HW, false)
        currentHwVolumeStep = prefs.getInt(KEY_HW_VOLUME, 90).coerceAtLeast(30)
        currentSwVolumePercent = prefs.getInt(KEY_SW_VOLUME, 100)
        setVolumeMode(isHardwareVolumeMode, savePref = false)

        // 3. Restore Track
        val savedPath = prefs.getString(KEY_LAST_FLAC_PATH, null)
        val savedUriStr = prefs.getString(KEY_LAST_FLAC_URI, null)
        val savedFrame = prefs.getLong(KEY_LAST_FRAME, 0L)

        if (!savedPath.isNullOrEmpty()) {
            val file = java.io.File(savedPath)
            if (file.exists() && file.canRead()) {
                val success = player.loadTrack(savedPath)
                if (success) {
                    currentFlacPath = savedPath
                    if (savedFrame > 0L) {
                        player.seekToFrame(savedFrame)
                    }
                    Log.i("MainActivity", "Successfully restored last played FLAC from path: $savedPath at frame $savedFrame")
                    return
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
                } catch (e: Exception) {}

                val success = player.loadTrack(this, uri)
                if (success) {
                    currentFlacUriString = savedUriStr
                    if (savedFrame > 0L) {
                        player.seekToFrame(savedFrame)
                    }
                    Log.i("MainActivity", "Successfully restored last played FLAC from URI: $savedUriStr at frame $savedFrame")
                    return
                } else {
                    Log.w("MainActivity", "Failed to load saved FLAC URI: $savedUriStr")
                }
            } catch (e: Exception) {
                Log.w("MainActivity", "Error restoring saved FLAC URI: ${e.message}", e)
            }
        }

        // Smart fallback: If SharedPreferences has no track yet, check persistedUriPermissions
        try {
            val persistedList = contentResolver.persistedUriPermissions
            val lastPerm = persistedList.lastOrNull { it.isReadPermission }
            if (lastPerm != null) {
                val uri = lastPerm.uri
                val success = player.loadTrack(this, uri)
                if (success) {
                    currentFlacUriString = uri.toString()
                    saveLastTrackInfo(uri = uri.toString(), path = null, frame = 0L)
                    Log.i("MainActivity", "Restored FLAC from persistedUriPermissions: $uri")
                }
            }
        } catch (e: Exception) {
            Log.w("MainActivity", "Error querying persistedUriPermissions: ${e.message}")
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
            isManuallyReleased = { usbReceiver.isManuallyReleased }
            onFastReleaseUsb = { player.fastReleaseToKernel() }
        }
        player.setPersistHwVolOnRelease(isPersistHwVolOnReleaseEnabled)
    }

    private fun setupListeners() {
        val dacHeaderClickListener = View.OnClickListener {
            if (usbReceiver.getConnectedDac() == null) {
                Toast.makeText(this, "Scanning for USB DAC...", Toast.LENGTH_SHORT).show()
                val found = usbReceiver.scanForConnectedAudioDevices()
                if (!found) {
                    Toast.makeText(this, "No USB DAC detected. Check OTG cable.", Toast.LENGTH_SHORT).show()
                }
            } else {
                val dump = usbDriver.getDeviceDump()
                AlertDialog.Builder(this)
                    .setTitle("USB Audio Class Inspector")
                    .setMessage(dump)
                    .setPositiveButton("Close", null)
                    .show()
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

        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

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

        val bufferPreset = prefs.getInt(KEY_BUFFER_PRESET, 1)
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
                val presetName = when (newPreset) {
                    0 -> "4ms Low Latency (Ultra-responsive)"
                    2 -> "64ms High Stability (Maximum jitter immunity)"
                    else -> "16ms Balanced (Audiophile default)"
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
            val msg = if (isChecked) "Auto-resume FLAC after call / media ENABLED" else "Auto-resume FLAC DISABLED"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        swLockHwVolOnSw.setOnCheckedChangeListener { _, isChecked ->
            isLockHwVolOnSwEnabled = isChecked
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_LOCK_HW_VOL_ON_SW, isChecked).apply()
            if (!isHardwareVolumeMode) {
                if (isChecked) {
                    val hwFraction = currentHwVolumeStep / 100.0f
                    player.setVolume(hwFraction, isHardware = true)
                } else {
                    player.setVolume(1.0f, isHardware = true)
                }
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
                        if (usbReceiver.isReleasedToAndroid) {
                            lifecycleScope.launch(Dispatchers.IO) {
                                val success = usbReceiver.reacquireExclusiveControl()
                                val dac = usbReceiver.getConnectedDac()
                                if (success && dac != null) {
                                    player.attachDac(dac)
                                    withContext(Dispatchers.Main) {
                                        updateUsbExclusiveUi(isExclusive = true)
                                        restoreVolumeStateToPlayer()
                                        player.play()
                                    }
                                } else {
                                    withContext(Dispatchers.Main) {
                                        Toast.makeText(this@MainActivity, "Connect a USB DAC or tap SCAN FOR DAC", Toast.LENGTH_SHORT).show()
                                    }
                                }
                            }
                        } else {
                            var dac = usbReceiver.getConnectedDac()
                            if (dac == null) {
                                usbReceiver.scanForConnectedAudioDevices()
                                dac = usbReceiver.getConnectedDac()
                            }
                            if (dac != null) {
                                player.attachDac(dac)
                                restoreVolumeStateToPlayer()
                                player.play()
                            } else {
                                Toast.makeText(this@MainActivity, "Connect a USB DAC to resume playback", Toast.LENGTH_SHORT).show()
                            }
                        }
                    } else {
                        // Shared mode: resume immediately through MediaPlayer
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
                        if (usbReceiver.isReleasedToAndroid) {
                            lifecycleScope.launch(Dispatchers.IO) {
                                val success = usbReceiver.reacquireExclusiveControl()
                                val dac = usbReceiver.getConnectedDac()
                                if (success && dac != null) {
                                    player.attachDac(dac)
                                    withContext(Dispatchers.Main) {
                                        updateUsbExclusiveUi(isExclusive = true)
                                        restoreVolumeStateToPlayer()
                                        player.play()
                                    }
                                } else {
                                    withContext(Dispatchers.Main) {
                                        Toast.makeText(this@MainActivity, "Connect a USB DAC or tap SCAN FOR DAC", Toast.LENGTH_SHORT).show()
                                    }
                                }
                            }
                        } else {
                            var dac = usbReceiver.getConnectedDac()
                            if (dac == null) {
                                usbReceiver.scanForConnectedAudioDevices()
                                dac = usbReceiver.getConnectedDac()
                            }
                            if (dac == null) {
                                Toast.makeText(this@MainActivity, "Connect a USB DAC to start playback", Toast.LENGTH_SHORT).show()
                            } else if (state.metadata == null) {
                                Toast.makeText(this@MainActivity, "Select an audio track to play", Toast.LENGTH_SHORT).show()
                            } else {
                                player.attachDac(dac)
                                restoreVolumeStateToPlayer()
                                player.play()
                            }
                        }
                    } else {
                        // Shared mode: standard playback
                        if (state.metadata == null) {
                            Toast.makeText(this@MainActivity, "Select an audio track to play", Toast.LENGTH_SHORT).show()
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
            val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            prefs.edit().putLong(KEY_LAST_FRAME, 0L).apply()
        }

        btnRepeat.setOnClickListener {
            isRepeatMode = !isRepeatMode
            player.setRepeat(isRepeatMode)
            updateRepeatUi(isRepeatMode)
            val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            prefs.edit().putBoolean(KEY_REPEAT_ENABLED, isRepeatMode).apply()
            val msg = if (isRepeatMode) "Repeat: ON (Seamless Loop)" else "Repeat: OFF"
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }

        btnDacInspector.setOnClickListener {
            val dump = usbDriver.getDeviceDump()
            AlertDialog.Builder(this)
                .setTitle("USB Audio Class Inspector")
                .setMessage(dump)
                .setPositiveButton("Close", null)
                .show()
        }

        btnModeHw.setOnClickListener {
            setVolumeMode(isHw = true)
        }

        btnModeSw.setOnClickListener {
            setVolumeMode(isHw = false)
        }

        seekBarProgress.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            var userDragging = false
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                if (fromUser) {
                    val fraction = progress / 1000.0f
                    player.seekToPercent(fraction)
                }
            }
            override fun onStartTrackingTouch(seekBar: SeekBar?) { userDragging = true }
            override fun onStopTrackingTouch(seekBar: SeekBar?) {
                userDragging = false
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

        // Initialize volume mode from saved preferences
        val savedHw = prefs.getBoolean(KEY_VOLUME_MODE_HW, false)
        setVolumeMode(isHw = savedHw, savePref = false)
    }

    private fun setVolumeMode(isHw: Boolean, savePref: Boolean = true) {
        isHardwareVolumeMode = isHw
        player.isHardwareVolume = isHw
        if (savePref) {
            val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            prefs.edit().putBoolean(KEY_VOLUME_MODE_HW, isHw).apply()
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
            // In HW mode, ensure software volume is 100% unity gain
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
        if (targetIsHw) {
            currentHwVolumeStep = value.coerceIn(0, 100)
            btnModeHw.text = "🎛️ HW VOL ($currentHwVolumeStep)"
            if (isHardwareVolumeMode) {
                seekBarVolume.progress = currentHwVolumeStep
                val fraction = currentHwVolumeStep / 100.0f
                if (setPlayer) {
                    player.setVolume(fraction, isHardware = true)
                }
                val db = -50.0f + (currentHwVolumeStep * 0.50f)
                if (currentHwVolumeStep == 100) {
                    tvVolumeLabel.text = "Level 100 / 100 (0.0 dB - Hardware DAC)"
                } else {
                    tvVolumeLabel.text = String.format(Locale.US, "Level %d / 100 (%.1f dB - Hardware DAC)", currentHwVolumeStep, db)
                }
            } else {
                if (setPlayer) {
                    val fraction = currentHwVolumeStep / 100.0f
                    player.setVolume(fraction, isHardware = true)
                }
                if (isLockHwVolOnSwEnabled) {
                    val hwDb = -50.0f + (currentHwVolumeStep * 0.50f)
                    val hwStatus = if (currentHwVolumeStep == 100) "0.0 dB" else String.format(Locale.US, "%.1f dB", hwDb)
                    if (currentSwVolumePercent == 100) {
                        tvVolumeLabel.text = "100% (Bit-Perfect Direct • HW Locked: Lvl $currentHwVolumeStep [$hwStatus])"
                    } else {
                        tvVolumeLabel.text = "$currentSwVolumePercent% (64-bit Scaled • HW Locked: Lvl $currentHwVolumeStep [$hwStatus])"
                    }
                    tvVolumeModeDesc.text = String.format(
                        Locale.US,
                        "100-step 64-bit software volume (HW DAC Volume locked at Level %d / %s)",
                        currentHwVolumeStep, hwStatus
                    )
                }
            }
            if (savePref) {
                val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                prefs.edit().putInt(KEY_HW_VOLUME, currentHwVolumeStep).apply()
            }
        } else {
            currentSwVolumePercent = value.coerceIn(0, 100)
            btnModeSw.text = "💻 SW VOL ($currentSwVolumePercent)"
            if (!isHardwareVolumeMode) {
                seekBarVolume.progress = currentSwVolumePercent
                val fraction = currentSwVolumePercent / 100.0f
                if (setPlayer) {
                    player.setVolume(fraction, isHardware = false)
                }
                if (isLockHwVolOnSwEnabled) {
                    val hwDb = -50.0f + (currentHwVolumeStep * 0.50f)
                    val hwStatus = if (currentHwVolumeStep == 100) "0.0 dB" else String.format(Locale.US, "%.1f dB", hwDb)
                    if (currentSwVolumePercent == 100) {
                        tvVolumeLabel.text = "100% (Bit-Perfect Direct • HW Locked: Lvl $currentHwVolumeStep [$hwStatus])"
                    } else {
                        tvVolumeLabel.text = "$currentSwVolumePercent% (64-bit Scaled • HW Locked: Lvl $currentHwVolumeStep [$hwStatus])"
                    }
                } else {
                    if (currentSwVolumePercent == 100) {
                        tvVolumeLabel.text = "100% (Bit-Perfect Direct • HW: Unity Gain 0.0 dB)"
                    } else {
                        tvVolumeLabel.text = "$currentSwVolumePercent% (64-bit Scaled • HW: Unity Gain 0.0 dB)"
                    }
                }
            } else {
                if (setPlayer) {
                    val fraction = currentSwVolumePercent / 100.0f
                    player.setVolume(fraction, isHardware = false)
                }
            }
            if (savePref) {
                val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                prefs.edit().putInt(KEY_SW_VOLUME, currentSwVolumePercent).apply()
            }
        }
        playbackService?.syncVolumeProvider(value)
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

        if (usbReceiver.getConnectedDac() == null) {
            Toast.makeText(this, "Scanning for USB DAC...", Toast.LENGTH_SHORT).show()
            val found = usbReceiver.scanForConnectedAudioDevices()
            if (!found) {
                Toast.makeText(this, "No USB DAC detected. Check OTG cable connection.", Toast.LENGTH_SHORT).show()
            }
            return
        }

        if (usbReceiver.isReleasedToAndroid) {
            btnToggleUsbExclusive.isEnabled = false
            lifecycleScope.launch(Dispatchers.IO) {
                val success = usbReceiver.reacquireExclusiveControl()
                val dac = usbReceiver.getConnectedDac()
                if (success && dac != null) {
                    player.attachDac(dac)
                }
                withContext(Dispatchers.Main) {
                    btnToggleUsbExclusive.isEnabled = true
                    if (success && dac != null) {
                        updateUsbExclusiveUi(isExclusive = true)
                        restoreVolumeStateToPlayer()
                        Toast.makeText(this@MainActivity, "Exclusive USB Bit-Perfect Control Re-acquired!", Toast.LENGTH_SHORT).show()
                    } else {
                        Toast.makeText(this@MainActivity, "Failed to re-acquire USB DAC. Is it plugged in?", Toast.LENGTH_SHORT).show()
                    }
                }
            }
        } else {
            releaseUsbToAndroid(isManual = true)
            Toast.makeText(this, "USB DAC released. Android OS and other apps can now use the DAC!", Toast.LENGTH_LONG).show()
        }
    }

    private fun releaseUsbToAndroid(isManual: Boolean = false) {
        if (usbReceiver.getConnectedDac() != null && !usbReceiver.isReleasedToAndroid) {
            updateUsbExclusiveUi(isExclusive = false)
            lifecycleScope.launch(Dispatchers.IO) {
                player.pauseAndReleaseUsbToAndroid()
                usbReceiver.markReleasedToAndroid(isManual = isManual)
                callAudioHandler.refreshSystemAudioRouting()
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

        if (usbReceiver.getConnectedDac() == null) {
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

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (isInterceptVolKeysEnabled && (event.keyCode == KeyEvent.KEYCODE_VOLUME_UP || event.keyCode == KeyEvent.KEYCODE_VOLUME_DOWN)) {
            if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                val direction = if (event.keyCode == KeyEvent.KEYCODE_VOLUME_UP) +1 else -1
                player.adjustVolume(direction, stepDelta = 5)
            }
            return true // Consume both ACTION_DOWN and ACTION_UP so Android system volume UI never shows
        }
        return super.dispatchKeyEvent(event)
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if (isInterceptVolKeysEnabled && (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN)) {
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent?): Boolean {
        if (isInterceptVolKeysEnabled && (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN)) {
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    private fun observePlaybackState() {
        lifecycleScope.launch {
            var lastStatus: PlayerStatus? = null
            player.playbackState.collectLatest { state ->
                // Update Play/Pause button and service notification when status changes
                if (state.status != lastStatus) {
                    lastStatus = state.status
                    if (state.status == PlayerStatus.PLAYING) {
                        btnPlayPause.text = getString(R.string.btn_pause)
                        playbackService?.startForegroundWithNotification(state.metadata, true)
                    } else {
                        btnPlayPause.text = getString(R.string.btn_play)
                        if (state.status == PlayerStatus.PAUSED) {
                            playbackService?.updateNotification(state.metadata, false)
                        }
                    }
                }

                // Update Bit-Perfect Verification Monitor
                val meta = state.metadata
                if (state.isBitPerfectLocked && meta != null) {
                    val isDsd = meta.artist.contains("DSD")
                    if (isDsd) {
                        tvBitPerfectBadge.text = "BIT-PERFECT DSD LOCKED (DoP 1.1)"
                        tvBitPerfectBadge.setTextColor(getColor(R.color.accent_green))
                        tvSourceFormat.text = "${meta.artist} (DoP 1.1)"
                        tvDacFormat.text = "${meta.sampleRate / 1000.0} kHz / 24-bit DoP PCM"
                        tvBypassStatus.text = "✓ Android AudioFlinger Bypassed  •  DoP 1.1 Active  •  0 Resampling"
                    } else {
                        tvBitPerfectBadge.text = "BIT-PERFECT LOCKED (DIRECT HARDWARE)"
                        tvBitPerfectBadge.setTextColor(getColor(R.color.accent_green))
                        tvSourceFormat.text = "${meta.sampleRate / 1000.0} kHz / ${meta.bitsPerSample}-bit"
                        tvDacFormat.text = "${meta.sampleRate / 1000.0} kHz / ${meta.bitsPerSample}-bit PCM"
                        tvBypassStatus.text = "✓ Android AudioFlinger Bypassed  •  0 Resampling  •  0 Dither"
                    }
                } else if (!player.isExclusiveMode) {
                    tvBitPerfectBadge.text = "SHARED ANDROID AUDIO (NON-EXCLUSIVE)"
                    tvBitPerfectBadge.setTextColor(getColor(R.color.accent_cyan))
                    tvSourceFormat.text = state.metadata?.let { "${it.sampleRate / 1000.0} kHz / ${it.bitsPerSample}-bit" } ?: "-- kHz / -- bit"
                    tvDacFormat.text = state.dacOutputDescription
                    tvBypassStatus.text = "Standard Android Audio Mixer (YouTube & Apps Mix Freely)"
                } else {
                    tvBitPerfectBadge.text = getString(R.string.bit_perfect_badge)
                    tvSourceFormat.text = state.metadata?.let { "${it.sampleRate / 1000.0} kHz / ${it.bitsPerSample}-bit" } ?: "-- kHz / -- bit"
                    tvDacFormat.text = state.dacOutputDescription
                    if (!usbReceiver.isReleasedToAndroid) {
                        tvBypassStatus.text = "Direct USB Hardware Stream"
                    }
                }

                // Update Live Hardware Oscillator Telemetry HUD
                if (state.status == PlayerStatus.PLAYING && player.isExclusiveMode) {
                    val telem = player.getTelemetry()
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
                            "• EP 0x09 Feedback Locked (${telem.feedbackUpdates} syn)"
                        } else {
                            "• Host Master Clock"
                        }

                        val bufferMs = when (telem.activeUrbs.toInt()) {
                            4 -> "4ms"
                            16 -> "64ms"
                            else -> "16ms"
                        }
                        tvLiveBusStats.text = "${telem.underrunCount} Underruns  •  $bufferMs Pipeline  •  ${telem.totalFramesStreamed} Frames"
                    } else {
                        tvLiveFreq.text = state.metadata?.let { String.format(Locale.US, "%,.2f Hz", it.sampleRate.toDouble()) } ?: "-- Hz"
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
                state.metadata?.let { meta ->
                    tvTrackTitle.text = meta.title.ifEmpty { "${meta.formatDescription} Track" }
                    tvTrackArtist.text = if (meta.artist.isNotEmpty()) {
                        "${meta.artist} • ${meta.album}"
                    } else {
                        meta.formatDescription
                    }

                    val totalSec = meta.durationSeconds.toLong()
                    val currSec = (meta.durationSeconds * (state.currentFrame.toDouble() / (meta.totalFrames.coerceAtLeast(1)))).toLong()

                    tvCurrentTime.text = formatTime(currSec)
                    tvTotalTime.text = formatTime(totalSec)

                    if (meta.totalFrames > 0) {
                        val progress = ((state.currentFrame.toDouble() / meta.totalFrames) * 1000).toInt()
                        seekBarProgress.progress = progress
                    }
                }

                // Error message
                tvStatusMessage.text = state.errorMessage ?: ""
            }
        }
    }

    private fun formatTime(seconds: Long): String {
        val m = seconds / 60
        val s = seconds % 60
        return String.format(Locale.US, "%02d:%02d", m, s)
    }

    override fun onDacAttached(device: UsbDacDevice) {
        runOnUiThread {
            viewDacIndicator.setBackgroundResource(R.drawable.indicator_dot_green)
            tvDacName.text = device.deviceName
            player.attachDac(device)
            val cap = device.capabilities
            if (cap != null) {
                val maxRate = cap.supportedRates.maxOrNull()?.let { "${it / 1000} kHz" } ?: ""
                val speed = if (cap.isHighSpeed) "High-Speed 480M" else "Full-Speed 12M"
                tvDacDetails.text = "${device.manufacturerName} • ${cap.bitResolution}-bit $maxRate • $speed"
            } else {
                tvDacDetails.text = "${device.manufacturerName} • ${device.hexId}"
            }
            updateUsbExclusiveUi(isExclusive = true)
            restoreVolumeStateToPlayer()
            if (isHardwareVolumeMode) {
                applyVolume(currentHwVolumeStep)
            } else {
                applyVolume(currentSwVolumePercent)
            }
            Toast.makeText(this, "Bit-Perfect DAC Connected: ${device.deviceName}", Toast.LENGTH_SHORT).show()
        }
    }

    override fun onDacDetached(device: UsbDacDevice) {
        runOnUiThread {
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
            player.detachDac()
            Toast.makeText(this, "DAC Disconnected", Toast.LENGTH_SHORT).show()
        }
    }

    override fun onPermissionDenied(device: UsbDevice) {
        runOnUiThread {
            Toast.makeText(this, "USB DAC permission denied for ${device.productName}", Toast.LENGTH_LONG).show()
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
            // 1. Instantly release USB endpoints back to Linux kernel in <2ms BEFORE doing any UI or coroutines!
            player.fastReleaseToKernel()

            val isPlaying = (player.playbackState.value.status == PlayerStatus.PLAYING)
            if (isCall) {
                if (isPlaying) wasPlayingBeforeCall = true
            } else {
                if (isPlaying) wasPlayingBeforeMedia = true
            }

            // Unconditionally abandon audio focus so external app gets audio output
            callAudioHandler.abandonAudioFocus()

            val callDesc = if (isRinging) "Incoming Ringing" else "Call Active"
            val statusDesc = if (isCall) "Released for Call ($callDesc)" else "Released for $source"

            updateUsbExclusiveUi(isExclusive = false)
            tvUsbExclusiveStatus.text = statusDesc
            tvUsbExclusiveStatus.setTextColor(getColor(R.color.accent_gold))

            lifecycleScope.launch(Dispatchers.IO) {
                callAudioHandler.refreshSystemAudioRouting()
                player.pauseAndReleaseUsbToAndroid()
                usbReceiver.markReleasedToAndroid(isManual = false)
            }
        }
    }

    override fun onCallDetected(isRinging: Boolean) {
        releaseForExternalAudio(source = "Call", isCall = true, isRinging = isRinging)
    }

    override fun onCallEnded() {
        if (!player.isExclusiveMode) return
        runOnUiThread {
            val shouldResume = callAudioHandler.autoResumeEnabled && wasPlayingBeforeCall
            wasPlayingBeforeCall = false
            if (shouldResume) player.takeExclusiveControl()
            val msg = if (shouldResume) "📞 Call ended: Re-acquiring USB & auto-resuming FLAC..." else "📞 Call ended: Re-acquiring exclusive USB control..."
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
            lifecycleScope.launch(Dispatchers.IO) {
                val success = usbReceiver.reacquireExclusiveControl()
                val dac = usbReceiver.getConnectedDac()
                if (success && dac != null) {
                    player.attachDac(dac)
                    withContext(Dispatchers.Main) {
                        updateUsbExclusiveUi(isExclusive = true)
                        if (shouldResume) {
                            callAudioHandler.suppressExternalDetection(1500L)
                            callAudioHandler.resetMediaActive()
                            callAudioHandler.requestAudioFocus()
                            Toast.makeText(this@MainActivity, "Bit-perfect playback resumed", Toast.LENGTH_SHORT).show()
                        } else {
                            restoreVolumeStateToPlayer()
                        }
                    }
                    if (shouldResume) {
                        player.play()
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
            // Only scan if DAC is not intentionally released to Android (e.g. YouTube using it).
            // If the user wants BitPerfect to reclaim the DAC, they press Play.
            if (usbReceiver.getConnectedDac() == null && !usbReceiver.isReleasedToAndroid) {
                usbReceiver.scanForConnectedAudioDevices()
            }
        }
    }

    override fun onPause() {
        super.onPause()
        isActivityInForeground = false
        savePlaybackPosition()
        // User is leaving the app — clear suppression so YouTube/Spotify can reclaim audio immediately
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
        // Don't auto-release if we're already handling an external media/call release.
        // releaseForExternalAudio() already queued the release on an IO coroutine;
        // calling releaseUsbToAndroid() here again would race with that and destroy
        // the wasPlayingBefore* flags we need for auto-resume.
        val externalReleaseInProgress = wasPlayingBeforeMedia || wasPlayingBeforeCall
        if (player.isExclusiveMode && state.status != PlayerStatus.PLAYING && !usbReceiver.isReleasedToAndroid && !externalReleaseInProgress) {
            Log.i("BitPerfectDriver", "MainActivity onStop: App hidden and not playing; auto-releasing DAC to Android")
            releaseUsbToAndroid(isManual = false)
        }
    }

    override fun onExternalMediaEnded() {
        if (!player.isExclusiveMode) return
        runOnUiThread {
            val shouldResume = callAudioHandler.autoResumeEnabled && wasPlayingBeforeMedia
            wasPlayingBeforeMedia = false
            if (shouldResume) {
                Log.i("BitPerfectDriver", "External media ended and auto-resume is ENABLED. Re-acquiring USB exclusive control and resuming FLAC playback...")
                Toast.makeText(this, "▶️ Media ended: Re-acquiring USB DAC & auto-resuming FLAC...", Toast.LENGTH_SHORT).show()
                // Set suppression NOW, before the coroutine, so YouTube can't re-steal
                // the DAC during the ~200ms reacquire window
                callAudioHandler.suppressExternalDetection(1500L)
                callAudioHandler.suppressLastReleasedPiid(callAudioHandler.getLastReleasedPiid(), 3000L)
                lifecycleScope.launch(Dispatchers.IO) {
                    val success = usbReceiver.reacquireExclusiveControl()
                    val dac = usbReceiver.getConnectedDac()
                    if (success && dac != null) {
                        player.attachDac(dac)
                        withContext(Dispatchers.Main) {
                            updateUsbExclusiveUi(isExclusive = true)
                            callAudioHandler.resetMediaActive()
                            callAudioHandler.requestAudioFocus()
                            Toast.makeText(this@MainActivity, "Bit-perfect playback resumed", Toast.LENGTH_SHORT).show()
                        }
                        player.play()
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
        try {
            unregisterReceiver(callSimReceiver)
        } catch (e: Exception) {}
        callAudioHandler.release()
        usbReceiver.unregister()
        if (isBound) {
            unbindService(serviceConnection)
            isBound = false
        }
        player.release()
    }
}
