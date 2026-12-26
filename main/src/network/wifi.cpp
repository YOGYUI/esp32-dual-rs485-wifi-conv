/**
 * @file wifi.cpp
 * @brief Wi-Fi 연결 관리의 구현
 *
 * 연결 흐름 (공유기가 설정된 경우)
 * 1. begin()이 연결을 시작
 * 2. WIFI_EVENT_STA_CONNECTED: 공유기와 연결됨. IP 주소를 20초까지 기다림
 * 3. IP_EVENT_STA_GOT_IP: 연결 완료. SoftAP를 끔
 * 4. WIFI_EVENT_STA_DISCONNECTED: 잠시 뒤 다시 시도. 5번 연속 실패하면 SoftAP도 켬
 *
 * 타이머는 하나(s_timer)만 사용합니다. IP를 기다릴 때는 시간 초과, 끊긴 상태에서는 다음 시도를 뜻합니다.
 */
#include "network/wifi.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "mdns.h"
#include "peripheral/led.h"
#include "system/event_log.h"

static const char *TAG = "wifi";

/** SoftAP를 켜기까지의 연속 실패 횟수 */
static constexpr int FAILURES_BEFORE_AP = 5;
/** try_router()를 실패로 판단하는 횟수 */
static constexpr int FAILURES_OF_ATTEMPT = 2;
/** 다시 연결하기까지의 시간 */
static constexpr uint32_t RETRY_MS = 2000;
/** SoftAP가 켜져 있을 때 다시 연결하기까지의 시간 */
static constexpr uint32_t RETRY_AP_MS = 15000;
/** 누군가 SoftAP에 접속해 있을 때의 시간. 연결을 시도하면 SoftAP가 몇 초씩 끊기므로 설정을 바꿀 시간을 줌 */
static constexpr uint32_t RETRY_AP_IN_USE_MS = 300000;
/** 공유기에서 IP 주소를 받을 때까지 기다리는 시간 */
static constexpr uint32_t DHCP_TIMEOUT_MS = 20000;

static constexpr uint32_t SCAN_CHANNEL_MS = 120;  ///< 채널 하나를 검색하는 시간. 공유기의 일반적인 비콘 간격(약 100ms)보다 길어야 함
static constexpr uint32_t SCAN_PAUSE_MS = 150;    ///< 채널 사이에 원래 채널로 돌아와 통신하는 시간
static constexpr size_t MAX_NETWORKS = 20;        ///< 검색 결과의 최대 개수

static esp_timer_handle_t s_timer;             ///< 재시도와 시간 초과에 함께 쓰는 타이머
static std::atomic<bool> s_associated{false};  ///< 공유기와 연결됨 (IP는 아직 없을 수 있음)
static std::atomic<bool> s_connected{false};   ///< IP 주소까지 받음
static std::atomic<bool> s_scanning{false};    ///< 검색 중
static std::atomic<bool> s_ap_active{false};   ///< SoftAP가 켜져 있음
static std::atomic<bool> s_ap_always{false};   ///< 공유기에 연결되어도 SoftAP를 끄지 않음
static std::mutex s_ap_mutex;                 ///< SoftAP를 켜고 끄는 일이 겹치지 않게 함 (이벤트 태스크와 웹 설정)
static std::atomic<int> s_ap_clients{0};       ///< SoftAP에 접속한 기기 수
static std::atomic<int> s_failures{0};         ///< 연속 실패 횟수
static std::atomic<wifi::Attempt> s_attempt{wifi::Attempt::None};
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static bool s_provisioned;       ///< 공유기가 설정되어 있음
static char s_device_name[33];   ///< 기기 이름 (SoftAP, 블루투스)
static char s_host_name[33];     ///< 네트워크 이름
static std::mutex s_networks_mutex;  ///< s_networks를 보호
static std::vector<wifi::Network> s_networks;

/** 타이머를 ms 뒤에 한 번 울리도록 다시 맞춤. 이전 예약은 취소됨 */
static void start_timer(uint32_t ms) {
    esp_timer_stop(s_timer);
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(s_timer, ms * 1000ULL));
}

/**
 * @brief 타이머가 울렸을 때의 처리
 *
 * 공유기와 연결되어 있으면 IP를 받지 못한 것이므로 끊고, 아니면 다시 연결합니다.
 */
