
cmake_minimum_required(VERSION 3.21)
include($ENV{XMOS_CMAKE_PATH}/xcommon.cmake)
project(lib_voice_tests_agc)
add_subdirectory(test_process_frame)
add_subdirectory(test_bin_agc)

