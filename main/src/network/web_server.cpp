#include "network/web_server.h"

#include <cstring>
#include <memory>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network/session.h"
#include "network/settings_json.h"
#include "network/time_sync.h"
#include "network/wifi.h"
#include "system/account.h"
#include "system/ota.h"

static const char *TAG = "web";
static constexpr size_t MAX_BODY_SIZE = 4096;
static constexpr char COOKIE[] = "session";
// Wrong passwords before the login is locked for a while
static constexpr int LOGIN_ATTEMPTS = 5;
static constexpr int64_t LOGIN_LOCK_US = 30 * 1000000LL;

extern const char INDEX_START[] asm("_binary_index_html_start");
extern const char INDEX_END[] asm("_binary_index_html_end");

static TcpBridge *s_bridges;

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

static esp_err_t send_ok(httpd_req_t *req) {
    cJSON *json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "ok", true);
    return send_json(req, json);
}

static bool get_token(httpd_req_t *req, char (&token)[session::TOKEN_SIZE]) {
    size_t size = sizeof(token);
    return httpd_req_get_cookie_val(req, COOKIE, token, &size) == ESP_OK;
}

static bool is_logged_in(httpd_req_t *req) {
    char token[session::TOKEN_SIZE];
    // The page asks for the status all the time, even when nobody is there
    const bool renew = strcmp(req->uri, "/api/status") != 0;
    return get_token(req, token) && session::is_valid(token, renew);
}

// Read a JSON request. Returns nullptr after sending an error. The caller frees the result.
static cJSON *receive_json(httpd_req_t *req) {
    // Browsers do not send this type from other sites without asking first (CSRF)
    char type[32] = "";
    httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type));
    if (strncmp(type, "application/json", 16) != 0) {
        send_error(req, "415 Unsupported Media Type", "type");
        return nullptr;
    }
    if (req->content_len == 0 || req->content_len > MAX_BODY_SIZE) {
        send_error(req, HTTPD_400, "size");
        return nullptr;
    }

    std::unique_ptr<char[]> body(new (std::nothrow) char[req->content_len]);
    if (!body) {
        send_error(req, HTTPD_500, "memory");
        return nullptr;
    }
    size_t received = 0;
    while (received < req->content_len) {
        const int len = httpd_req_recv(req, body.get() + received, req->content_len - received);
        if (len <= 0) return nullptr;
        received += len;
    }
    cJSON *json = cJSON_ParseWithLength(body.get(), received);
    if (!json) send_error(req, HTTPD_400, "json");
    return json;
}

static const char *get_text(const cJSON *json, const char *name) {
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, name));
    return text ? text : "";
}

// Returns false after sending an error
static bool check_password(httpd_req_t *req, const char *user, const char *password) {
    static int failures;
    static int64_t locked_until;
    if (esp_timer_get_time() < locked_until) {
        send_error(req, "429 Too Many Requests", "locked");
        return false;
    }
    if (account::verify(user, password)) {
        failures = 0;
        return true;
    }
    if (++failures >= LOGIN_ATTEMPTS) {
        ESP_LOGW(TAG, "login locked after %d wrong passwords", failures);
        failures = 0;
        locked_until = esp_timer_get_time() + LOGIN_LOCK_US;
    }
    send_error(req, "403 Forbidden", "login");
    return false;
}

static esp_err_t start_session(httpd_req_t *req) {
    char token[session::TOKEN_SIZE];
    session::create(token);
    char cookie[96];
    snprintf(cookie, sizeof(cookie), "%s=%s; Path=/; HttpOnly; SameSite=Strict", COOKIE, token);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return send_ok(req);
}

static esp_err_t post_login(httpd_req_t *req) {
    cJSON *json = receive_json(req);
    if (!json) return ESP_OK;
    const bool ok = check_password(req, get_text(json, "user"), get_text(json, "password"));
    cJSON_Delete(json);
    return ok ? start_session(req) : ESP_OK;
}

static esp_err_t post_logout(httpd_req_t *req) {
    char token[session::TOKEN_SIZE];
    if (get_token(req, token)) session::remove(token);
    return send_ok(req);
}

