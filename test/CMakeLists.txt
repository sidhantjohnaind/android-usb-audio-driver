cmake_minimum_required(VERSION 3.20)
project(test_bitperfect C)

set(CMAKE_C_STANDARD 11)

find_package(Threads REQUIRED)

include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/../driver/src/main/cpp
)

add_executable(test_flac_uac
    test_flac_uac.c
    ../driver/src/main/cpp/uac_parser.c
    ../driver/src/main/cpp/uac_control.c
    ../driver/src/main/cpp/uac_streamer.c
    ../driver/src/main/cpp/flac_engine.c
    ../driver/src/main/cpp/wav_engine.c
    ../driver/src/main/cpp/aiff_engine.c
    ../driver/src/main/cpp/dsd_engine.c
    ../driver/src/main/cpp/resampler.c
    ../driver/src/main/cpp/crossfeed.c
    ../driver/src/main/cpp/equalizer.c
    ../driver/src/main/cpp/convolver.c
)

target_compile_definitions(test_flac_uac PRIVATE _FILE_OFFSET_BITS=64)
target_link_libraries(test_flac_uac PRIVATE Threads::Threads m)

enable_testing()
add_test(NAME test_flac_uac COMMAND test_flac_uac)