static void on_timer(void *) {
    if (s_associated) {
        ESP_LOGW(TAG, "no IP address from the router");
        event_log::add(Event::WifiNoAddress);
        esp_wifi_disconnect();  // 이후의 처리는 WIFI_EVENT_STA_DISCONNECTED에서 이어짐
    } else if (s_scanning || esp_wifi_connect() != ESP_OK) {
        start_timer(RETRY_MS);  // 연결을 시작하지 못하면 이벤트도 오지 않으므로 직접 다시 예약
    }
}

/** @brief SoftAP를 켜거나 끔. 이미 그 상태이면 아무 일도 하지 않음 */
static void set_ap(bool enable) {
    std::lock_guard<std::mutex> lock(s_ap_mutex);
    if (enable == s_ap_active) return;
    esp_err_t err = esp_wifi_set_mode(enable ? WIFI_MODE_APSTA : WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "can not %s SoftAP (%s)", enable ? "start" : "stop", esp_err_to_name(err));
        return;
    }
    s_ap_active = enable;
    s_ap_clients = 0;
    ESP_LOGI(TAG, "SoftAP %s", enable ? "started" : "stopped");
    event_log::add(enable ? Event::ApStarted : Event::ApStopped);
}

/**
 * @brief 상황에 맞는 시간 뒤에 다시 연결하도록 예약
 *
 * SoftAP가 켜져 있으면 설정할 시간을 주려고 천천히 시도합니다. 항상 켜기에서는 SoftAP가 켜져 있어도 잠깐 끊긴 것일 수
 * 있으므로, 연속 실패가 많아지기 전까지는 빨리 시도합니다.
 */
static void start_retry_timer() {
    const bool quick = !s_ap_active || s_failures < FAILURES_BEFORE_AP;
    start_timer(quick ? RETRY_MS : s_ap_clients > 0 ? RETRY_AP_IN_USE_MS : RETRY_AP_MS);
}

/**
 * @brief 연결이 끊기거나 연결에 실패했을 때의 처리
 *
 * 블루투스 설정의 시도(try_router) 중이면 두 번째 실패에서 이유를 정하고 멈춥니다.
 * 평소에는 실패 횟수에 따라 SoftAP를 켜고 다시 시도합니다.
 */
static void on_disconnected(const wifi_event_sta_disconnected_t *event) {
    s_associated = false;
    s_connected = false;
    s_failures++;
    ESP_LOGW(TAG, "disconnected (reason %d, failures %d)", event->reason, s_failures.load());
    event_log::add(Event::WifiDisconnected, event->reason);
    if (s_attempt == wifi::Attempt::Connecting) {
        if (s_failures < FAILURES_OF_ATTEMPT) {
            start_timer(RETRY_MS);
            return;
        }
        const bool not_found = event->reason == WIFI_REASON_NO_AP_FOUND ||
                               event->reason == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY ||
                               event->reason == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD ||
                               event->reason == WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD;
        s_failures = 0;
        s_attempt = not_found ? wifi::Attempt::NotFound : wifi::Attempt::AuthError;
        return;
    }
    if (s_failures >= FAILURES_BEFORE_AP) set_ap(true);
    // 항상 켜기에서도 연속으로 실패하기 전까지는 연결 중으로 표시
    led::set_status(s_failures >= FAILURES_BEFORE_AP ? LedStatus::AccessPoint : LedStatus::Connecting);
    start_retry_timer();
}

/** 공유기 재시도를 기다리는 중에 SoftAP 접속이 생기거나 없어지면 기다리는 시간을 다시 정함 */
static void on_ap_clients_changed() {
    if (s_failures > 0 && !s_associated && s_attempt != wifi::Attempt::Connecting) start_retry_timer();
}

/** Wi-Fi 이벤트 처리. ESP-IDF의 이벤트 태스크에서 호출됨 */
static void on_wifi_event(void *, esp_event_base_t, int32_t id, void *data) {
    switch (id) {
        case WIFI_EVENT_STA_CONNECTED:
            s_associated = true;
            start_timer(DHCP_TIMEOUT_MS);
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            on_disconnected((const wifi_event_sta_disconnected_t *)data);
            break;
        case WIFI_EVENT_AP_STACONNECTED:
            s_ap_clients++;
            on_ap_clients_changed();
            break;
        case WIFI_EVENT_AP_STADISCONNECTED:
            if (s_ap_clients > 0) s_ap_clients--;
            on_ap_clients_changed();
            break;
    }
}

