#include "network/ble_provisioning.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network/wifi.h"
#include "protocomm.h"
#include "protocomm_ble.h"
#include "protocomm_security1.h"
#include "system/config.h"
#include "wifi_provisioning/wifi_config.h"
#include "wifi_provisioning/wifi_scan.h"

// The IDF provisioning manager is not used, because it takes over the Wi-Fi mode and
// storage. The endpoints below are the ones it provides, so the same apps work.

static const char *TAG = "ble";

static constexpr int64_t TIMEOUT_US = CONFIG_APP_BLE_TIMEOUT_MIN * 60 * 1000000LL;
// Time for the app to read the result
static constexpr uint32_t RESTART_DELAY_MS = 10000;

static protocomm_t *s_protocomm;
static std::atomic<bool> s_client_connected{false};
// Used by the Bluetooth host task only
static wifi_prov_config_set_data_t s_router;
static std::vector<wifi::Network> s_networks;

// Settings to store when the router accepts the connection
static AppConfig s_new_config;

static esp_err_t set_router(const wifi_prov_config_set_data_t *data, wifi_prov_ctx_t **) {
    const size_t password_len = strnlen(data->password, sizeof(data->password));
    if (data->ssid[0] == '\0' || (password_len > 0 && password_len < 8) || password_len > 63) return ESP_ERR_INVALID_ARG;
    s_router = *data;
    return ESP_OK;
}

static esp_err_t apply_router(wifi_prov_ctx_t **) {
    if (s_router.ssid[0] == '\0') return ESP_ERR_INVALID_STATE;
    const wifi::Attempt attempt = wifi::attempt();
    if (attempt == wifi::Attempt::Connecting || attempt == wifi::Attempt::Connected) return ESP_ERR_INVALID_STATE;

    AppConfig cfg = config::load();
    strlcpy(cfg.sta_ssid, s_router.ssid, sizeof(cfg.sta_ssid));
    strlcpy(cfg.sta_password, s_router.password, sizeof(cfg.sta_password));
    s_new_config = cfg;
    return wifi::try_router(cfg.sta_ssid, cfg.sta_password);
}

static esp_err_t get_status(wifi_prov_config_get_data_t *result, wifi_prov_ctx_t **) {
    *result = {};
    switch (wifi::attempt()) {
        case wifi::Attempt::None:
            result->wifi_state = WIFI_PROV_STA_DISCONNECTED;
            break;
        case wifi::Attempt::Connecting:
            result->wifi_state = WIFI_PROV_STA_CONNECTING;
            break;
        case wifi::Attempt::AuthError:
            result->wifi_state = WIFI_PROV_STA_DISCONNECTED;
            result->fail_reason = WIFI_PROV_STA_AUTH_ERROR;
            break;
        case wifi::Attempt::NotFound:
            result->wifi_state = WIFI_PROV_STA_DISCONNECTED;
            result->fail_reason = WIFI_PROV_STA_AP_NOT_FOUND;
            break;
        case wifi::Attempt::Connected: {
            result->wifi_state = WIFI_PROV_STA_CONNECTED;
            auto &info = result->conn_info;
            strlcpy(info.ip_addr, wifi::status().ip, sizeof(info.ip_addr));
            wifi_ap_record_t ap = {};
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                memcpy(info.bssid, ap.bssid, sizeof(info.bssid));
                strlcpy(info.ssid, (const char *)ap.ssid, sizeof(info.ssid));
                info.channel = ap.primary;
                info.auth_mode = ap.authmode;
            }
            break;
        }
    }
    return ESP_OK;
}

static esp_err_t start_scan(bool blocking, bool, uint8_t, uint32_t, wifi_prov_scan_ctx_t **) {
    wifi::start_scan();
    // Apps read the results right after this. The Bluetooth controller keeps the connection meanwhile.
    while (blocking && wifi::scan_result(s_networks)) vTaskDelay(pdMS_TO_TICKS(100));
    return ESP_OK;
}

static esp_err_t get_scan_status(bool *finished, uint16_t *count, wifi_prov_scan_ctx_t **) {
    // The entries requested next refer to this copy
    *finished = !wifi::scan_result(s_networks);
    *count = s_networks.size();
    return ESP_OK;
}

static esp_err_t get_scan_result(uint16_t index, wifi_prov_scan_result_t *result, wifi_prov_scan_ctx_t **) {
    if (index >= s_networks.size()) return ESP_ERR_INVALID_ARG;
    const wifi::Network &network = s_networks[index];
    *result = {};
    static_assert(sizeof(result->ssid) == sizeof(network.ssid));
    memcpy(result->ssid, network.ssid, sizeof(result->ssid));
    memcpy(result->bssid, network.bssid, sizeof(result->bssid));
    result->channel = network.channel;
    result->rssi = network.rssi;
    result->auth = network.auth;
    return ESP_OK;
}

