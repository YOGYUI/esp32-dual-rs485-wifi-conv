/**
 * @file web_server.cpp
 * @brief 설정 페이지와 JSON API
 *
 * API 목록 (로그인이 필요 없는 것은 앞의 세 개뿐)
 * - GET  /             설정 페이지
 * - POST /api/login    로그인. 쿠키로 세션을 시작
 * - POST /api/logout   로그아웃
 * - POST /api/account  관리자 계정 변경 (현재 비밀번호 필요)
 * - GET  /api/config   현재 설정 (비밀번호 제외)
 * - POST /api/config   설정 저장과 적용
 * - GET  /api/status   상태와 통계. 페이지가 3초마다 요청
 * - POST /api/scan     주변 Wi-Fi 검색 시작
 * - GET  /api/scan     검색 결과
 * - POST /api/export   비밀번호를 포함한 설정 (현재 비밀번호 필요)
 * - POST /api/firmware 펌웨어 업데이트. 본문은 bin 파일 그대로
 * - POST /api/restart  선택한 기능 다시 시작
 * - POST /api/reset    공장 초기화
 * - GET  /api/log?since=번호  그 번호보다 뒤의 시스템 로그. 로그 탭이 열려 있으면 3초마다 요청
 * - POST /api/log/clear 시스템 로그 지우기
 *
 * 실패하면 4xx/5xx 상태와 {"error": "코드"}를 돌려줍니다. 코드에 해당하는 문장은 index.html의 ERRORS에 있습니다.
 * 요청은 웹 서버 태스크 하나에서 차례로 처리하므로, 처리 함수끼리는 동시에 실행되지 않습니다.
 */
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
#include "lwip/sockets.h"
#include "system/account.h"
#include "system/event_log.h"
#include "system/ota.h"

static const char *TAG = "web";
/** JSON 요청의 최대 크기 (바이트) */
static constexpr size_t MAX_BODY_SIZE = 4096;
/** 세션 토큰을 담는 쿠키 이름 */
static constexpr char COOKIE[] = "session";
/** 이 횟수만큼 비밀번호를 틀리면 잠시 로그인을 막음 */
static constexpr int LOGIN_ATTEMPTS = 5;
/** 로그인을 막는 시간 */
static constexpr int64_t LOGIN_LOCK_US = 30 * 1000000LL;

/** 펌웨어에 포함된 index.html의 시작과 끝. 이름은 main/CMakeLists.txt의 파일 이름으로 정해짐 */
extern const char INDEX_START[] asm("_binary_index_html_start");
extern const char INDEX_END[] asm("_binary_index_html_end");

/** 채널별 브리지 배열 */
static TcpBridge *s_bridges;

/**
 * @brief JSON 응답을 보냄
 * @param req    요청
 * @param json   보낼 JSON. 이 함수가 해제하므로 호출한 뒤에는 사용할 수 없음
 * @param status HTTP 상태
 */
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

/**
 * @brief 오류 응답을 보냄
 * @param req    요청
 * @param status HTTP 상태
 * @param error  오류 코드
 */
static esp_err_t send_error(httpd_req_t *req, const char *status, const char *error) {
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "error", error);
    return send_json(req, json, status);
}

/** 설정 페이지를 보냄. X-Frame-Options는 다른 사이트가 페이지를 몰래 끼워 넣어 클릭을 유도하는 것을 막음 */
static esp_err_t get_index(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    return httpd_resp_send(req, INDEX_START, INDEX_END - INDEX_START);
}

/** 성공 응답 {"ok": true}를 보냄 */
static esp_err_t send_ok(httpd_req_t *req) {
    cJSON *json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "ok", true);
    return send_json(req, json);
}

/** 쿠키에서 세션 토큰을 읽음. 없으면 false */
static bool get_token(httpd_req_t *req, char (&token)[session::TOKEN_SIZE]) {
    size_t size = sizeof(token);
    return httpd_req_get_cookie_val(req, COOKIE, token, &size) == ESP_OK;
}

/** 로그인한 요청인지 확인 */
static bool is_logged_in(httpd_req_t *req) {
    char token[session::TOKEN_SIZE];
    // 상태와 로그는 사람이 없어도 페이지가 계속 요청하므로, 사용한 것으로 보지 않아야 세션이 만료됨
    const bool renew = strcmp(req->uri, "/api/status") != 0 && strncmp(req->uri, "/api/log?", 9) != 0;
    return get_token(req, token) && session::is_valid(token, renew);
}