/** IP 주소를 받거나 잃었을 때의 처리 */
static void on_ip_event(void *, esp_event_base_t, int32_t id, void *data) {
    if (id == IP_EVENT_STA_GOT_IP) {
        esp_timer_stop(s_timer);
        s_failures = 0;
        s_connected = true;
        if (s_attempt == wifi::Attempt::Connecting) s_attempt = wifi::Attempt::Connected;
        const esp_ip4_addr_t ip = ((const ip_event_got_ip_t *)data)->ip_info.ip;
        ESP_LOGI(TAG, "connected, IP " IPSTR, IP2STR(&ip));
        wifi_ap_record_t ap = {};
        esp_wifi_sta_get_ap_info(&ap);  // 실패하면 신호 세기는 0
        event_log::add(Event::WifiConnected, abs(ap.rssi), ntohl(ip.addr));
        if (!s_ap_always) set_ap(false);
        led::set_status(LedStatus::Connected);
    } else if (id == IP_EVENT_STA_LOST_IP && s_associated) {
        s_connected = false;
        led::set_status(LedStatus::Connecting);
        start_timer(DHCP_TIMEOUT_MS);
    }
}

/**
 * @brief 기기 이름과 Host Name을 정함
 * @param host_name 설정된 Host Name. 비어 있으면 기기 이름에서 영문과 숫자가 아닌 글자를 '-'로 바꿔 사용
 */
static void make_names(const char *host_name) {
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));  // 공유기와 상태 화면에 표시되는 것과 같은 MAC 주소
    snprintf(s_device_name, sizeof(s_device_name), "%.26s%02X%02X%02X", CONFIG_APP_AP_SSID_PREFIX, mac[3], mac[4],
             mac[5]);
    for (size_t i = 0; s_device_name[i]; i++) {
        const unsigned char c = s_device_name[i];
        s_host_name[i] = isalnum(c) ? c : '-';
    }
    if (host_name[0] != '\0') strlcpy(s_host_name, host_name, sizeof(s_host_name));
}

/** <이름>.local 주소로 접속할 수 있게 하고, 웹 페이지가 있음을 네트워크에 알림 */
static void start_mdns() {
    esp_err_t err = mdns_init();
    if (err == ESP_OK) err = mdns_hostname_set(s_host_name);
    if (err == ESP_OK) err = mdns_service_add(s_device_name, "_http", "_tcp", 80, nullptr, 0);
    if (err != ESP_OK) ESP_LOGE(TAG, "mDNS (%s)", esp_err_to_name(err));
}

/** SoftAP 설정을 만듦. 비밀번호가 비어 있으면 암호 없이 동작 */
static wifi_config_t make_ap_config(const char *password) {
    wifi_config_t cfg = {};
    cfg.ap.ssid_len = strlen(s_device_name);
    memcpy(cfg.ap.ssid, s_device_name, cfg.ap.ssid_len);
    cfg.ap.channel = 1;
    cfg.ap.max_connection = 4;

    constexpr size_t default_len = sizeof(CONFIG_APP_AP_PASSWORD) - 1;
    static_assert(default_len == 0 || (default_len >= 8 && default_len <= 63),
                  "SoftAP password must be empty or 8 to 63 characters");
    strlcpy((char *)cfg.ap.password, password, sizeof(cfg.ap.password));
    cfg.ap.authmode = password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    return cfg;
}

/**
 * @brief 연결할 공유기를 Wi-Fi 드라이버에 설정
 * @param ssid     공유기 이름
 * @param password 비밀번호
 * @param channel  검색에서 본 채널. 알면 빨리 연결할 수 있고, 0이면 모든 채널을 검색
 */