static void on_ble_event(void *, esp_event_base_t, int32_t id, void *) {
    s_client_connected = id == PROTOCOMM_TRANSPORT_BLE_CONNECTED;
    ESP_LOGI(TAG, "app %s, free heap %lu bytes (minimum %lu)", s_client_connected ? "connected" : "disconnected",
             (unsigned long)esp_get_free_heap_size(), (unsigned long)esp_get_minimum_free_heap_size());
}

static void stop() {
    if (protocomm_ble_stop(s_protocomm) != ESP_OK) {
        ESP_LOGE(TAG, "can not stop Bluetooth");
        return;
    }
    protocomm_delete(s_protocomm);
    s_protocomm = nullptr;
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "Bluetooth off, not used for %d minutes", CONFIG_APP_BLE_TIMEOUT_MIN);
}

static void supervisor_task(void *) {
    int64_t deadline = esp_timer_get_time() + TIMEOUT_US;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(200));
        const wifi::Attempt attempt = wifi::attempt();
        if (attempt == wifi::Attempt::Connected) {
            const esp_err_t err = config::save(s_new_config);
            ESP_LOGI(TAG, "router saved (%s), restarting", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(RESTART_DELAY_MS));
            esp_restart();
        }
        if (s_client_connected || attempt == wifi::Attempt::Connecting) {
            deadline = esp_timer_get_time() + TIMEOUT_US;
        } else if (esp_timer_get_time() > deadline) {
            stop();
            vTaskDelete(nullptr);
        }
    }
}

static esp_err_t start_service(const char *name) {
    static const protocomm_security1_params_t pop = {(const uint8_t *)CONFIG_APP_BLE_POP, sizeof(CONFIG_APP_BLE_POP) - 1};
    static wifi_prov_config_handlers_t config_handlers = {get_status, set_router, apply_router, nullptr};
    static wifi_prov_scan_handlers_t scan_handlers = {start_scan, get_scan_status, get_scan_result, nullptr};
    static protocomm_ble_name_uuid_t endpoints[] = {
        {"prov-scan", 0xFF50},
        {"prov-session", 0xFF51},
        {"prov-config", 0xFF52},
        {"proto-ver", 0xFF53},
    };

    protocomm_ble_config_t cfg = {};
    strlcpy(cfg.device_name, name, sizeof(cfg.device_name));
    static const uint8_t SERVICE_UUID[16] = {0x07, 0xed, 0x9b, 0x2d, 0x0f, 0x06, 0x7c, 0x87,
                                             0x9b, 0x43, 0x43, 0x6b, 0x4d, 0x24, 0x75, 0x17};
    memcpy(cfg.service_uuid, SERVICE_UUID, sizeof(cfg.service_uuid));
    cfg.nu_lookup = endpoints;
    cfg.nu_lookup_count = sizeof(endpoints) / sizeof(endpoints[0]);
    ESP_RETURN_ON_ERROR(protocomm_ble_start(s_protocomm, &cfg), TAG, "start");

    ESP_RETURN_ON_ERROR(protocomm_set_security(s_protocomm, "prov-session", &protocomm_security1, &pop), TAG, "security");
    int sec_version = 0;
    uint8_t sec_patch_version = 0;
    protocomm_get_sec_version(s_protocomm, &sec_version, &sec_patch_version);
    char version[128];
    snprintf(version, sizeof(version),
             "{\"prov\":{\"ver\":\"v1.1\",\"sec_ver\":%d,\"sec_patch_ver\":%u,\"cap\":[\"wifi_scan\"]}}", sec_version,
             sec_patch_version);
    ESP_RETURN_ON_ERROR(protocomm_set_version(s_protocomm, "proto-ver", version), TAG, "version");
    ESP_RETURN_ON_ERROR(protocomm_add_endpoint(s_protocomm, "prov-config", wifi_prov_config_data_handler, &config_handlers),
                        TAG, "config");
    return protocomm_add_endpoint(s_protocomm, "prov-scan", wifi_prov_scan_handler, &scan_handlers);
}

namespace ble_provisioning {

esp_err_t begin() {
    // The app lists names that start with PROV_
    char name[24];
    const char *device = wifi::device_name();
    const size_t len = strlen(device);
    snprintf(name, sizeof(name), "PROV_RS485_%.6s", device + (len > 6 ? len - 6 : 0));

    ESP_RETURN_ON_ERROR(esp_event_handler_register(PROTOCOMM_TRANSPORT_BLE_EVENT, ESP_EVENT_ANY_ID, on_ble_event, nullptr),
                        TAG, "event");
    s_protocomm = protocomm_new();
    if (!s_protocomm) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_ERROR(start_service(name), TAG, "service");
    if (xTaskCreate(supervisor_task, "ble_prov", 4096, nullptr, 3, nullptr) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "provisioning as %s", name);
    return ESP_OK;
}

}  // namespace ble_provisioning
