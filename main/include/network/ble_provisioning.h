#pragma once

#include "esp_err.h"

namespace ble_provisioning {

// Set the router with the "ESP BLE Provisioning" app (Android, iOS).
// Restarts after success, turns Bluetooth off when unused.
// Call after wifi::begin, only while no router is configured.
esp_err_t begin();

}  // namespace ble_provisioning
