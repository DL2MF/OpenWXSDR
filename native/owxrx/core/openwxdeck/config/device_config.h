#pragma once

// OpenWXDroid's stand-in for OpenWXDeck's config/device_config.h, the one
// file under openwxdeck/ that is not a copy. The firmware reads its station
// settings from /config.yaml; of those the decoders use one, the altitude the
// RS92 solver assumes for a 2D fix. The app sets it through the JNI bridge.

#include <stdint.h>

namespace DeviceConfig {

struct Decoders {
    // Metres; OpenWXDeck's default.
    uint16_t rs92Alt2d = 480;
};

struct Config {
    Decoders decoders;
};

const Config& get();
Config& edit();

}  // namespace DeviceConfig
