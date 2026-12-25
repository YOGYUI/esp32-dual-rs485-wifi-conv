#include "system/config.h"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config";
static const char *NAMESPACE = "app";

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

AppConfig defaults() {
    AppConfig cfg = {};
    strlcpy(cfg.sta_ssid, CONFIG_APP_DEFAULT_STA_SSID, sizeof(cfg.sta_ssid));
    strlcpy(cfg.sta_password, CONFIG_APP_DEFAULT_STA_PASSWORD, sizeof(cfg.sta_password));
    for (auto &ch : cfg.channel) {
        ch = {CONFIG_APP_DEFAULT_BAUDRATE, 8, Parity::None, 1, 0};
    }
    cfg.channel[0].tcp_port = CONFIG_APP_CH1_DEFAULT_PORT;
    cfg.channel[1].tcp_port = CONFIG_APP_CH2_DEFAULT_PORT;
    return cfg;
}

bool is_valid(const AppConfig &cfg) {
    for (const auto &ch : cfg.channel) {
        if (ch.baudrate < 300 || ch.baudrate > 5000000) return false;
        if (ch.data_bits != 7 && ch.data_bits != 8) return false;
        if (ch.parity > Parity::Odd) return false;
        if (ch.stop_bits != 1 && ch.stop_bits != 2) return false;
        if (ch.tcp_port == 0 || ch.tcp_port == 80) return false;  // 80: web server
    }
    return cfg.channel[0].tcp_port != cfg.channel[1].tcp_port;
}

// One key per value, so that values can be added without losing stored settings
static void channel_key(char (&key)[NVS_KEY_NAME_MAX_SIZE], int channel, const char *name) {
    snprintf(key, sizeof(key), "ch%d_%s", channel + 1, name);
}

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
        // never combine a stored SSID with the default password
        size = sizeof(cfg.sta_password);
        if (nvs_get_str(nvs, "sta_pass", cfg.sta_password, &size) != ESP_OK) cfg.sta_password[0] = '\0';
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
    }
    nvs_close(nvs);

    if (!is_valid(cfg)) {
        ESP_LOGE(TAG, "stored channel settings are invalid, using defaults");
        memcpy(cfg.channel, fallback.channel, sizeof(cfg.channel));
    }
    return cfg;
}

static esp_err_t write_all(nvs_handle_t nvs, const AppConfig &cfg) {
    esp_err_t err;
    if ((err = nvs_set_str(nvs, "sta_ssid", cfg.sta_ssid)) != ESP_OK) return err;
    if ((err = nvs_set_str(nvs, "sta_pass", cfg.sta_password)) != ESP_OK) return err;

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
    }
    return nvs_commit(nvs);
}

esp_err_t save(const AppConfig &cfg) {
    if (!is_valid(cfg)) return ESP_ERR_INVALID_ARG;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = write_all(nvs, cfg);
    nvs_close(nvs);
    return err;
}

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
