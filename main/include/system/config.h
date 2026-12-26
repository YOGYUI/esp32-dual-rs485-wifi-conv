#pragma once

#include <cstdint>

#include "definition.h"
#include "esp_err.h"

enum class Parity : uint8_t { None = 0, Even = 1, Odd = 2 };
// Half: do not transmit while the bus is receiving.
// Full: same as None. DE and /RE are tied together, the board can not do both at once.
enum class FlowControl : uint8_t { None = 0, Half = 1, Full = 2 };
// Modbus: Modbus TCP server for the Modbus RTU devices on the bus
enum class Protocol : uint8_t { None = 0, Modbus = 1 };

// When another TCP client connects than allowed. Replace: disconnect the oldest one.
enum class WhenFull : uint8_t { Reject = 0, Replace = 1 };

constexpr int TCP_CLIENTS_MAX = 8;
constexpr uint32_t BUFFER_SIZE_MIN = 16;
constexpr uint32_t BUFFER_SIZE_MAX = 2048;
constexpr uint32_t GAP_TIME_MAX_MS = 1000;

struct ChannelConfig {
    uint32_t baudrate;
    uint8_t data_bits;  // 7, 8
    Parity parity;
    uint8_t stop_bits;  // 1, 2
    uint16_t tcp_port;
    uint8_t max_clients;  // 1 to TCP_CLIENTS_MAX
    WhenFull when_full;
    uint16_t buffer_size;  // received data is passed on at the latest when this many bytes are collected
    uint16_t gap_time;     // idle time in ms that ends a frame, 0: about 4 characters
    FlowControl flow_control;
    Protocol protocol;
};

struct AppConfig {
    char sta_ssid[33];  // empty: not provisioned
    char sta_password[65];
    char ap_password[64];  // SoftAP, empty: open
    char ntp_server[64];   // empty: off
    int16_t utc_offset;    // minutes, only for display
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
// Erase all stored settings, including the administrator account
esp_err_t reset();

}  // namespace config
