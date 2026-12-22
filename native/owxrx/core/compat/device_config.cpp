#include "../openwxdeck/config/device_config.h"

namespace DeviceConfig {

namespace {
Config config;
}

const Config& get() { return config; }
Config& edit() { return config; }

}  // namespace DeviceConfig
