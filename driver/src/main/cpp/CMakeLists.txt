cmake_minimum_required(VERSION 3.22.1)
project("usb_audio_driver")

set(CMAKE_C_STANDARD 11)

include_directories(${CMAKE_CURRENT_SOURCE_DIR})

add_library(usb_audio_driver SHARED
    uac_parser.c
    uac_control.c
    uac_streamer.c
    flac_engine.c
    wav_engine.c
    aiff_engine.c
    dsd_engine.c
    resampler.c
    crossfeed.c
    equalizer.c
    convolver.c
    audio_ring_buffer.c
    jni_bridge.c
)

target_compile_definitions(usb_audio_driver PRIVATE _FILE_OFFSET_BITS=64)

find_library(log-lib log)

# In Android Bionic, pthread and math are integrated directly into libc/libm
target_link_libraries(usb_audio_driver
    ${log-lib}
    m
)