static const char *check_account(const char *user, const char *password) {
    const size_t user_len = strlen(user), password_len = strlen(password);
    if (user_len == 0 || user_len > account::USER_MAX) return "user";
    if (password_len < account::PASSWORD_MIN || password_len > account::PASSWORD_MAX) return "new_password";
    return nullptr;
}

static esp_err_t change_account(httpd_req_t *req, const cJSON *json) {
    char user[account::USER_MAX + 1];
    account::user_name(user);
    if (!check_password(req, user, get_text(json, "current_password"))) return ESP_OK;

    const char *new_user = get_text(json, "user"), *new_password = get_text(json, "new_password");
    const char *error = check_account(new_user, new_password);
    if (error) return send_error(req, HTTPD_400, error);
    const esp_err_t err = account::change(new_user, new_password);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "can not save account (%s)", esp_err_to_name(err));
        return send_error(req, HTTPD_500, "save");
    }
    session::remove_all();
    return start_session(req);
}

static esp_err_t post_account(httpd_req_t *req) {
    cJSON *json = receive_json(req);
    if (!json) return ESP_OK;
    const esp_err_t err = change_account(req, json);
    cJSON_Delete(json);
    return err;
}

static esp_err_t get_config(httpd_req_t *req) {
    cJSON *json = settings_json::to_json(config::load());
    char user[account::USER_MAX + 1];
    account::user_name(user);
    cJSON *item = cJSON_AddObjectToObject(json, "account");
    cJSON_AddStringToObject(item, "user", user);
    cJSON_AddBoolToObject(item, "is_default", account::is_default());
    return send_json(req, json);
}

// With the current password: whoever has only the session must not get the Wi-Fi password
static esp_err_t post_export(httpd_req_t *req) {
    cJSON *json = receive_json(req);
    if (!json) return ESP_OK;
    char user[account::USER_MAX + 1];
    account::user_name(user);
    const bool ok = check_password(req, user, get_text(json, "current_password"));
    cJSON_Delete(json);
    return ok ? send_json(req, settings_json::to_json(config::load(), true)) : ESP_OK;
}

static cJSON *traffic_json(const Traffic &traffic) {
    cJSON *json = cJSON_CreateObject();
    cJSON_AddNumberToObject(json, "received_bytes", (double)traffic.received_bytes);
    cJSON_AddNumberToObject(json, "received_frames", traffic.received_frames);
    cJSON_AddNumberToObject(json, "sent_bytes", (double)traffic.sent_bytes);
    cJSON_AddNumberToObject(json, "sent_frames", traffic.sent_frames);
    cJSON_AddNumberToObject(json, "failed_bytes", (double)traffic.failed_bytes);
    cJSON_AddNumberToObject(json, "failed_frames", traffic.failed_frames);
    return json;
}

static cJSON *channel_json(TcpBridge &bridge) {
    const TcpBridge::Stats stats = bridge.stats();
    cJSON *json = cJSON_CreateObject();
    cJSON_AddItemToObject(json, "serial", traffic_json(stats.serial));
    cJSON *tcp = traffic_json(stats.tcp);
    cJSON_AddItemToObject(json, "tcp", tcp);
    cJSON_AddNumberToObject(tcp, "accepted", stats.accepted);
    cJSON_AddNumberToObject(tcp, "refused", stats.refused);
    cJSON_AddNumberToObject(tcp, "replaced", stats.replaced);
    cJSON *clients = cJSON_AddArrayToObject(tcp, "clients");
    for (const auto &client : stats.clients) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ip", client.ip);
        cJSON_AddNumberToObject(item, "port", client.port);
        cJSON_AddNumberToObject(item, "seconds", client.seconds);
        cJSON_AddItemToArray(clients, item);
    }
    return json;
}

