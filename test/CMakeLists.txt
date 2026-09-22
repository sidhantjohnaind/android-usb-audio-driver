cmake_minimum_required(VERSION 3.20)
project(test_bitperfect C)

set(CMAKE_C_STANDARD 11)

include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/../driver/src/main/cpp
)

add_executable(test_flac_uac
    test_flac_uac.c
    ../driver/src/main/cpp/uac_parser.c
    ../driver/src/main/cpp/uac_control.c
    ../driver/src/main/cpp/uac_streamer.c
    ../driver/src/main/cpp/flac_engine.c
)
