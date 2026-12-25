#include "network/settings_json.h"

#include <cstring>

static const char *const PARITY_NAMES[] = {"none", "even", "odd"};

static bool get_int(const cJSON *object, const char *name, uint32_t min, uint32_t max, uint32_t &value) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item)) return false;
    const double number = item->valuedouble;
    if (!(number >= min && number <= max) || number != (uint32_t)number) return false;
    value = (uint32_t)number;
    return true;
}

static const char *wifi_from_json(const cJSON *json, AppConfig &cfg) {
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    if (!cJSON_IsString(ssid) || strlen(ssid->valuestring) >= sizeof(cfg.sta_ssid)) return "ssid";

    const bool same_network = strcmp(ssid->valuestring, cfg.sta_ssid) == 0;
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(json, "password");
    if (password) {
        if (!cJSON_IsString(password)) return "password";
        const char *text = password->valuestring;
        const size_t len = strlen(text);
        // 64: raw key in hex
        const bool raw_key = len == 64 && strspn(text, "0123456789abcdefABCDEF") == 64;
        if (len != 0 && (len < 8 || len > 63) && !raw_key) return "password";
        strcpy(cfg.sta_password, text);
    } else if (!same_network) {
        cfg.sta_password[0] = '\0';  // do not send the old password to another network
    }
    strcpy(cfg.sta_ssid, ssid->valuestring);
    return nullptr;
}

static const char *channel_from_json(const cJSON *json, ChannelConfig &ch) {
    uint32_t value;
    if (!get_int(json, "baudrate", 300, 5000000, value)) return "baudrate";
    ch.baudrate = value;
    if (!get_int(json, "data_bits", 7, 8, value)) return "data_bits";
    ch.data_bits = value;
    if (!get_int(json, "stop_bits", 1, 2, value)) return "stop_bits";
    ch.stop_bits = value;
    if (!get_int(json, "tcp_port", 1, 65535, value) || value == 80) return "tcp_port";
    ch.tcp_port = value;

    const cJSON *parity = cJSON_GetObjectItemCaseSensitive(json, "parity");
    if (!cJSON_IsString(parity)) return "parity";
    for (int i = 0; i < 3; i++) {
        if (strcmp(parity->valuestring, PARITY_NAMES[i]) == 0) {
            ch.parity = (Parity)i;
            return nullptr;
        }
    }
    return "parity";
}

namespace settings_json {

cJSON *to_json(const AppConfig &cfg) {
    cJSON *root = cJSON_CreateObject();
    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddStringToObject(wifi, "ssid", cfg.sta_ssid);
    cJSON_AddBoolToObject(wifi, "has_password", cfg.sta_password[0] != '\0');
    cJSON *channels = cJSON_AddArrayToObject(root, "channels");
    for (const auto &ch : cfg.channel) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "baudrate", ch.baudrate);
        cJSON_AddNumberToObject(item, "data_bits", ch.data_bits);
        cJSON_AddStringToObject(item, "parity", PARITY_NAMES[(int)ch.parity]);
        cJSON_AddNumberToObject(item, "stop_bits", ch.stop_bits);
        cJSON_AddNumberToObject(item, "tcp_port", ch.tcp_port);
        cJSON_AddItemToArray(channels, item);
    }
    return root;
}

const char *from_json(const cJSON *json, AppConfig &cfg) {
    AppConfig updated = cfg;
    const char *error = wifi_from_json(cJSON_GetObjectItemCaseSensitive(json, "wifi"), updated);
    if (error) return error;

    const cJSON *channels = cJSON_GetObjectItemCaseSensitive(json, "channels");
    if (cJSON_GetArraySize(channels) != RS485_CHANNEL_COUNT) return "channels";
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
        error = channel_from_json(cJSON_GetArrayItem(channels, i), updated.channel[i]);
        if (error) return error;
    }
    if (updated.channel[0].tcp_port == updated.channel[1].tcp_port) return "same_port";

    cfg = updated;
    return nullptr;
}

}  // namespace settings_json