static esp_err_t get_status(httpd_req_t *req) {
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "name", wifi::device_name());
    cJSON_AddStringToObject(json, "host", wifi::host_name());
    cJSON_AddStringToObject(json, "version", app->version);
    char built[sizeof(app->date) + sizeof(app->time) + 1];
    snprintf(built, sizeof(built), "%s %s", app->date, app->time);
    cJSON_AddStringToObject(json, "built", built);
    // The date is not updated by every incremental build, the id is
    char id[9];
    esp_app_get_elf_sha256(id, sizeof(id));
    cJSON_AddStringToObject(json, "build_id", id);
    cJSON_AddStringToObject(json, "sdk", app->idf_ver);
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char mac_text[18];
    snprintf(mac_text, sizeof(mac_text), MACSTR, MAC2STR(mac));
    cJSON_AddStringToObject(json, "mac", mac_text);
    cJSON_AddNumberToObject(json, "uptime", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(json, "time", (double)time_sync::now());
    cJSON_AddNumberToObject(json, "time_age", (double)time_sync::last_sync_age());
    cJSON_AddNumberToObject(json, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(json, "heap_min", esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(json, "heap_total", heap_caps_get_total_size(MALLOC_CAP_DEFAULT));

    const wifi::Status st = wifi::status();
    cJSON_AddBoolToObject(json, "ap_active", st.ap_active);
    cJSON_AddBoolToObject(json, "connected", st.connected);
    cJSON_AddStringToObject(json, "ip", st.ip);
    cJSON_AddStringToObject(json, "netmask", st.netmask);
    cJSON_AddStringToObject(json, "gateway", st.gateway);
    cJSON_AddStringToObject(json, "dns", st.dns);
    if (st.connected) {
        cJSON_AddStringToObject(json, "ssid", st.ssid);
        cJSON_AddNumberToObject(json, "rssi", st.rssi);
        cJSON_AddNumberToObject(json, "wifi_channel", st.channel);
    }
    cJSON *channels = cJSON_AddArrayToObject(json, "channels");
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) cJSON_AddItemToArray(channels, channel_json(s_bridges[i]));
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
    ota::confirm();                   // somebody logged in, the firmware works
    esp_restart();
}

static void reconnect_task(void *) {
    vTaskDelay(pdMS_TO_TICKS(500));
    wifi::reconnect();
    vTaskDelete(nullptr);
}

// Tells the page whether it has to wait for the board
static esp_err_t send_restart(httpd_req_t *req, bool restart) {
    cJSON *json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "ok", true);
    cJSON_AddBoolToObject(json, "restart", restart);
    send_json(req, json);
    if (restart) xTaskCreate(restart_task, "restart", 3072, nullptr, 5, nullptr);
    return ESP_OK;
}

static bool same_serial(const ChannelConfig &a, const ChannelConfig &b) {
    return a.baudrate == b.baudrate && a.data_bits == b.data_bits && a.parity == b.parity && a.stop_bits == b.stop_bits &&
           a.buffer_size == b.buffer_size && a.gap_time == b.gap_time && a.flow_control == b.flow_control &&
           a.protocol == b.protocol;
}

static bool same_tcp(const ChannelConfig &a, const ChannelConfig &b) {
    // The clients have to know about another protocol
    return a.tcp_port == b.tcp_port && a.max_clients == b.max_clients && a.when_full == b.when_full &&
           a.protocol == b.protocol;
}

// Restart only what changed. Returns true when the board has to restart.
static bool apply_config(const AppConfig &old, const AppConfig &cfg) {
    if (strcmp(old.sta_ssid, cfg.sta_ssid) != 0 || strcmp(old.sta_password, cfg.sta_password) != 0 ||
        strcmp(old.ap_password, cfg.ap_password) != 0) {
        return true;
    }
    if (strcmp(old.ntp_server, cfg.ntp_server) != 0) time_sync::begin(cfg.ntp_server);
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
        const ChannelConfig &a = old.channel[i], &b = cfg.channel[i];
        s_bridges[i].restart(b, !same_serial(a, b), !same_tcp(a, b));
    }
    return false;
}

static esp_err_t post_config(httpd_req_t *req) {
    cJSON *json = receive_json(req);
    if (!json) return ESP_OK;
    const AppConfig old = config::load();
    AppConfig cfg = old;
    const char *error = settings_json::from_json(json, cfg);
    cJSON_Delete(json);
    if (error) return send_error(req, HTTPD_400, error);

    const esp_err_t err = config::save(cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "can not save settings (%s)", esp_err_to_name(err));
        return send_error(req, HTTPD_500, "save");
    }
    ESP_LOGI(TAG, "settings saved");
    return send_restart(req, apply_config(old, cfg));
}

