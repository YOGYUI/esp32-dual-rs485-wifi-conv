/**
 * @file config.cpp
 * @brief 설정의 기본값, 검사, NVS 저장
 *
 * 값마다 NVS 키를 하나씩 사용합니다. 새 설정을 추가해도 이미 저장된 설정은 그대로 남고, 없는 키는 기본값이 됩니다.
 * 키 이름은 15자를 넘을 수 없고, 이름을 바꾸면 저장된 값을 잃습니다.
 *
 * 공통 키: sta_ssid, sta_pass, ap_pass, ap_always, host_name, ntp_server, utc_offset, ip_filter, ip_ranges
 * 채널 키: ch1_ 또는 ch2_ + baud, data, parity, stop, port, clients, full, alive, timeout, buffer, gap, flow, proto
 */
#include "system/config.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config";
static const char *NAMESPACE = "app";  ///< NVS 영역 이름. 관리자 계정도 같은 영역을 사용

namespace config {

esp_err_t init() {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "erasing NVS (%s)", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) err = nvs_flash_init();
    }
    return err;
}

/**
 * @brief 기본 설정
 *
 * 채널의 기본값은 ChannelConfig에 선언된 순서대로 적혀 있습니다: 통신 속도, 데이터 비트, 패리티, 정지 비트, 포트(아래에서 지정),
 * 최대 클라이언트, 초과 시 처리, Keep Alive, Timeout, Buffer Size, Gap Time, Flow Control, Protocol.
 * 구조체의 순서를 바꾸면 여기도 함께 바꿔야 합니다.
 */
AppConfig defaults() {
    AppConfig cfg = {};
    strlcpy(cfg.sta_ssid, CONFIG_APP_DEFAULT_STA_SSID, sizeof(cfg.sta_ssid));
    strlcpy(cfg.sta_password, CONFIG_APP_DEFAULT_STA_PASSWORD, sizeof(cfg.sta_password));
    strlcpy(cfg.ap_password, CONFIG_APP_AP_PASSWORD, sizeof(cfg.ap_password));
    strlcpy(cfg.ntp_server, "pool.ntp.org", sizeof(cfg.ntp_server));
    cfg.utc_offset = 9 * 60;  // 한국 (UTC+9)
    for (auto &ch : cfg.channel) {
        ch = {CONFIG_APP_DEFAULT_BAUDRATE, 8, Parity::None, 1, 0, 3, WhenFull::Reject, 30, 0, 512, 0, FlowControl::Half, Protocol::None};
    }
    cfg.channel[0].tcp_port = CONFIG_APP_CH1_DEFAULT_PORT;
    cfg.channel[1].tcp_port = CONFIG_APP_CH2_DEFAULT_PORT;
    return cfg;
}

bool is_valid_host_name(const char *name) {
    const size_t len = strlen(name);
    if (len == 0) return true;
    if (len >= sizeof(AppConfig::host_name) || name[0] == '-' || name[len - 1] == '-') return false;
    for (size_t i = 0; i < len; i++) {
        if (!isalnum((unsigned char)name[i]) && name[i] != '-') return false;
    }
    return true;
}

/**
 * @brief 저장하거나 사용해도 되는 값인지 확인
 *
 * settings_json.cpp도 같은 범위를 확인해 어느 값이 틀렸는지 알려 줍니다. 여기서는 마지막 안전장치로 다시 확인합니다.
 */
bool is_valid(const AppConfig &cfg) {
    if (!is_valid_host_name(cfg.host_name)) return false;
    for (const auto &ch : cfg.channel) {
        if (ch.baudrate < 300 || ch.baudrate > 5000000) return false;
        if (ch.data_bits != 7 && ch.data_bits != 8) return false;
        if (ch.parity > Parity::Odd) return false;
        if (ch.stop_bits != 1 && ch.stop_bits != 2) return false;
        if (ch.max_clients < 1 || ch.max_clients > TCP_CLIENTS_MAX || ch.when_full > WhenFull::Replace) return false;
        if (ch.keep_alive > KEEP_ALIVE_MAX_S || ch.tcp_timeout > TCP_TIMEOUT_MAX_S) return false;
        if (ch.buffer_size < BUFFER_SIZE_MIN || ch.buffer_size > BUFFER_SIZE_MAX) return false;
        if (ch.gap_time > GAP_TIME_MAX_MS) return false;
        if (ch.flow_control > FlowControl::Full || ch.protocol > Protocol::Modbus) return false;
        if (ch.protocol == Protocol::Modbus && ch.data_bits != 8) return false;
        if (ch.tcp_port == 0 || ch.tcp_port == 80) return false;  // 80은 웹 서버가 사용
    }
    return cfg.channel[0].tcp_port != cfg.channel[1].tcp_port;
}

