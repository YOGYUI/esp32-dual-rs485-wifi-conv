#include "network/web_server.h"

#include <cstring>

#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network/settings_json.h"
#include "network/wifi.h"

static const char *TAG = "web";
static constexpr size_t MAX_BODY_SIZE = 1024;

extern const char INDEX_START[] asm("_binary_index_html_start");
extern const char INDEX_END[] asm("_binary_index_html_end");

static const TcpBridge *s_bridges;

// Takes ownership of json
static esp_err_t send_json(httpd_req_t *req, cJSON *json, const char *status = HTTPD_200) {
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!text) return httpd_resp_send_500(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, HTTPD_TYPE_JSON);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, text);
    cJSON_free(text);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *error) {
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "error", error);
    return send_json(req, json, status);
}

static esp_err_t get_index(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    return httpd_resp_send(req, INDEX_START, INDEX_END - INDEX_START);
}

static esp_err_t get_config(httpd_req_t *req) { return send_json(req, settings_json::to_json(config::load())); }

static esp_err_t get_status(httpd_req_t *req) {
    const wifi::Status st = wifi::status();
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "name", wifi::device_name());
    cJSON_AddStringToObject(json, "host", wifi::host_name());
    cJSON_AddStringToObject(json, "version", esp_app_get_description()->version);
    cJSON_AddNumberToObject(json, "uptime", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(json, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(json, "heap_min", esp_get_minimum_free_heap_size());
    cJSON_AddBoolToObject(json, "ap_active", st.ap_active);
    cJSON_AddBoolToObject(json, "connected", st.connected);
    if (st.connected) {
        cJSON_AddStringToObject(json, "ssid", st.ssid);
        cJSON_AddStringToObject(json, "ip", st.ip);
        cJSON_AddNumberToObject(json, "rssi", st.rssi);
    }
    cJSON *channels = cJSON_AddArrayToObject(json, "channels");
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "clients", s_bridges[i].client_count());
        cJSON_AddNumberToObject(item, "received", s_bridges[i].rs485_received());
        cJSON_AddNumberToObject(item, "sent", s_bridges[i].rs485_sent());
        cJSON_AddItemToArray(channels, item);
    }
    return send_json(req, json);
}

static esp_err_t post_scan(httpd_req_t *req) {
    wifi::start_scan();
    return send_json(req, cJSON_CreateObject());
}

static esp_err_t get_scan(httpd_req_t *req) {
    std::vector<wifi::Network> networks;
    cJSON *json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "running", wifi::scan_result(networks));
    cJSON *list = cJSON_AddArrayToObject(json, "networks");
    for (const auto &network : networks) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", network.ssid);
        cJSON_AddNumberToObject(item, "rssi", network.rssi);
        cJSON_AddBoolToObject(item, "secure", network.secure);
        cJSON_AddItemToArray(list, item);
    }
    return send_json(req, json);
}

static void restart_task(void *) {
    vTaskDelay(pdMS_TO_TICKS(1000));  // let the response reach the browser
    esp_restart();
}

static esp_err_t post_config(httpd_req_t *req) {
    // Browsers do not send this type from other sites without asking first (CSRF)
    char type[32] = "";
    httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type));
    if (strncmp(type, "application/json", 16) != 0) return send_error(req, "415 Unsupported Media Type", "type");
    if (req->content_len == 0 || req->content_len > MAX_BODY_SIZE) return send_error(req, HTTPD_400, "size");

    char body[MAX_BODY_SIZE];
    size_t received = 0;
    while (received < req->content_len) {
        const int len = httpd_req_recv(req, body + received, req->content_len - received);
        if (len <= 0) return ESP_FAIL;  // closes the connection
        received += len;
    }

    cJSON *json = cJSON_ParseWithLength(body, received);
    if (!json) return send_error(req, HTTPD_400, "json");
    AppConfig cfg = config::load();
    const char *error = settings_json::from_json(json, cfg);
    cJSON_Delete(json);
    if (error) return send_error(req, HTTPD_400, error);

    const esp_err_t err = config::save(cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "can not save settings (%s)", esp_err_to_name(err));
        return send_error(req, HTTPD_500, "save");
    }

    ESP_LOGI(TAG, "settings saved, restarting");
    json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "ok", true);
    send_json(req, json);
    xTaskCreate(restart_task, "restart", 3072, nullptr, 5, nullptr);
    return ESP_OK;
}

namespace web {

esp_err_t begin(const TcpBridge (&bridges)[RS485_CHANNEL_COUNT]) {
    s_bridges = bridges;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.task_priority = 4;  // below the bridge
    cfg.max_open_sockets = 5;
    cfg.lru_purge_enable = true;

    httpd_handle_t server;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) return err;

    const httpd_uri_t handlers[] = {
        {"/", HTTP_GET, get_index, nullptr},
        {"/api/config", HTTP_GET, get_config, nullptr},
        {"/api/config", HTTP_POST, post_config, nullptr},
        {"/api/status", HTTP_GET, get_status, nullptr},
        {"/api/scan", HTTP_GET, get_scan, nullptr},
        {"/api/scan", HTTP_POST, post_scan, nullptr},
    };
    for (const auto &handler : handlers) {
        if ((err = httpd_register_uri_handler(server, &handler)) != ESP_OK) return err;
    }
    ESP_LOGI(TAG, "http://%s.local", wifi::host_name());
    return ESP_OK;
}

}  // namespace web