static esp_err_t post_restart(httpd_req_t *req) {
    cJSON *json = receive_json(req);
    if (!json) return ESP_OK;
    const auto wanted = [&](const char *name) { return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, name)); };
    const bool system = wanted("system"), serial = wanted("serial"), network = wanted("network");
    cJSON_Delete(json);
    if (!system && !serial && !network) return send_error(req, HTTPD_400, "restart");

    ESP_LOGI(TAG, "restarting%s%s%s", system ? " system" : "", serial ? " serial" : "", network ? " network" : "");
    if (!system) {
        const AppConfig cfg = config::load();
        for (int i = 0; i < RS485_CHANNEL_COUNT; i++) s_bridges[i].restart(cfg.channel[i], serial, network);
        if (network) {
            time_sync::begin(cfg.ntp_server);
            xTaskCreate(reconnect_task, "reconnect", 3072, nullptr, 5, nullptr);
        }
    }
    return send_restart(req, system);
}

static esp_err_t post_firmware(httpd_req_t *req) {
    // This type is not sent from other sites without asking first (CSRF)
    char type[32] = "";
    httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type));
    if (strcmp(type, "application/octet-stream") != 0) return send_error(req, "415 Unsupported Media Type", "type");

    size_t left = req->content_len;
    const auto receive = [&](char *data, size_t size) {
        int len;
        int timeouts = 0;
        do {
            len = httpd_req_recv(req, data, size);
        } while (len == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3);
        if (len > 0) left -= len;
        return len;
    };
    const char *error = ota::install(receive, req->content_len);
    if (error) {
        // A browser only shows the answer after sending everything
        char discard[256];
        while (left > 0 && receive(discard, left < sizeof(discard) ? left : sizeof(discard)) > 0) {
        }
        return send_error(req, HTTPD_400, error);
    }
    ESP_LOGI(TAG, "firmware installed, restarting");
    return send_restart(req, true);
}

static esp_err_t post_reset(httpd_req_t *req) {
    ESP_LOGW(TAG, "factory reset");
    const esp_err_t err = config::reset();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "can not erase settings (%s)", esp_err_to_name(err));
        return send_error(req, HTTPD_500, "save");
    }
    session::remove_all();
    return send_restart(req, true);
}

// Every handler that is not registered with this one is open to everybody
template <esp_err_t (*HANDLER)(httpd_req_t *)>
static esp_err_t protect(httpd_req_t *req) {
    return is_logged_in(req) ? HANDLER(req) : send_error(req, "401 Unauthorized", "unauthorized");
}

namespace web {

esp_err_t begin(TcpBridge (&bridges)[RS485_CHANNEL_COUNT]) {
    s_bridges = bridges;
    session::init();

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.task_priority = 4;  // below the bridge
    cfg.max_open_sockets = 5;
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 16;

    httpd_handle_t server;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) return err;

    const httpd_uri_t handlers[] = {
        {"/", HTTP_GET, get_index, nullptr},
        {"/api/login", HTTP_POST, post_login, nullptr},
        {"/api/logout", HTTP_POST, post_logout, nullptr},
        {"/api/account", HTTP_POST, protect<post_account>, nullptr},
        {"/api/config", HTTP_GET, protect<get_config>, nullptr},
        {"/api/config", HTTP_POST, protect<post_config>, nullptr},
        {"/api/status", HTTP_GET, protect<get_status>, nullptr},
        {"/api/scan", HTTP_GET, protect<get_scan>, nullptr},
        {"/api/scan", HTTP_POST, protect<post_scan>, nullptr},
        {"/api/export", HTTP_POST, protect<post_export>, nullptr},
        {"/api/firmware", HTTP_POST, protect<post_firmware>, nullptr},
        {"/api/restart", HTTP_POST, protect<post_restart>, nullptr},
        {"/api/reset", HTTP_POST, protect<post_reset>, nullptr},
    };
    for (const auto &handler : handlers) {
        if ((err = httpd_register_uri_handler(server, &handler)) != ESP_OK) return err;
    }
    ESP_LOGI(TAG, "http://%s.local", wifi::host_name());
    return ESP_OK;
}

}  // namespace web
