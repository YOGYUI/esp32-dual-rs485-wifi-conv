#pragma once

#include <cstdint>

#include "definition.h"
#include "esp_err.h"

enum class Parity : uint8_t { None = 0, Even = 1, Odd = 2 };

struct ChannelConfig {
    uint32_t baudrate;
    uint8_t data_bits;  // 7, 8
    Parity parity;
    uint8_t stop_bits;  // 1, 2
    uint16_t tcp_port;
};

struct AppConfig {
    char sta_ssid[33];  // empty: not provisioned
    char sta_password[65];
    ChannelConfig channel[RS485_CHANNEL_COUNT];
};

namespace config {

// Initialize NVS
esp_err_t init();
AppConfig defaults();
bool is_valid(const AppConfig &cfg);
// Stored settings, or the defaults when nothing valid is stored
AppConfig load();
// Takes effect after restart
esp_err_t save(const AppConfig &cfg);
// Erase all stored settings
esp_err_t reset();

}  // namespace config
