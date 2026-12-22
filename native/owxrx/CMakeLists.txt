# owxrx - OpenWXDroid's receiver core as a Linux process for OpenWXSDR.
#
#   cmake -S native/owxrx -B native/owxrx/build -DCMAKE_BUILD_TYPE=Release
#   cmake --build native/owxrx/build -j4
#
# Needs librtlsdr-dev (apt install librtlsdr-dev cmake g++ pkg-config).
#
# Windows 64-bit (owxrx.exe, branch windows): see windows/README-build.md.
# Built with MinGW-w64 (cross from Linux or MSYS2 UCRT64) against
# librtlsdr / libairspy / libusb-1.0 DLLs, e.g.
#   PKG_CONFIG_LIBDIR=<win64>/lib/pkgconfig cmake -S native/owxrx -B build-win \
#       -DCMAKE_TOOLCHAIN_FILE=windows/mingw-w64.cmake -DOWX_WIN_PREFIX=<win64>
# libstdc++/libgcc are linked statically; owxrx.exe needs librtlsdr.dll,
# libusb-1.0.dll, libairspy.dll and libwinpthread-1.dll next to it.
# With libairspy-dev installed owxrx also drives an Airspy / Airspy Mini
# (--airspy); -DOWX_AIRSPY=OFF builds without it.
#
# core/ is OpenWXDroid's core/dsp/src/main/cpp (engine, receiver, openwxdeck,
# compat; the decoders unchanged). Changed here, worth taking back to Droid:
#   engine/engine.*      channels processed on a thread pool (setThreads)
#   engine/frame_sync.*  sync search every 1/8 bit, one gather per test
#   engine/fir.cpp       reversed taps, vectorisable inner loop
#   engine/channel.cpp   first decimation stage 8 taps/step (was 16)
#   receiver/receiver.*  Settings.blocked (blacklist), Settings.threads
# Tests (no dongle needed): -DOWX_TESTS=ON, then run build/owx_engine_test
# build/owx_receiver_test, build/owx_dfm_test and build/owx_imet_test.
#
# 2.0.17.008: the receiver is a library (src/owx_session.cpp, C API in
# include/owx_api.h). owxrx is a thin main() around it; libowxcore.so
# (OWX_LIBRARY, default on except Windows) is the same receiver for
# in-process use: Python (decoding.owxrx_mode: library) and Android.
# Android builds this file from its Gradle project with OWX_USB_ADOPT
# (librtlsdr on an app file descriptor) and OWX_HAVE_AIRSPY_FD.

cmake_minimum_required(VERSION 3.16)
project(owxrx C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
# The core also goes into the shared libowxcore.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(OWX_TESTS "Build the synthetic-signal tests and the .cu8 replay tool" OFF)
if(WIN32)
    option(OWX_LIBRARY "Also build the receiver as a shared library (owxcore)" OFF)
else()
    option(OWX_LIBRARY "Also build the receiver as a shared library (libowxcore.so)" ON)
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/sources.cmake)

if(WIN32 AND MINGW)
    # owxrx.exe and the tests: no libstdc++-6.dll / libgcc_s_seh-1.dll to ship.
    add_link_options(-static-libgcc -static-libstdc++)
endif()

add_library(owx_decoders STATIC ${OWX_DECODER_SOURCES})
target_include_directories(owx_decoders PUBLIC ${OWX_CORE}/compat)
target_compile_options(owx_decoders PRIVATE ${OWX_DECODER_FLAGS})

add_library(owx_core STATIC ${OWX_ENGINE_SOURCES})
target_link_libraries(owx_core PUBLIC owx_decoders)
# The DSP loops vectorise only with reassociation; complex multiplies skip
# the NaN/Inf recovery path. Finite-math stays on (the decoders test NaN).
target_compile_options(owx_core PRIVATE -O3 -Wall -Wextra
    -fcx-limited-range -fno-math-errno -fassociative-math -fno-signed-zeros -fno-trapping-math)

find_package(Threads REQUIRED)
find_package(PkgConfig)
if(PkgConfig_FOUND)
    pkg_check_modules(RTLSDR librtlsdr)
endif()
if(NOT RTLSDR_FOUND)
    find_path(RTLSDR_INCLUDE_DIRS rtl-sdr.h)
    find_library(RTLSDR_LIBRARIES rtlsdr)
    if(NOT RTLSDR_INCLUDE_DIRS OR NOT RTLSDR_LIBRARIES)
        message(FATAL_ERROR "librtlsdr not found: apt install librtlsdr-dev")
    endif()
