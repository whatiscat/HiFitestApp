cmake_minimum_required(VERSION 3.22.1)

project(hifitest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# libusb 1.0.27 — prebuilt static lib for arm64-v8a (from couchfi-player).
add_library(libusb STATIC IMPORTED)
set_target_properties(libusb PROPERTIES
    IMPORTED_LOCATION ${CMAKE_CURRENT_SOURCE_DIR}/libs/${ANDROID_ABI}/libusb-1.0.a)

add_library(
    hifitest
    SHARED
    usb/usb_audio.cpp
    usb/usb_audio.h
    usb_jni_bridge.cpp
    wav_loader.cpp
    wav_loader.h
)

target_include_directories(hifitest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/usb
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

find_library(log-lib log)

target_link_libraries(
    hifitest
    libusb
    android
    ${log-lib}
)

# NewStringUTF is deprecated in newer NDKs but is fine here; keep the log clean.
target_compile_options(hifitest PRIVATE -Wno-deprecated-declarations)