/** @brief 채널별 NVS 키를 만듦. 예: 채널 0의 "baud" -> "ch1_baud" */
static void channel_key(char (&key)[NVS_KEY_NAME_MAX_SIZE], int channel, const char *name) {
    snprintf(key, sizeof(key), "ch%d_%s", channel + 1, name);
}

/**
 * @brief 저장된 설정을 읽음
 *
 * 기본값으로 채워 둔 구조체에 저장된 값을 덮어씁니다. nvs_get 함수는 키가 없으면 값을 바꾸지 않으므로 기본값이 남습니다.
 * 열거형은 숫자로 읽은 뒤 변환하고, 범위는 마지막에 is_valid()로 확인합니다.
 */
AppConfig load() {
    const AppConfig fallback = defaults();
    AppConfig cfg = fallback;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        if (err != ESP_ERR_NVS_NOT_FOUND) ESP_LOGE(TAG, "can not open NVS (%s)", esp_err_to_name(err));
        return cfg;
    }

    size_t size = sizeof(cfg.sta_ssid);
    if (nvs_get_str(nvs, "sta_ssid", cfg.sta_ssid, &size) == ESP_OK) {
        // 저장된 공유기 이름에 기본 비밀번호를 섞어 쓰지 않음
        size = sizeof(cfg.sta_password);
        if (nvs_get_str(nvs, "sta_pass", cfg.sta_password, &size) != ESP_OK) cfg.sta_password[0] = '\0';
    }

    size = sizeof(cfg.ap_password);
    if (nvs_get_str(nvs, "ap_pass", cfg.ap_password, &size) != ESP_OK || strlen(cfg.ap_password) < 8) {
        strcpy(cfg.ap_password, fallback.ap_password);
    }

    uint8_t always = cfg.ap_always;
    nvs_get_u8(nvs, "ap_always", &always);
    cfg.ap_always = always != 0;

    size = sizeof(cfg.host_name);
    if (nvs_get_str(nvs, "host_name", cfg.host_name, &size) != ESP_OK || !is_valid_host_name(cfg.host_name)) {
        cfg.host_name[0] = '\0';
    }

    size = sizeof(cfg.ntp_server);
    if (nvs_get_str(nvs, "ntp_server", cfg.ntp_server, &size) != ESP_OK) strcpy(cfg.ntp_server, fallback.ntp_server);
    nvs_get_i16(nvs, "utc_offset", &cfg.utc_offset);

    uint8_t filter = 0;
    nvs_get_u8(nvs, "ip_filter", &filter);
    cfg.ip_filter.enabled = filter != 0;
    size = sizeof(cfg.ip_filter.ranges);
    if (nvs_get_blob(nvs, "ip_ranges", cfg.ip_filter.ranges, &size) == ESP_OK) {
        cfg.ip_filter.count = size / sizeof(IpFilter::Range);
    }

    char key[NVS_KEY_NAME_MAX_SIZE];
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
        ChannelConfig &ch = cfg.channel[i];
        uint8_t parity = (uint8_t)ch.parity;
        channel_key(key, i, "baud");
        nvs_get_u32(nvs, key, &ch.baudrate);
        channel_key(key, i, "data");
        nvs_get_u8(nvs, key, &ch.data_bits);
        channel_key(key, i, "parity");
        nvs_get_u8(nvs, key, &parity);
        ch.parity = (Parity)parity;
        channel_key(key, i, "stop");
        nvs_get_u8(nvs, key, &ch.stop_bits);
        channel_key(key, i, "port");
        nvs_get_u16(nvs, key, &ch.tcp_port);
        channel_key(key, i, "clients");
        nvs_get_u8(nvs, key, &ch.max_clients);
        uint8_t when_full = (uint8_t)ch.when_full;
        channel_key(key, i, "full");
        nvs_get_u8(nvs, key, &when_full);
        ch.when_full = (WhenFull)when_full;
        channel_key(key, i, "alive");
        nvs_get_u16(nvs, key, &ch.keep_alive);
        channel_key(key, i, "timeout");
        nvs_get_u16(nvs, key, &ch.tcp_timeout);
        channel_key(key, i, "buffer");
        nvs_get_u16(nvs, key, &ch.buffer_size);
        channel_key(key, i, "gap");
        nvs_get_u16(nvs, key, &ch.gap_time);
        uint8_t flow = (uint8_t)ch.flow_control;
        channel_key(key, i, "flow");
        nvs_get_u8(nvs, key, &flow);
        ch.flow_control = (FlowControl)flow;
        uint8_t protocol = (uint8_t)ch.protocol;
        channel_key(key, i, "proto");
        nvs_get_u8(nvs, key, &protocol);
        ch.protocol = (Protocol)protocol;
    }
    nvs_close(nvs);

    if (!is_valid(cfg)) {
        ESP_LOGE(TAG, "stored channel settings are invalid, using defaults");
        memcpy(cfg.channel, fallback.channel, sizeof(cfg.channel));
    }
    return cfg;
}

