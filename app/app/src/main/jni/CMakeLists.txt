cmake_minimum_required(VERSION 3.18)
project(sailfish_anland_consumer C CXX)

set(LIBDISPLAY_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../third_party/anland)

option(ANLAND_TRACY "Build with Tracy profiling support" OFF)

add_library(anland_consumer SHARED
    native_consumer.c
    native_audio.c
    camera_service.c
    ${LIBDISPLAY_DIR}/libdisplay_consumer/display_consumer.c
    ${LIBDISPLAY_DIR}/common/socket_utils.c
)

target_include_directories(anland_consumer PRIVATE
    ${LIBDISPLAY_DIR}/libdisplay_consumer
    ${LIBDISPLAY_DIR}/common
    ${LIBDISPLAY_DIR}/libdisplay_producer
)

target_compile_options(anland_consumer PRIVATE -O3 -flto)
target_link_options(anland_consumer PRIVATE -flto -fuse-ld=lld)

target_link_libraries(anland_consumer
    android
    nativewindow
    log
    dl
    aaudio
    camera2ndk
    mediandk
)

add_executable(fdhelper
    fd_helper.c
    ${LIBDISPLAY_DIR}/common/socket_utils.c
)
target_include_directories(fdhelper PRIVATE ${LIBDISPLAY_DIR}/common)
set_target_properties(fdhelper PROPERTIES PREFIX "lib" OUTPUT_NAME "fdhelper" SUFFIX ".so")
target_link_libraries(fdhelper log)

add_executable(inputgrab
    input_grab.c
    ${LIBDISPLAY_DIR}/common/socket_utils.c
)
target_include_directories(inputgrab PRIVATE ${LIBDISPLAY_DIR}/common)
set_target_properties(inputgrab PROPERTIES PREFIX "lib" OUTPUT_NAME "inputgrab" SUFFIX ".so")
target_link_libraries(inputgrab log)

add_executable(settopapp settopapp.c)
set_target_properties(settopapp PROPERTIES PREFIX "lib" OUTPUT_NAME "settopapp" SUFFIX ".so")
target_compile_options(settopapp PRIVATE -Wall -Wextra -Werror)
target_link_libraries(settopapp log)
