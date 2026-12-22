# libowxcore for Android: the same receiver sources as owxrx on Linux and
# Windows (native/owxrx/sources.cmake), with libusb, librtlsdr and libairspy
# built from source per ABI, opened from the file descriptor the app gets
# from UsbManager (no root, no /dev/bus/usb).
#
# The USB part follows OpenWXDroid's core/dsp build (usb_adopt.c copied to
# native/owxrx/src/android); OpenWXDroid itself is not used.

cmake_minimum_required(VERSION 3.22.1)
project(owxcore_android C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT OWX_ROOT_DIR)
    get_filename_component(OWX_ROOT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../.. ABSOLUTE)
endif()
set(OWXRX ${OWX_ROOT_DIR}/native/owxrx)
include(${OWXRX}/sources.cmake)

include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

# Third-party sources, downloaded when CMake first configures (as OpenWXDroid
# does). Offline: -DFETCHCONTENT_SOURCE_DIR_LIBUSB=... etc.
FetchContent_Declare(libusb
    URL https://github.com/libusb/libusb/releases/download/v1.0.27/libusb-1.0.27.tar.bz2
    URL_HASH SHA256=ffaa41d741a8a3bee244ac8e54a72ea05bf2879663c098c82fc5757853441575
    SOURCE_SUBDIR owx-unpack-only
)
# RTL-SDR Blog fork: osmocom librtlsdr plus the V4 (R828D) support.
FetchContent_Declare(rtlsdr
    URL https://github.com/rtlsdrblog/rtl-sdr-blog/archive/refs/tags/v1.3.6.tar.gz
    SOURCE_SUBDIR owx-unpack-only
)
# libairspy master: airspy_open_fd() came after v1.0.10.
FetchContent_Declare(airspy
    URL https://github.com/airspy/airspyone_host/archive/fc61ab6be57ed61f0e2bdd9c6dfae74cacef57d0.tar.gz
    URL_HASH SHA256=5318d8c9dfb1e84b424b6f33d027dc8501ee18db83e5e7519207ecda130d5afd
    SOURCE_SUBDIR owx-unpack-only
)
FetchContent_MakeAvailable(libusb rtlsdr airspy)

# --- libusb, as its android/jni/libusb.mk builds it ----------------------------
add_library(owx_libusb STATIC
    ${libusb_SOURCE_DIR}/libusb/core.c
    ${libusb_SOURCE_DIR}/libusb/descriptor.c
    ${libusb_SOURCE_DIR}/libusb/hotplug.c
    ${libusb_SOURCE_DIR}/libusb/io.c
    ${libusb_SOURCE_DIR}/libusb/sync.c
    ${libusb_SOURCE_DIR}/libusb/strerror.c
    ${libusb_SOURCE_DIR}/libusb/os/linux_usbfs.c
    ${libusb_SOURCE_DIR}/libusb/os/events_posix.c
    ${libusb_SOURCE_DIR}/libusb/os/threads_posix.c
    ${libusb_SOURCE_DIR}/libusb/os/linux_netlink.c
)
target_include_directories(owx_libusb
    PRIVATE ${libusb_SOURCE_DIR}/android ${libusb_SOURCE_DIR}/libusb/os
    PUBLIC ${libusb_SOURCE_DIR}/libusb
)
target_compile_options(owx_libusb PRIVATE -fvisibility=hidden -pthread -w)
target_link_libraries(owx_libusb PUBLIC log)

# --- librtlsdr on the app's descriptor (usb_adopt.c) ---------------------------
file(GLOB OWX_RTLSDR_TUNERS ${rtlsdr_SOURCE_DIR}/src/tuner_*.c)
add_library(owx_rtlsdr STATIC
    ${rtlsdr_SOURCE_DIR}/src/librtlsdr.c
    ${OWX_RTLSDR_TUNERS}
    ${OWXRX}/src/android/usb_adopt.c
)
target_include_directories(owx_rtlsdr PUBLIC ${rtlsdr_SOURCE_DIR}/include ${OWXRX}/src/android)
target_compile_definitions(owx_rtlsdr PUBLIC rtlsdr_STATIC)
target_compile_options(owx_rtlsdr PRIVATE -w)
set_source_files_properties(${rtlsdr_SOURCE_DIR}/src/librtlsdr.c PROPERTIES COMPILE_DEFINITIONS
    "libusb_init=owx_libusb_init;libusb_get_device_list=owx_libusb_get_device_list;libusb_open=owx_libusb_open;libusb_close=owx_libusb_close;fprintf=owx_rtl_fprintf")
target_link_libraries(owx_rtlsdr PUBLIC owx_libusb)

# --- libairspy (airspy_open_fd) ----------------------------------------------
add_library(owx_airspy STATIC
    ${airspy_SOURCE_DIR}/libairspy/src/airspy.c
    ${airspy_SOURCE_DIR}/libairspy/src/iqconverter_float.c
    ${airspy_SOURCE_DIR}/libairspy/src/iqconverter_int16.c
)
# owx_session.cpp includes <libairspy/airspy.h>: the parent of src/ is not
# named libairspy, so give it a folder that is.
set(OWX_AIRSPY_INC ${CMAKE_CURRENT_BINARY_DIR}/airspy-include)
file(MAKE_DIRECTORY ${OWX_AIRSPY_INC}/libairspy)
file(COPY ${airspy_SOURCE_DIR}/libairspy/src/airspy.h ${airspy_SOURCE_DIR}/libairspy/src/airspy_commands.h
     DESTINATION ${OWX_AIRSPY_INC}/libairspy)
target_include_directories(owx_airspy PUBLIC ${airspy_SOURCE_DIR}/libairspy/src ${OWX_AIRSPY_INC})
target_compile_options(owx_airspy PRIVATE -w -O3)
target_link_libraries(owx_airspy PUBLIC owx_libusb)

# --- the receiver (identical sources to owxrx) -----------------------------------
add_library(owx_decoders STATIC ${OWX_DECODER_SOURCES})
target_include_directories(owx_decoders PUBLIC ${OWX_CORE}/compat)
target_compile_options(owx_decoders PRIVATE ${OWX_DECODER_FLAGS})

add_library(owx_core STATIC ${OWX_ENGINE_SOURCES})
target_link_libraries(owx_core PUBLIC owx_decoders)
target_compile_options(owx_core PRIVATE -O3 -Wall -Wextra
    -fno-math-errno -fassociative-math -fno-signed-zeros -fno-trapping-math)
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag(-fcx-limited-range OWX_HAS_CX_LIMITED)
if(OWX_HAS_CX_LIMITED)
    target_compile_options(owx_core PRIVATE -fcx-limited-range)
endif()

add_library(owxcore SHARED ${OWX_SESSION_SOURCES})
target_include_directories(owxcore PRIVATE ${OWXRX}/include)
target_compile_definitions(owxcore PRIVATE OWX_USB_ADOPT OWX_HAVE_AIRSPY OWX_HAVE_AIRSPY_FD)
target_compile_options(owxcore PRIVATE -O2 -Wall -Wextra)
set_target_properties(owxcore PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_link_options(owxcore PRIVATE -Wl,--exclude-libs,ALL)
target_link_libraries(owxcore owx_core owx_rtlsdr owx_airspy log)