/**
 * @brief JSON 요청의 본문을 읽음
 * @return JSON. 호출한 쪽에서 해제. 실패하면 오류 응답을 이미 보냈으므로 nullptr을 받은 쪽은 그냥 끝내면 됨
 */
static cJSON *receive_json(httpd_req_t *req) {
    // 브라우저는 다른 사이트에서 이 형식을 허락 없이 보내지 못함 (CSRF 방지)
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

/** 요청한 기기의 IPv4 주소 (호스트 바이트 순서). 알 수 없으면 0 */
static uint32_t client_address(httpd_req_t *req) {
    sockaddr_storage addr = {};
    socklen_t size = sizeof(addr);
    if (getpeername(httpd_req_to_sockfd(req), (sockaddr *)&addr, &size) != 0) return 0;
    if (addr.ss_family == AF_INET) return ntohl(((const sockaddr_in *)&addr)->sin_addr.s_addr);
    // 웹 서버는 IPv6 소켓을 사용하므로 IPv4 주소가 ::ffff:a.b.c.d 형식의 마지막 4바이트에 있음
    return ntohl(((const sockaddr_in6 *)&addr)->sin6_addr.un.u32_addr[3]);
}

/** JSON에서 문자열을 읽음. 없거나 문자열이 아니면 빈 문자열 */
static const char *get_text(const cJSON *json, const char *name) {
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, name));
    return text ? text : "";
}

/**
 * @brief 아이디와 비밀번호를 확인하고 틀린 횟수를 셈
 *
 * 5번 틀리면 30초 동안 맞는 비밀번호도 받지 않습니다. 횟수는 모든 접속이 함께 사용합니다.
 * @return 맞으면 true. 틀리면 오류 응답을 보낸 뒤 false
 */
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
    event_log::add(Event::LoginFailed, 0, client_address(req));
    if (++failures >= LOGIN_ATTEMPTS) {
        ESP_LOGW(TAG, "login locked after %d wrong passwords", failures);
        failures = 0;
        locked_until = esp_timer_get_time() + LOGIN_LOCK_US;
        event_log::add(Event::LoginLocked, 0, client_address(req));
    }
    send_error(req, "403 Forbidden", "login");
    return false;
}

/**
 * @brief 세션을 만들고 쿠키를 보냄
 *
 * HttpOnly는 스크립트가 쿠키를 읽지 못하게 하고, SameSite=Strict는 다른 사이트에서 온 요청에 쿠키가 붙지 않게 합니다.
 */
static esp_err_t start_session(httpd_req_t *req) {
    char token[session::TOKEN_SIZE];
    session::create(token);
    char cookie[96];
    snprintf(cookie, sizeof(cookie), "%s=%s; Path=/; HttpOnly; SameSite=Strict", COOKIE, token);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return send_ok(req);
}

/** POST /api/login: { "user", "password" } */
static esp_err_t post_login(httpd_req_t *req) {
    cJSON *json = receive_json(req);
    if (!json) return ESP_OK;
    const bool ok = check_password(req, get_text(json, "user"), get_text(json, "password"));
    cJSON_Delete(json);
    if (!ok) return ESP_OK;
    event_log::add(Event::Login, 0, client_address(req));
    return start_session(req);
}

/** POST /api/logout */
static esp_err_t post_logout(httpd_req_t *req) {
    char token[session::TOKEN_SIZE];
    if (get_token(req, token)) session::remove(token);
    return send_ok(req);
}

/** 새 아이디와 비밀번호의 길이를 확인. 문제가 없으면 nullptr, 있으면 오류 코드 */
static const char *check_account(const char *user, const char *password) {
    const size_t user_len = strlen(user), password_len = strlen(password);
    if (user_len == 0 || user_len > account::USER_MAX) return "user";
    if (password_len < account::PASSWORD_MIN || password_len > account::PASSWORD_MAX) return "new_password";
    return nullptr;
}

/** 현재 비밀번호를 확인하고 계정을 변경. 다른 기기의 세션은 모두 끝내고 이 브라우저만 다시 로그인시킴 */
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
    event_log::add(Event::AccountChanged, 0, client_address(req));
    session::remove_all();
    return start_session(req);
}

/** POST /api/account: { "current_password", "user", "new_password" } */
static esp_err_t post_account(httpd_req_t *req) {
    cJSON *json = receive_json(req);
    if (!json) return ESP_OK;
    const esp_err_t err = change_account(req, json);
    cJSON_Delete(json);
    return err;
}

