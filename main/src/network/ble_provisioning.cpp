/**
 * @file ble_provisioning.cpp
 * @brief 블루투스 설정의 구현
 *
 * 진행 순서
 * 1. 앱이 접속해 코드(CONFIG_APP_BLE_POP)로 암호화된 연결을 만듦 (prov-session)
 * 2. 주변 Wi-Fi를 검색해 목록을 보여 줌 (prov-scan)
 * 3. 공유기 이름과 비밀번호를 보내고 연결을 지시함 (prov-config: set_router, apply_router)
 * 4. 앱이 결과를 반복해서 물어봄 (get_status)
 * 5. 연결에 성공하면 supervisor_task가 설정을 저장하고 다시 시작함
 *
 * ESP-IDF의 프로비저닝 관리자는 Wi-Fi 모드와 저장소를 직접 다루어 우리 코드와 충돌하므로 사용하지 않습니다.
 * 아래의 엔드포인트는 그 관리자와 같은 것이라 같은 앱을 쓸 수 있습니다.
 */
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
#include "system/event_log.h"
#include "wifi_provisioning/wifi_config.h"
#include "wifi_provisioning/wifi_scan.h"

// 이름과 인자는 ESP-IDF의 wifi_provisioning 컴포넌트가 정한 것이며, 처리 함수는
// 블루투스 호스트 태스크에서 호출됨

static const char *TAG = "ble";

/** 앱이 접속하지 않으면 블루투스를 끄는 시간 */
static constexpr int64_t TIMEOUT_US = CONFIG_APP_BLE_TIMEOUT_MIN * 60 * 1000000LL;
/** 성공한 뒤 다시 시작하기까지의 시간. 앱이 결과를 읽을 수 있게 함 */
static constexpr uint32_t RESTART_DELAY_MS = 10000;

/** 블루투스 통신 객체. 꺼져 있으면 nullptr */
static protocomm_t *s_protocomm;
/** 앱이 접속해 있는지 */
static std::atomic<bool> s_client_connected{false};
// 블루투스 호스트 태스크에서만 사용
static wifi_prov_config_set_data_t s_router;
static std::vector<wifi::Network> s_networks;

/** 공유기 연결에 성공하면 저장할 설정 */
static AppConfig s_new_config;

/** 앱이 보낸 공유기 이름과 비밀번호를 확인하고 보관. 연결은 apply_router()에서 시작 */
static esp_err_t set_router(const wifi_prov_config_set_data_t *data, wifi_prov_ctx_t **) {
    const size_t password_len = strnlen(data->password, sizeof(data->password));
    if (data->ssid[0] == '\0' || (password_len > 0 && password_len < 8) || password_len > 63) return ESP_ERR_INVALID_ARG;
    s_router = *data;
    return ESP_OK;
}

/**
 * @brief 보관한 공유기로 연결을 시작
 *
 * 아직 저장하지 않습니다. 비밀번호가 틀렸을 때 잘못된 설정이 남지 않게 하기 위해서입니다.
 */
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

/** 연결 진행 상태를 앱이 이해하는 값으로 바꿔 알려 줌 */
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

/** 주변 Wi-Fi 검색. 앱이 완료를 기다리는 방식(blocking)이면 끝날 때까지 돌아가지 않음 */
static esp_err_t start_scan(bool blocking, bool, uint8_t, uint32_t, wifi_prov_scan_ctx_t **) {
    wifi::start_scan();
    // 앱은 이 뒤에 바로 결과를 읽음. 기다리는 동안의 접속은 블루투스 컨트롤러가 유지함
    while (blocking && wifi::scan_result(s_networks)) vTaskDelay(pdMS_TO_TICKS(100));
    return ESP_OK;
}

/** 검색이 끝났는지와 찾은 개수를 알려 줌 */
static esp_err_t get_scan_status(bool *finished, uint16_t *count, wifi_prov_scan_ctx_t **) {
    // 이어서 요청하는 항목 번호는 이 복사본을 기준으로 함
    *finished = !wifi::scan_result(s_networks);
    *count = s_networks.size();
    return ESP_OK;
}

/** 검색 결과의 index번째 항목을 알려 줌 */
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

/** 앱의 접속과 해제를 기록 */
static void on_ble_event(void *, esp_event_base_t, int32_t id, void *) {
    s_client_connected = id == PROTOCOMM_TRANSPORT_BLE_CONNECTED;
    ESP_LOGI(TAG, "app %s, free heap %lu bytes (minimum %lu)", s_client_connected ? "connected" : "disconnected",
             (unsigned long)esp_get_free_heap_size(), (unsigned long)esp_get_minimum_free_heap_size());
}

/** 블루투스를 끄고 메모리를 돌려줌. 블루투스가 없으면 Wi-Fi 절전도 필요 없으므로 꺼서 지연을 줄임 */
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

/**
 * @brief 결과를 저장하고, 사용하지 않으면 블루투스를 끄는 태스크
 *
 * 0.2초마다 확인합니다. 앱이 접속해 있거나 연결을 시도하는 동안에는 끄는 시간을 계속 미룹니다.
 */
static void supervisor_task(void *) {
    int64_t deadline = esp_timer_get_time() + TIMEOUT_US;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(200));
        const wifi::Attempt attempt = wifi::attempt();
        if (attempt == wifi::Attempt::Connected) {
            const esp_err_t err = config::save(s_new_config);
            ESP_LOGI(TAG, "router saved (%s), restarting", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(RESTART_DELAY_MS));
            event_log::add(Event::Restart, (uint16_t)RestartCause::Provisioned);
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

/**
 * @brief 블루투스 서비스와 엔드포인트를 등록
 *
 * 서비스 UUID와 엔드포인트의 이름, 번호는 앱과 약속된 값이므로 바꾸면 안 됩니다.
 * @param name 앱에 표시될 이름
 */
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
    // SoftAP와 같은 이름. 앱은 처음에 PROV_로 시작하는 이름만 보여 주므로
    // 앱 설정에서 접두사를 바꿔야 목록에 나타남
    const char *name = wifi::device_name();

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