endif()

option(OWX_AIRSPY "Airspy support when libairspy is installed" ON)
if(OWX_AIRSPY)
    if(PkgConfig_FOUND)
        pkg_check_modules(AIRSPY libairspy)
    endif()
    if(NOT AIRSPY_FOUND)
        find_path(AIRSPY_INC libairspy/airspy.h)
        find_library(AIRSPY_LIBRARIES airspy)
        if(AIRSPY_INC AND AIRSPY_LIBRARIES)
            set(AIRSPY_FOUND TRUE)
            set(AIRSPY_INCLUDE_DIRS ${AIRSPY_INC})
        endif()
    endif()
endif()

# SDR libraries for the session code, as one interface target.
add_library(owx_sdr INTERFACE)
target_include_directories(owx_sdr INTERFACE ${RTLSDR_INCLUDE_DIRS})
target_link_directories(owx_sdr INTERFACE ${RTLSDR_LIBRARY_DIRS})
if(RTLSDR_LINK_LIBRARIES)
    target_link_libraries(owx_sdr INTERFACE ${RTLSDR_LINK_LIBRARIES} Threads::Threads)
else()
    target_link_libraries(owx_sdr INTERFACE ${RTLSDR_LIBRARIES} Threads::Threads)
endif()
if(AIRSPY_FOUND)
    # pkg-config gives .../include/libairspy; the source includes <libairspy/airspy.h>.
    set(AIRSPY_PARENT_INCLUDES "")
    foreach(d ${AIRSPY_INCLUDE_DIRS})
        get_filename_component(p ${d} DIRECTORY)
        list(APPEND AIRSPY_PARENT_INCLUDES ${d} ${p})
    endforeach()
    target_include_directories(owx_sdr INTERFACE ${AIRSPY_PARENT_INCLUDES})
    target_link_directories(owx_sdr INTERFACE ${AIRSPY_LIBRARY_DIRS})
    if(AIRSPY_LINK_LIBRARIES)
        target_link_libraries(owx_sdr INTERFACE ${AIRSPY_LINK_LIBRARIES})
    else()
        target_link_libraries(owx_sdr INTERFACE ${AIRSPY_LIBRARIES})
    endif()
    target_compile_definitions(owx_sdr INTERFACE OWX_HAVE_AIRSPY)
    message(STATUS "owxrx: Airspy support on")
else()
    message(STATUS "owxrx: Airspy support off (libairspy-dev not found)")
endif()

# The receiver session (everything owxrx does), static for the executable.
add_library(owx_session STATIC ${OWX_SESSION_SOURCES})
target_include_directories(owx_session PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(owx_session PUBLIC owx_core owx_sdr)
target_compile_options(owx_session PRIVATE -O2 -Wall -Wextra)

add_executable(owxrx src/main.cpp)
target_link_libraries(owxrx owx_session)
target_compile_options(owxrx PRIVATE -O2 -Wall -Wextra)

if(OWX_LIBRARY)
    add_library(owxcore SHARED ${OWX_SESSION_SOURCES})
    target_include_directories(owxcore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(owxcore PRIVATE owx_core owx_sdr)
    target_compile_definitions(owxcore PRIVATE OWX_API_BUILD_DLL)
    target_compile_options(owxcore PRIVATE -O2 -Wall -Wextra)
    # Only the owx_* C API is exported.
    set_target_properties(owxcore PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
    if(NOT WIN32 AND NOT APPLE)
        target_link_options(owxcore PRIVATE -Wl,--exclude-libs,ALL)
    endif()
endif()

if(OWX_TESTS)
    add_executable(owx_engine_test tests/test_engine.cpp)
    target_link_libraries(owx_engine_test owx_core)
    add_executable(owx_receiver_test tests/test_receiver.cpp)
    target_link_libraries(owx_receiver_test owx_core)
    add_executable(owx_dfm_test tests/test_dfm.cpp)
    target_link_libraries(owx_dfm_test owx_core)
    add_executable(owx_imet_test tests/test_imet.cpp)
    target_link_libraries(owx_imet_test owx_core)
    add_executable(owx_rs41_test tests/test_rs41.cpp)
    target_link_libraries(owx_rs41_test owx_core)
    add_executable(owx_rs92_test tests/test_rs92.cpp)
    target_link_libraries(owx_rs92_test owx_core)
    add_executable(owx_replay tests/replay.cpp)
    target_link_libraries(owx_replay owx_core)
    add_executable(owx_api_test tests/test_api.cpp)
    target_link_libraries(owx_api_test owx_session)
endif()
