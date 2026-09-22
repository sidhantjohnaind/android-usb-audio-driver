# Android Bit-Perfect USB Audio Class Driver (`android-usb-audio-driver`)

A high-performance, audiophile-grade **user-space USB Audio Class (UAC 1.0 & UAC 2.0) driver** and **bit-perfect audio engine** for Android.

This implementation completely bypasses Android's `AudioFlinger`, the Linux ALSA kernel mixer, and system sample rate conversion (SRC). It directly interfaces with USB DAC endpoints via Android's USB Host API and Linux USBFS ioctls, delivering 1:1 bit-exact audio streams up to **384+ kHz / 32-bit** and **Native/DoP DSD**.

---

## Architecture Overview

```
 ┌────────────────────────────────────────────────────────┐
 │                 Lossless Audio Source                  │
 │          (FLAC, WAV, DSD, PCM up to 384k/32b)          │
 └───────────────────────────┬────────────────────────────┘
                             │
                             ▼
 ┌────────────────────────────────────────────────────────┐
 │           Native Audio Engine & Decoders               │
 │  - Lossless integer decoding (`dr_flac`, `dr_wav`)     │
 │  - Integer sample packer (16-bit, 24-bit, 32-bit)      │
 │  - Meier Headphone Crossfeed DSP & Sinc Resampler      │
 └───────────────────────────┬────────────────────────────┘
                             │ Raw Integer PCM Frames
                             ▼
 ┌────────────────────────────────────────────────────────┐
 │       Isochronous USB Streamer (`uac_streamer.c`)      │
 │  - High-Speed USB microframe scheduler (8,000 µf/s)    │
 │  - Bresenham fractional clock accumulator              │
 │  - Multi-buffered URB ring queue                       │
 └───────────────────────────┬────────────────────────────┘
                             │ USB Request Blocks (URBs)
                             ▼
 ┌────────────────────────────────────────────────────────┐
 │        Direct Linux USBFS (`/dev/bus/usb/...`)         │
 │  - `ioctl(fd, USBDEVFS_SUBMITURB, &urb)`               │
 │  - `ioctl(fd, USBDEVFS_REAPURB, &reaped)`              │
 │                                                        │
 │   ❌ BYPASSES ANDROID AUDIOFLINGER                     │
 │   ❌ BYPASSES SYSTEM MIXER RESAMPLING (NO 48 kHz SRC)  │
 │   ❌ BYPASSES SYSTEM VOLUME TRUNCATION / DITHER        │
 └───────────────────────────┬────────────────────────────┘
                             │ Pure Bitstream
                             ▼
 ┌────────────────────────────────────────────────────────┐
 │          Hardware External USB DAC (OTG)               │
 │   (XMOS / ESS Sabre / AKM / Cirrus Logic / Savitech)   │
 │   - DAC Internal Crystal Oscillator Governs Clock      │
 │   - 100% Bit-Perfect 1:1 Audio Reproduction            │
 └────────────────────────────────────────────────────────┘
```

---

## Directory Structure

