# Source lists of the receiver, shared by native/owxrx/CMakeLists.txt (Linux,
# Windows) and android/app/src/main/cpp/CMakeLists.txt (Android). Paths are
# absolute so either can include this file.

set(OWX_ROOT ${CMAKE_CURRENT_LIST_DIR})
set(OWX_CORE ${OWX_ROOT}/core)

set(OWX_ENGINE_SOURCES
    ${OWX_CORE}/engine/profiles.cpp
    ${OWX_CORE}/engine/fir.cpp
    ${OWX_CORE}/engine/frame_sync.cpp
    ${OWX_CORE}/engine/afsk_sync.cpp
    ${OWX_CORE}/engine/channel.cpp
    ${OWX_CORE}/engine/engine.cpp
    ${OWX_CORE}/receiver/spectrum.cpp
    ${OWX_CORE}/receiver/receiver.cpp
    ${OWX_CORE}/receiver/iq_recorder.cpp
)

# OpenWXDeck's decoders, kept identical to the firmware, plus the Arduino
# stand-ins they compile against. The firmware assumes a signed char (ESP32).
set(OWX_DECODER_SOURCES
    ${OWX_CORE}/openwxdeck/decoders/decoder_manager.cpp
    ${OWX_CORE}/openwxdeck/decoders/sonde_decoder.cpp
    ${OWX_CORE}/openwxdeck/decoders/rs41go_decoder.cpp
    ${OWX_CORE}/openwxdeck/decoders/rs41go_rs.cpp
    ${OWX_CORE}/openwxdeck/decoders/rs92_decoder.cpp
    ${OWX_CORE}/openwxdeck/decoders/rs92_frame.cpp
    ${OWX_CORE}/openwxdeck/decoders/rs92_nav.cpp
    ${OWX_CORE}/openwxdeck/decoders/dfm_decoder.cpp
    ${OWX_CORE}/openwxdeck/decoders/m10m20_decoder.cpp
    ${OWX_CORE}/openwxdeck/decoders/imet4_decoder.cpp
    ${OWX_CORE}/compat/arduino_compat.cpp
    ${OWX_CORE}/compat/device_config.cpp
)
set(OWX_DECODER_FLAGS -fsigned-char -w -O2)

# The receiver session + C API (libowxcore / owxrx).
set(OWX_SESSION_SOURCES ${OWX_ROOT}/src/owx_session.cpp)