static esp_err_t set_router(const char *ssid, const char *password, uint8_t channel = 0) {
    wifi_config_t cfg = {};
    // 두 항목 모두 길이가 가득 차면 널 문자가 없어도 됨
    memcpy(cfg.sta.ssid, ssid, strnlen(ssid, sizeof(cfg.sta.ssid)));
    memcpy(cfg.sta.password, password, strnlen(password, sizeof(cfg.sta.password)));
    cfg.sta.scan_method = channel ? WIFI_FAST_SCAN : WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.channel = channel;
    return esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

namespace wifi {

/** 네트워크 인터페이스, 이벤트, mDNS를 준비하고 Wi-Fi를 시작. 공유기가 설정되지 않았으면 SoftAP만 켬 */
esp_err_t begin(const AppConfig &app) {
    const bool provisioned = app.sta_ssid[0] != '\0';
    s_provisioned = provisioned;
    s_ap_always = app.ap_always;
    const bool ap_on = !provisioned || app.ap_always;
    make_names(app.host_name);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_netif_set_hostname(s_sta_netif, s_host_name));
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));  // 설정은 config가 저장하므로 드라이버는 저장하지 않음

    esp_timer_create_args_t timer = {};
    timer.callback = on_timer;
    timer.name = "wifi";
    ESP_ERROR_CHECK(esp_timer_create(&timer, &s_timer));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, nullptr));

    start_mdns();

    // 두 인터페이스를 먼저 설정. SoftAP가 드라이버의 기본값(암호 없음)으로 켜지는 순간이 없게 함
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    wifi_config_t ap = make_ap_config(app.ap_password);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    if (provisioned) {
        ESP_ERROR_CHECK(set_router(app.sta_ssid, app.sta_password));
        if (!ap_on) ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }
    s_ap_active = ap_on;

    ESP_ERROR_CHECK(esp_wifi_start());
    // 연결하기 전의 검색 시간을 줄임. 기본값은 5GHz 채널마다 360ms
    wifi_scan_default_params_t scan = {};
    scan.scan_time.active.max = SCAN_CHANNEL_MS;
    scan.scan_time.passive = SCAN_CHANNEL_MS;
    scan.home_chan_dwell_time = WIFI_SCAN_HOME_CHANNEL_DWELL_DEFAULT_TIME;
    ESP_ERROR_CHECK(esp_wifi_set_scan_parameters(&scan));
    // 절전을 꺼 지연을 줄임. 공유기가 없을 때는 블루투스를 함께 쓰므로 절전이 반드시 필요함
    ESP_ERROR_CHECK(esp_wifi_set_ps(provisioned ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM));

    if (provisioned) {
        ESP_LOGI(TAG, "connecting to %s", app.sta_ssid);
        led::set_status(LedStatus::Connecting);
        if (ap_on) event_log::add(Event::ApStarted);
        return esp_wifi_connect();
    }
    ESP_LOGI(TAG, "no router configured, SoftAP %s", s_device_name);
    event_log::add(Event::ApStarted);
    led::set_status(LedStatus::AccessPoint);
    return ESP_OK;
}

const char *device_name() { return s_device_name; }

const char *host_name() { return s_host_name; }

/** 연결되어 있으면 공유기 쪽, 아니면 SoftAP 쪽의 주소를 넣음. 둘 다 없으면 빈 값 */
Status status() {
    Status st = {};
    st.ap_active = s_ap_active;
    st.connected = s_connected;
    if (!st.connected && !st.ap_active) return st;

    esp_netif_t *netif = st.connected ? s_sta_netif : s_ap_netif;
    esp_netif_ip_info_t ip = {};
    esp_netif_get_ip_info(netif, &ip);
    esp_ip4addr_ntoa(&ip.ip, st.ip, sizeof(st.ip));
    esp_ip4addr_ntoa(&ip.netmask, st.netmask, sizeof(st.netmask));
    if (!st.connected) return st;

    esp_ip4addr_ntoa(&ip.gw, st.gateway, sizeof(st.gateway));
    esp_netif_dns_info_t dns = {};
    if (esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK) {
        esp_ip4addr_ntoa(&dns.ip.u_addr.ip4, st.dns, sizeof(st.dns));
    }
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        strlcpy(st.ssid, (const char *)ap.ssid, sizeof(st.ssid));
        st.rssi = ap.rssi;
        st.channel = ap.primary;
    }
    return st;
}

/** 연결되지 않은 동안에는 끄지 않음. 끄면 설정할 방법이 없어지기 때문이며, 연결되면 on_ip_event()가 끔 */
void set_ap_always(bool always) {
    s_ap_always = always;
    if (always) {
        set_ap(true);
    } else if (s_connected) {
        set_ap(false);
    }
}

void reconnect() {
    if (!s_provisioned) return;
    ESP_LOGI(TAG, "reconnecting");
    if (s_associated) {
        esp_wifi_disconnect();  // 이후의 처리는 WIFI_EVENT_STA_DISCONNECTED에서 이어짐
    } else {
        start_timer(1);
    }
}

/**
 * @brief 검색 결과에 Wi-Fi 하나를 추가
 *
 * 같은 이름은 신호가 가장 강한 것만 남기고, 강한 순서를 유지하도록 알맞은 위치에 넣습니다.
 */