```
android-usb-audio-driver/
├── driver/                                       # Core Driver Android Library (:driver)
│   ├── build.gradle.kts                          # com.android.library & NDK configuration
│   └── src/main/
│       ├── AndroidManifest.xml                   # USB host feature & permissions
│       ├── java/com/audiophile/bitperfect/
│       │   ├── usb/                              # USB Host management & UAC models
│       │   │   ├── UsbAudioDriver.kt             # Driver lifecycle & JNI bridge
│       │   │   ├── UsbDacDevice.kt               # Attached DAC descriptor representation
│       │   │   ├── DacCapabilities.kt            # Parsed sample rates & subslots
│       │   │   └── UsbDeviceReceiver.kt          # USB hotplug broadcast receiver
│       │   └── player/                           # Core playback engine & service
│       │       ├── BitPerfectPlayer.kt           # Bit-perfect state machine & buffer feeder
│       │       ├── BitPerfectService.kt          # Foreground playback service
│       │       ├── FlacMetadata.kt               # Stream metadata models
│       │       ├── PlaybackState.kt              # Reactive playback state
│       │       └── CallAudioHandler.kt           # Telephony pause/resume handler
│       └── cpp/                                  # Native high-performance C audio engine
│           ├── CMakeLists.txt                    # NDK CMake build configuration
│           ├── uac_defs.h                        # UAC1 & UAC2 USB descriptor definitions
│           ├── uac_parser.c / .h                 # Robust multi-interface descriptor parser
│           ├── uac_control.c / .h                # Hardware clock entity & volume programming
│           ├── uac_streamer.c / .h               # Real-time isochronous URB streamer
│           ├── flac_engine.c / .h                # Bit-exact FLAC decoding & bit-packing
│           ├── wav_engine.c / .h                 # Bit-exact WAV decoding
│           ├── dsd_engine.c / .h                 # DSD64/128/256 and DoP streamer
│           ├── audio_ring_buffer.c / .h          # Lock-free atomic audio ring buffer
│           ├── crossfeed.c / .h                  # Meier headphone crossfeed DSP
│           ├── resampler.c / .h                  # High-precision bandlimited Sinc resampler
│           └── jni_bridge.c                      # JNI bridge between Kotlin & C engine
├── demo/                                         # Test & Verification Application (:demo)
│   ├── build.gradle.kts                          # com.android.application (consumes :driver)
│   └── src/main/
│       ├── AndroidManifest.xml                   # Launcher activity & USB intent filters
│       ├── java/com/audiophile/bitperfect/ui/    # MainActivity and UI controllers
│       └── res/                                  # Layouts, themes, colors, and drawables
├── test/                                         # Host-Side Automated Verification Suite
│   ├── CMakeLists.txt                            # CMake configuration for host PC testing
│   └── test_flac_uac.c                           # Native test suite (parser, streamer, packing)
├── build.gradle.kts                              # Root project configuration
├── settings.gradle.kts                           # Module declarations (:driver, :demo)
└── gradle.properties
```

---

## Verification & Host-Side Automated Tests

A dedicated native C test suite is included in `test/` that verifies:
1. **UAC 2.0 Descriptor Parsing**: Tested against high-resolution 192 kHz / 24-bit DAC descriptors.
2. **UAC 1.0 Descriptor Parsing**: Tested against discrete sample rate (44.1k / 48k) descriptors.
3. **Microframe Packet Sizing Fidelity**: Verifies that over 8,000 microframes, exactly 44,100, 48,000, 88,200, 96,000, 176,400, 192,000, 352,800, and 384,000 samples are generated with **0 sample error**.
4. **FLAC Engine Lifecycle & Bit-Packing**: Verifies initialization and configuration.

### Running the Native Test Suite:
```bash
cd test
cmake -B build -G "Ninja"
cmake --build build
./build/test_flac_uac.exe
```

---

## Building the Android Application

1. Open the `android player` project folder in **Android Studio** (Hedgehog or newer recommended).
2. Ensure the **Android SDK** (API 34) and **Android NDK** (version 25.0+ or 26.0+) are installed via SDK Manager.
3. Connect an Android device with USB Debugging enabled.
4. Build and run:
   ```bash
   ./gradlew assembleDebug
   ```

---

## How to Test Bit-Perfect Playback on Hardware

1. Plug a USB DAC (e.g. FiiO KA3/KA5, Moondrop Dawn Pro, iFi Hip-DAC, Apple USB-C Dongle, etc.) into your Android phone using a USB OTG adapter.
2. The app will detect the DAC and request USB permission: tap **Allow**.
3. Tap **Select FLAC File** and choose a high-resolution FLAC audio file (e.g. 96 kHz / 24-bit or 192 kHz / 24-bit).
4. Tap **Play**:
   - The green **BIT-PERFECT LOCKED** indicator illuminates.
   - The external DAC's sample rate LED indicator will change color to reflect the exact native sample rate of the FLAC track (e.g., Yellow for 44.1/48k, Green for 96k, Blue/Magenta for 192k+).
   - AudioFlinger and Android OS volume scaling are completely bypassed!
