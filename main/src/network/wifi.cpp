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
#include "mdns.h"
#include "peripheral/led.h"

static const char *TAG = "wifi";

static constexpr int FAILURES_BEFORE_AP = 5;
static constexpr int FAILURES_OF_ATTEMPT = 2;
static constexpr uint32_t RETRY_MS = 2000;
static constexpr uint32_t RETRY_AP_MS = 15000;
// Connecting interrupts the SoftAP for seconds, leave time to change the settings
static constexpr uint32_t RETRY_AP_IN_USE_MS = 300000;
static constexpr uint32_t DHCP_TIMEOUT_MS = 20000;

static constexpr uint32_t SCAN_CHANNEL_MS = 120;  // longer than the usual beacon interval
static constexpr uint32_t SCAN_PAUSE_MS = 150;
static constexpr size_t MAX_NETWORKS = 20;

static esp_timer_handle_t s_timer;
static std::atomic<bool> s_associated{false};
static std::atomic<bool> s_connected{false};
static std::atomic<bool> s_scanning{false};
static std::atomic<bool> s_ap_active{false};
static std::atomic<int> s_ap_clients{0};
static std::atomic<int> s_failures{0};
static std::atomic<wifi::Attempt> s_attempt{wifi::Attempt::None};
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static bool s_provisioned;
static char s_device_name[33];
static char s_host_name[33];
static std::mutex s_networks_mutex;
static std::vector<wifi::Network> s_networks;

static void start_timer(uint32_t ms) {
    esp_timer_stop(s_timer);
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(s_timer, ms * 1000ULL));
}

static void on_timer(void *) {
    if (s_associated) {
        ESP_LOGW(TAG, "no IP address from the router");
        esp_wifi_disconnect();  // continues in WIFI_EVENT_STA_DISCONNECTED
    } else if (s_scanning || esp_wifi_connect() != ESP_OK) {
        start_timer(RETRY_MS);  // no event will follow
    }
}

static void set_ap(bool enable) {
    if (enable == s_ap_active) return;
    esp_err_t err = esp_wifi_set_mode(enable ? WIFI_MODE_APSTA : WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "can not %s SoftAP (%s)", enable ? "start" : "stop", esp_err_to_name(err));
        return;
    }
    s_ap_active = enable;
    s_ap_clients = 0;
    ESP_LOGI(TAG, "SoftAP %s", enable ? "started" : "stopped");
}

static void start_retry_timer() {
    start_timer(!s_ap_active ? RETRY_MS : s_ap_clients > 0 ? RETRY_AP_IN_USE_MS : RETRY_AP_MS);
}

static void on_disconnected(const wifi_event_sta_disconnected_t *event) {
    s_associated = false;
    s_connected = false;
    s_failures++;
    ESP_LOGW(TAG, "disconnected (reason %d, failures %d)", event->reason, s_failures.load());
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
    led::set_status(s_ap_active ? LedStatus::AccessPoint : LedStatus::Connecting);
    start_retry_timer();
}

// Someone joined or left the SoftAP while waiting for the next try
static void on_ap_clients_changed() {
    if (s_failures > 0 && !s_associated && s_attempt != wifi::Attempt::Connecting) start_retry_timer();
}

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

static void on_ip_event(void *, esp_event_base_t, int32_t id, void *data) {
    if (id == IP_EVENT_STA_GOT_IP) {
        esp_timer_stop(s_timer);
        s_failures = 0;
        s_connected = true;
        if (s_attempt == wifi::Attempt::Connecting) s_attempt = wifi::Attempt::Connected;
        ESP_LOGI(TAG, "connected, IP " IPSTR, IP2STR(&((const ip_event_got_ip_t *)data)->ip_info.ip));
        set_ap(false);
        led::set_status(LedStatus::Connected);
    } else if (id == IP_EVENT_STA_LOST_IP && s_associated) {
        s_connected = false;
        led::set_status(LedStatus::Connecting);
        start_timer(DHCP_TIMEOUT_MS);
    }
}

static void make_names() {
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    snprintf(s_device_name, sizeof(s_device_name), "%.26s%02X%02X%02X", CONFIG_APP_AP_SSID_PREFIX, mac[3], mac[4],
             mac[5]);
    for (size_t i = 0; s_device_name[i]; i++) {
        const unsigned char c = s_device_name[i];
        s_host_name[i] = isalnum(c) ? tolower(c) : '-';
    }
}