/** GET /api/config: 저장된 설정과 계정 정보 */
static esp_err_t get_config(httpd_req_t *req) {
    cJSON *json = settings_json::to_json(config::load());
    char user[account::USER_MAX + 1];
    account::user_name(user);
    cJSON *item = cJSON_AddObjectToObject(json, "account");
    cJSON_AddStringToObject(item, "user", user);
    cJSON_AddBoolToObject(item, "is_default", account::is_default());
    return send_json(req, json);
}

/** POST /api/export: { "current_password" }. 세션만 훔친 사람이 Wi-Fi 비밀번호를 볼 수 없도록 비밀번호를 다시 확인 */
static esp_err_t post_export(httpd_req_t *req) {
    cJSON *json = receive_json(req);
    if (!json) return ESP_OK;
    char user[account::USER_MAX + 1];
    account::user_name(user);
    const bool ok = check_password(req, user, get_text(json, "current_password"));
    cJSON_Delete(json);
    return ok ? send_json(req, settings_json::to_json(config::load(), true)) : ESP_OK;
}

/** 통신량을 JSON으로 변환 */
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

/** 채널 하나의 통계와 접속 중인 클라이언트를 JSON으로 변환 */
static cJSON *channel_json(TcpBridge &bridge) {
    const TcpBridge::Stats stats = bridge.stats();
    cJSON *json = cJSON_CreateObject();
    cJSON_AddItemToObject(json, "serial", traffic_json(stats.serial));
    cJSON *tcp = traffic_json(stats.tcp);
    cJSON_AddItemToObject(json, "tcp", tcp);
    cJSON_AddNumberToObject(tcp, "accepted", stats.accepted);
    cJSON_AddNumberToObject(tcp, "refused", stats.refused);
    cJSON_AddNumberToObject(tcp, "blocked", stats.blocked);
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

/** GET /api/status: 기기 정보, 메모리, 시간, Wi-Fi 상태, 채널별 통계 */
static esp_err_t get_status(httpd_req_t *req) {
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "name", wifi::device_name());
    cJSON_AddStringToObject(json, "host", wifi::host_name());
    cJSON_AddStringToObject(json, "version", app->version);
    char built[sizeof(app->date) + sizeof(app->time) + 1];
    snprintf(built, sizeof(built), "%s %s", app->date, app->time);
    cJSON_AddStringToObject(json, "built", built);
    // 빌드 날짜는 일부만 다시 빌드하면 바뀌지 않지만, 이 값은 내용이 바뀌면 항상 달라짐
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

/** POST /api/scan: 검색을 시작하고 바로 응답 */
static esp_err_t post_scan(httpd_req_t *req) {
    wifi::start_scan();
    return send_json(req, cJSON_CreateObject());
}

/** GET /api/scan: 검색이 끝났는지와 지금까지의 결과 */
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

/** 1초 뒤에 보드를 다시 시작하는 태스크. 처리 함수에서 바로 다시 시작하면 응답을 보내지 못함 */
static void restart_task(void *) {
    vTaskDelay(pdMS_TO_TICKS(1000));  // 응답이 브라우저에 도착할 시간
    ota::confirm();                   // 로그인해서 요청할 수 있었으므로 펌웨어는 정상
    esp_restart();
}

/** 0.5초 뒤에 Wi-Fi를 다시 연결하는 태스크. 먼저 응답을 보내기 위해 분리함 */
static void reconnect_task(void *) {
    vTaskDelay(pdMS_TO_TICKS(500));
    wifi::reconnect();
    vTaskDelete(nullptr);
}

/**
 * @brief 0.5초 뒤에 저장된 SoftAP 설정을 적용하는 태스크
 *
 * SoftAP로 접속해 끄는 경우에도 응답이 도착하도록 분리했습니다. 저장된 값을 다시 읽으므로 연달아 바꿔도 마지막 값이 적용됩니다.
 */
static void ap_mode_task(void *) {
    vTaskDelay(pdMS_TO_TICKS(500));
    wifi::set_ap_always(config::load().ap_always);
    vTaskDelete(nullptr);
}

/**
 * @brief 성공 응답을 보내고 필요하면 보드를 다시 시작
 * @param req     요청
 * @param restart true이면 다시 시작. 페이지는 이 값을 보고 기다릴지 정함
 */
static esp_err_t send_restart(httpd_req_t *req, bool restart) {
    cJSON *json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "ok", true);
    cJSON_AddBoolToObject(json, "restart", restart);
    send_json(req, json);
    if (restart) xTaskCreate(restart_task, "restart", 3072, nullptr, 5, nullptr);
    return ESP_OK;
}