/**
 * @brief 모든 값을 NVS에 기록하고 확정(commit)
 *
 * 값이 이전과 같으면 NVS가 플래시에 다시 쓰지 않습니다. 하나라도 실패하면 바로 오류를 돌려줍니다.
 */
static esp_err_t write_all(nvs_handle_t nvs, const AppConfig &cfg) {
    esp_err_t err;
    if ((err = nvs_set_str(nvs, "sta_ssid", cfg.sta_ssid)) != ESP_OK) return err;
    if ((err = nvs_set_str(nvs, "sta_pass", cfg.sta_password)) != ESP_OK) return err;
    // 기본 비밀번호는 저장하지 않음. 펌웨어의 기본값이 바뀌면 따라가도록 함
    if (strcmp(cfg.ap_password, CONFIG_APP_AP_PASSWORD) == 0) {
        err = nvs_erase_key(nvs, "ap_pass");
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    } else if ((err = nvs_set_str(nvs, "ap_pass", cfg.ap_password)) != ESP_OK) {
        return err;
    }
    if ((err = nvs_set_u8(nvs, "ap_always", cfg.ap_always)) != ESP_OK) return err;
    if ((err = nvs_set_str(nvs, "host_name", cfg.host_name)) != ESP_OK) return err;
    if ((err = nvs_set_str(nvs, "ntp_server", cfg.ntp_server)) != ESP_OK) return err;
    if ((err = nvs_set_i16(nvs, "utc_offset", cfg.utc_offset)) != ESP_OK) return err;
    // 목록을 먼저 저장. 도중에 전원이 꺼져도 "사용"만 켜져 아무도 접속하지 못하는 일이 없게 함
    if (cfg.ip_filter.count == 0) {
        err = nvs_erase_key(nvs, "ip_ranges");
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    } else if ((err = nvs_set_blob(nvs, "ip_ranges", cfg.ip_filter.ranges,
                                   cfg.ip_filter.count * sizeof(IpFilter::Range))) != ESP_OK) {
        return err;
    }
    if ((err = nvs_set_u8(nvs, "ip_filter", cfg.ip_filter.enabled)) != ESP_OK) return err;

    char key[NVS_KEY_NAME_MAX_SIZE];
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
        const ChannelConfig &ch = cfg.channel[i];
        channel_key(key, i, "baud");
        if ((err = nvs_set_u32(nvs, key, ch.baudrate)) != ESP_OK) return err;
        channel_key(key, i, "data");
        if ((err = nvs_set_u8(nvs, key, ch.data_bits)) != ESP_OK) return err;
        channel_key(key, i, "parity");
        if ((err = nvs_set_u8(nvs, key, (uint8_t)ch.parity)) != ESP_OK) return err;
        channel_key(key, i, "stop");
        if ((err = nvs_set_u8(nvs, key, ch.stop_bits)) != ESP_OK) return err;
        channel_key(key, i, "port");
        if ((err = nvs_set_u16(nvs, key, ch.tcp_port)) != ESP_OK) return err;
        channel_key(key, i, "clients");
        if ((err = nvs_set_u8(nvs, key, ch.max_clients)) != ESP_OK) return err;
        channel_key(key, i, "full");
        if ((err = nvs_set_u8(nvs, key, (uint8_t)ch.when_full)) != ESP_OK) return err;
        channel_key(key, i, "alive");
        if ((err = nvs_set_u16(nvs, key, ch.keep_alive)) != ESP_OK) return err;
        channel_key(key, i, "timeout");
        if ((err = nvs_set_u16(nvs, key, ch.tcp_timeout)) != ESP_OK) return err;
        channel_key(key, i, "buffer");
        if ((err = nvs_set_u16(nvs, key, ch.buffer_size)) != ESP_OK) return err;
        channel_key(key, i, "gap");
        if ((err = nvs_set_u16(nvs, key, ch.gap_time)) != ESP_OK) return err;
        channel_key(key, i, "flow");
        if ((err = nvs_set_u8(nvs, key, (uint8_t)ch.flow_control)) != ESP_OK) return err;
        channel_key(key, i, "proto");
        if ((err = nvs_set_u8(nvs, key, (uint8_t)ch.protocol)) != ESP_OK) return err;
    }
    return nvs_commit(nvs);
}

/** 값을 확인한 뒤 NVS를 열어 기록 */
esp_err_t save(const AppConfig &cfg) {
    if (!is_valid(cfg)) return ESP_ERR_INVALID_ARG;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = write_all(nvs, cfg);
    nvs_close(nvs);
    return err;
}

/** NVS의 "app" 영역만 지움. 관리자 계정도 이 영역에 있음 */
esp_err_t reset() {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_erase_all(nvs);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

}  // namespace config