static void add_network(const wifi_ap_record_t &ap) {
    if (ap.ssid[0] == '\0') return;  // 이름을 숨긴 공유기
    Network network = {};
    strlcpy(network.ssid, (const char *)ap.ssid, sizeof(network.ssid));
    network.rssi = ap.rssi;
    network.secure = ap.authmode != WIFI_AUTH_OPEN;
    memcpy(network.bssid, ap.bssid, sizeof(network.bssid));
    network.channel = ap.primary;
    network.auth = ap.authmode;

    std::lock_guard<std::mutex> lock(s_networks_mutex);
    auto known = std::find_if(s_networks.begin(), s_networks.end(),
                              [&](const Network &n) { return strcmp(n.ssid, network.ssid) == 0; });
    if (known != s_networks.end()) {
        if (known->rssi >= network.rssi) return;
        s_networks.erase(known);
    }
    auto weaker = std::find_if(s_networks.begin(), s_networks.end(),
                               [&](const Network &n) { return n.rssi < network.rssi; });
    s_networks.insert(weaker, network);
    if (s_networks.size() > MAX_NETWORKS) s_networks.pop_back();
}

/**
 * @brief 채널을 하나씩 검색하는 태스크
 *
 * 무선은 한 번에 한 채널만 쓸 수 있어, 검색하는 동안 SoftAP와 공유기 통신이 멈춥니다.
 * 모든 채널을 한 번에 검색하면 접속이 끊어지므로 채널마다 원래 채널로 돌아와 잠시 쉽니다.
 * 마지막의 5GHz 채널들은 레이더와 함께 쓰는 채널(DFS)이라 뒤에 둡니다.
 */
static void scan_task(void *) {
    static constexpr uint8_t CHANNELS[] = {1,  2,  3,  4,  5,  6,   7,   8,   9,   10,  11,  12,  13,
                                           36, 40, 44, 48, 149, 153, 157, 161, 165, 52,  56,  60,  64,
                                           100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144};
    int busy_retries = 20;
    for (size_t i = 0; i < sizeof(CHANNELS);) {
        wifi_scan_config_t cfg = {};
        cfg.channel = CHANNELS[i];
        cfg.scan_time.active.max = SCAN_CHANNEL_MS;
        cfg.scan_time.passive = SCAN_CHANNEL_MS;
        const esp_err_t err = esp_wifi_scan_start(&cfg, true);
        if (err == ESP_ERR_WIFI_STATE && busy_retries-- > 0) {
            vTaskDelay(pdMS_TO_TICKS(500));  // 공유기에 연결하는 중에는 검색할 수 없음
            continue;
        }
        if (err == ESP_OK) {
            wifi_ap_record_t ap;
            while (esp_wifi_scan_get_ap_record(&ap) == ESP_OK) add_network(ap);
            esp_wifi_clear_ap_list();
        } else {
            ESP_LOGD(TAG, "scan channel %d (%s)", CHANNELS[i], esp_err_to_name(err));
        }
        i++;
        if (s_ap_clients > 0 || s_connected) vTaskDelay(pdMS_TO_TICKS(SCAN_PAUSE_MS));
    }
    s_scanning = false;
    vTaskDelete(nullptr);
}

/** 이전 결과를 지우고 검색 태스크를 시작. exchange로 동시에 두 번 시작하는 것을 막음 */
void start_scan() {
    if (s_scanning.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lock(s_networks_mutex);
        s_networks.clear();
    }
    if (xTaskCreate(scan_task, "scan", 4096, nullptr, 3, nullptr) != pdPASS) s_scanning = false;
}

bool scan_result(std::vector<Network> &networks) {
    const bool running = s_scanning;  // 복사하기 전에 확인해야, 끝났다고 알릴 때의 목록이 완전함
    std::lock_guard<std::mutex> lock(s_networks_mutex);
    networks = s_networks;
    return running;
}

/** 검색에서 본 공유기이면 그 채널로 바로 연결해 시간을 줄임. 실제 연결은 타이머에서 시작 */
esp_err_t try_router(const char *ssid, const char *password) {
    if (s_attempt == Attempt::Connecting || s_attempt == Attempt::Connected || s_associated) return ESP_ERR_INVALID_STATE;
    esp_timer_stop(s_timer);
    uint8_t channel = 0;
    {
        std::lock_guard<std::mutex> lock(s_networks_mutex);
        for (const auto &network : s_networks) {
            if (strcmp(network.ssid, ssid) == 0) channel = network.channel;
        }
    }
    const esp_err_t err = set_router(ssid, password, channel);
    if (err != ESP_OK) return err;
    s_failures = 0;
    s_attempt = Attempt::Connecting;
    ESP_LOGI(TAG, "trying %s", ssid);
    start_timer(1);
    return ESP_OK;
}

Attempt attempt() { return s_attempt; }

}  // namespace wifi