/** UART를 다시 시작할 필요가 없는지 확인. 시리얼 설정을 추가하면 여기에도 넣어야 바로 적용됨 */
static bool same_serial(const ChannelConfig &a, const ChannelConfig &b) {
    return a.baudrate == b.baudrate && a.data_bits == b.data_bits && a.parity == b.parity && a.stop_bits == b.stop_bits &&
           a.buffer_size == b.buffer_size && a.gap_time == b.gap_time && a.flow_control == b.flow_control &&
           a.protocol == b.protocol;
}

/** TCP를 다시 시작할 필요가 없는지 확인. TCP 설정을 추가하면 여기에도 넣어야 바로 적용됨 */
static bool same_tcp(const ChannelConfig &a, const ChannelConfig &b) {
    // 프로토콜이 바뀌면 클라이언트도 알아야 하므로 접속을 끊음
    return a.tcp_port == b.tcp_port && a.max_clients == b.max_clients && a.when_full == b.when_full &&
           a.keep_alive == b.keep_alive && a.tcp_timeout == b.tcp_timeout &&
           a.protocol == b.protocol;
}

/**
 * @brief 저장한 설정을 실행 중인 기능에 적용. 바뀐 부분만 다시 시작함
 *
 * - 공유기, SoftAP 비밀번호, Host Name: 보드 전체를 다시 시작해야 함
 * - SoftAP 항상 켜기: 응답을 보낸 뒤 바로 적용
 * - NTP 서버: 동기화만 다시 시작
 * - 허용 IP: 바로 적용
 * - 채널 설정: 그 채널의 UART 또는 TCP만 다시 시작
 * @param old 이전 설정
 * @param cfg 새 설정
 * @return 보드를 다시 시작해야 하면 true
 */
static bool apply_config(const AppConfig &old, const AppConfig &cfg) {
    if (strcmp(old.sta_ssid, cfg.sta_ssid) != 0 || strcmp(old.sta_password, cfg.sta_password) != 0 ||
        strcmp(old.ap_password, cfg.ap_password) != 0 || strcmp(old.host_name, cfg.host_name) != 0) {
        return true;
    }
    if (old.ap_always != cfg.ap_always) xTaskCreate(ap_mode_task, "ap_mode", 3072, nullptr, 5, nullptr);
    if (strcmp(old.ntp_server, cfg.ntp_server) != 0) time_sync::begin(cfg.ntp_server);
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
        const ChannelConfig &a = old.channel[i], &b = cfg.channel[i];
        s_bridges[i].set_ip_filter(cfg.ip_filter);
        s_bridges[i].restart(b, !same_serial(a, b), !same_tcp(a, b));
    }
    return false;
}

/** POST /api/config: 받은 항목을 확인하고, 저장하고, 적용함 */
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
    event_log::add(Event::SettingsSaved);
    const bool restart = apply_config(old, cfg);
    if (restart) event_log::add(Event::Restart, (uint16_t)RestartCause::Settings);
    return send_restart(req, restart);
}

/** POST /api/restart: { "system", "serial", "network" } 중 true인 것을 다시 시작. system이면 나머지는 필요 없음 */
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
    if (system) event_log::add(Event::Restart, (uint16_t)RestartCause::User);
    return send_restart(req, system);
}

/**
 * @brief POST /api/firmware: 펌웨어를 받으면서 바로 플래시에 기록
 *
 * 파일 전체를 메모리에 둘 수 없어, 데이터를 읽는 함수를 ota::install()에 넘깁니다. 이 함수는 시간 초과를 세 번까지 견딥니다.
 */
static esp_err_t post_firmware(httpd_req_t *req) {
    // 브라우저는 다른 사이트에서 이 형식을 허락 없이 보내지 못함 (CSRF 방지)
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
        event_log::add(Event::FirmwareFailed);
        // 브라우저는 모두 보낸 뒤에야 응답을 읽으므로 나머지를 받아서 버림
        char discard[256];
        while (left > 0 && receive(discard, left < sizeof(discard) ? left : sizeof(discard)) > 0) {
        }
        return send_error(req, HTTPD_400, error);
    }
    ESP_LOGI(TAG, "firmware installed, restarting");
    event_log::add(Event::Restart, (uint16_t)RestartCause::Firmware);
    return send_restart(req, true);
}

