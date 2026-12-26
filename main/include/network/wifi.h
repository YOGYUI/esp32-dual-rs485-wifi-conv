#pragma once

#include <cstdint>
#include <vector>

#include "esp_err.h"
#include "system/config.h"

namespace wifi {

// Connect to the router. The SoftAP is started when no router is
// configured, or while the router can not be reached.
esp_err_t begin(const AppConfig &cfg);

// SoftAP SSID, unique per board
const char *device_name();
// device_name() in lower case, the board is reachable as <host_name>.local
const char *host_name();

struct Status {
    bool connected;   // has an IP address from the router
    char ssid[33];    // router
    int rssi;
    uint8_t channel;
    bool ap_active;
    // Of the router connection, or of the SoftAP while there is none
    char ip[16];
    char netmask[16];
    char gateway[16];
    char dns[16];
};
Status status();
// Disconnect from the router and connect again. The addresses are requested again.
void reconnect();

struct Network {
    char ssid[33];
    int rssi;
    bool secure;
    uint8_t bssid[6];
    uint8_t channel;
    uint8_t auth;  // wifi_auth_mode_t
};
// Scan in the background, takes about 10 seconds. Does nothing if already running.
void start_scan();
// Networks found so far, strongest first. Returns true while scanning.
bool scan_result(std::vector<Network> &networks);

enum class Attempt { None, Connecting, Connected, AuthError, NotFound };
// Try a router without storing it, while no router is configured
esp_err_t try_router(const char *ssid, const char *password);
Attempt attempt();

}  // namespace wifi