static void start_mdns() {
    esp_err_t err = mdns_init();
    if (err == ESP_OK) err = mdns_hostname_set(s_host_name);
    if (err == ESP_OK) err = mdns_service_add(s_device_name, "_http", "_tcp", 80, nullptr, 0);
    if (err != ESP_OK) ESP_LOGE(TAG, "mDNS (%s)", esp_err_to_name(err));
}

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

// channel: where the router was seen, 0 if unknown
static esp_err_t set_router(const char *ssid, const char *password, uint8_t channel = 0) {
    wifi_config_t cfg = {};
    // Neither field needs to be null terminated at full length
    memcpy(cfg.sta.ssid, ssid, strnlen(ssid, sizeof(cfg.sta.ssid)));
    memcpy(cfg.sta.password, password, strnlen(password, sizeof(cfg.sta.password)));
    cfg.sta.scan_method = channel ? WIFI_FAST_SCAN : WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.channel = channel;
    return esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

namespace wifi {

esp_err_t begin(const AppConfig &app) {
    const bool provisioned = app.sta_ssid[0] != '\0';
    s_provisioned = provisioned;
    make_names();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_netif_set_hostname(s_sta_netif, s_host_name));
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));  // settings are kept in config

    esp_timer_create_args_t timer = {};
    timer.callback = on_timer;
    timer.name = "wifi";
    ESP_ERROR_CHECK(esp_timer_create(&timer, &s_timer));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, nullptr));

    start_mdns();

    // Configure both interfaces first, so that the SoftAP never runs with driver defaults
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    wifi_config_t ap = make_ap_config(app.ap_password);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    if (provisioned) {
        ESP_ERROR_CHECK(set_router(app.sta_ssid, app.sta_password));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }
    s_ap_active = !provisioned;

    ESP_ERROR_CHECK(esp_wifi_start());
    // For the scan before connecting, the default is 360 ms for each of the 5 GHz channels
    wifi_scan_default_params_t scan = {};
    scan.scan_time.active.max = SCAN_CHANNEL_MS;
    scan.scan_time.passive = SCAN_CHANNEL_MS;
    scan.home_chan_dwell_time = WIFI_SCAN_HOME_CHANNEL_DWELL_DEFAULT_TIME;
    ESP_ERROR_CHECK(esp_wifi_set_scan_parameters(&scan));
    // Low latency, but Bluetooth runs without a router and requires modem sleep
    ESP_ERROR_CHECK(esp_wifi_set_ps(provisioned ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM));

    if (provisioned) {
        ESP_LOGI(TAG, "connecting to %s", app.sta_ssid);
        led::set_status(LedStatus::Connecting);
        return esp_wifi_connect();
    }
    ESP_LOGI(TAG, "no router configured, SoftAP %s", s_device_name);
    led::set_status(LedStatus::AccessPoint);
    return ESP_OK;
}

const char *device_name() { return s_device_name; }

const char *host_name() { return s_host_name; }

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

void reconnect() {
    if (!s_provisioned) return;
    ESP_LOGI(TAG, "reconnecting");
    if (s_associated) {
        esp_wifi_disconnect();  // continues in WIFI_EVENT_STA_DISCONNECTED
    } else {
        start_timer(1);
    }
}

static void add_network(const wifi_ap_record_t &ap) {
    if (ap.ssid[0] == '\0') return;  // hidden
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

// The SoftAP is silent while the radio is on another channel. Scanning all channels
// at once disconnects its clients, so return to the SoftAP after every channel.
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
            vTaskDelay(pdMS_TO_TICKS(500));  // connecting to the router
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

void start_scan() {
    if (s_scanning.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lock(s_networks_mutex);
        s_networks.clear();
    }
    if (xTaskCreate(scan_task, "scan", 4096, nullptr, 3, nullptr) != pdPASS) s_scanning = false;
}

bool scan_result(std::vector<Network> &networks) {
    const bool running = s_scanning;  // before the copy, so that the last result is complete
    std::lock_guard<std::mutex> lock(s_networks_mutex);
    networks = s_networks;
    return running;
}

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