/** POST /api/reset: 설정과 계정을 지우고 모든 세션을 끝낸 뒤 다시 시작 */
static esp_err_t post_reset(httpd_req_t *req) {
    ESP_LOGW(TAG, "factory reset");
    const esp_err_t err = config::reset();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "can not erase settings (%s)", esp_err_to_name(err));
        return send_error(req, HTTPD_500, "save");
    }
    event_log::clear();  // 접속한 기기의 IP 같은 이전 사용 기록도 남기지 않음
    event_log::add(Event::FactoryReset, 0);
    session::remove_all();
    return send_restart(req, true);
}

/**
 * @brief GET /api/log?since=번호: 시스템 로그
 *
 * 응답: {"id": 묶음 번호, "entries": [[순서, 시각, "종류", 채널, 값, 데이터, 횟수], ...]}, 오래된 순서.
 * 500건을 한꺼번에 JSON 객체로 만들면 메모리가 많이 필요하므로, 조금씩 문자열로 만들어 나누어 보냅니다.
 */
static esp_err_t get_log(httpd_req_t *req) {
    char query[32] = "", since[12] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "since", since, sizeof(since));
    uint32_t after = strtoul(since, nullptr, 10);

    httpd_resp_set_type(req, HTTPD_TYPE_JSON);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // 한 줄은 최대 80자: 숫자 10자리 셋, 이름 20자, 나머지 숫자와 기호
    static constexpr size_t COUNT = 12, LINE = 80;
    char text[COUNT * LINE];
    event_log::Record records[COUNT];
    int len = snprintf(text, sizeof(text), "{\"id\":%lu,\"entries\":[", (unsigned long)event_log::id());
    esp_err_t err = httpd_resp_send_chunk(req, text, len);
    bool first = true;
    while (err == ESP_OK) {
        const size_t count = event_log::read(after, records, COUNT);
        if (count == 0) break;
        len = 0;
        for (size_t i = 0; i < count; i++) {
            const event_log::Record &record = records[i];
            len += snprintf(text + len, sizeof(text) - len, "%s[%lu,%lu,\"%s\",%u,%u,%lu,%u]", first ? "" : ",",
                            (unsigned long)record.seq, (unsigned long)record.time, event_log::name((Event)record.event),
                            record.channel, record.value, (unsigned long)record.data, record.repeat);
            first = false;
        }
        after = records[count - 1].seq;
        err = httpd_resp_send_chunk(req, text, len);
    }
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, "]}");
    return err == ESP_OK ? httpd_resp_send_chunk(req, nullptr, 0) : err;
}

/** POST /api/log/clear: 시스템 로그를 모두 지움 */
static esp_err_t post_log_clear(httpd_req_t *req) {
    event_log::clear();
    return send_ok(req);
}

/**
 * @brief 로그인한 요청만 처리 함수로 넘김
 *
 * @warning protect로 감싸지 않은 처리 함수는 누구나 호출할 수 있습니다. 새 API는 반드시 protect<...>로 등록하세요.
 * @tparam HANDLER 로그인한 뒤에 호출할 처리 함수
 */
template <esp_err_t (*HANDLER)(httpd_req_t *)>
static esp_err_t protect(httpd_req_t *req) {
    return is_logged_in(req) ? HANDLER(req) : send_error(req, "401 Unauthorized", "unauthorized");
}

namespace web {

/**
 * @brief 웹 서버를 시작하고 처리 함수를 등록
 *
 * 새 API를 추가하면 handlers에 넣고, 개수가 max_uri_handlers를 넘지 않는지 확인하세요.
 * lru_purge_enable은 연결이 가득 차면 가장 오래 쓰지 않은 연결을 닫습니다.
 */
esp_err_t begin(TcpBridge (&bridges)[RS485_CHANNEL_COUNT]) {
    s_bridges = bridges;
    session::init();

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.task_priority = 4;  // 브리지보다 낮게: 페이지 때문에 통신이 늦어지지 않게 함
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
        {"/api/log", HTTP_GET, protect<get_log>, nullptr},
        {"/api/log/clear", HTTP_POST, protect<post_log_clear>, nullptr},
    };
    for (const auto &handler : handlers) {
        if ((err = httpd_register_uri_handler(server, &handler)) != ESP_OK) return err;
    }
    ESP_LOGI(TAG, "http://%s.local", wifi::host_name());
    return ESP_OK;
}

}  // namespace web
