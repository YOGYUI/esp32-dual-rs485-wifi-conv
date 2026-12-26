#include "network/settings_json.h"

#include <cstring>

static const char *const PARITY_NAMES[] = {"none", "even", "odd"};
static const char *const FLOW_CONTROL_NAMES[] = {"none", "half", "full"};
static const char *const PROTOCOL_NAMES[] = {"none", "modbus"};
static const char *const WHEN_FULL_NAMES[] = {"reject", "replace"};

// Both return false for an invalid value, a missing one is left unchanged
template <typename T>
static bool get_int(const cJSON *object, const char *name, int32_t min, int32_t max, T &value) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!item) return true;
    if (!cJSON_IsNumber(item)) return false;
    const double number = item->valuedouble;
    if (!(number >= min && number <= max) || number != (int32_t)number) return false;
    value = (T)number;
    return true;
}

template <typename T, size_t N>
static bool get_name(const cJSON *object, const char *name, const char *const (&names)[N], T &value) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!item) return true;
    if (!cJSON_IsString(item)) return false;
    for (size_t i = 0; i < N; i++) {
        if (strcmp(item->valuestring, names[i]) == 0) {
            value = (T)i;
            return true;
        }
    }
    return false;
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

static const char *ap_from_json(const cJSON *json, AppConfig &cfg) {
    const char *password = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "password"));
    if (!password) return "ap_password";
    const size_t len = strlen(password);
    if (len < 8 || len >= sizeof(cfg.ap_password)) return "ap_password";  // limits of WPA2
    strcpy(cfg.ap_password, password);
    return nullptr;
}

static const char *time_from_json(const cJSON *json, AppConfig &cfg) {
    if (!cJSON_IsObject(json)) return "time";
    const cJSON *server = cJSON_GetObjectItemCaseSensitive(json, "ntp_server");
    if (server) {
        const char *text = cJSON_GetStringValue(server);
        if (!text || strlen(text) >= sizeof(cfg.ntp_server) || strpbrk(text, " /:")) return "ntp_server";
        strcpy(cfg.ntp_server, text);
    }
    return get_int(json, "utc_offset", -12 * 60, 14 * 60, cfg.utc_offset) ? nullptr : "utc_offset";
}

static const char *channel_from_json(const cJSON *json, ChannelConfig &ch) {
    if (!cJSON_IsObject(json)) return "channels";
    if (!get_int(json, "baudrate", 300, 5000000, ch.baudrate)) return "baudrate";
    if (!get_int(json, "data_bits", 7, 8, ch.data_bits)) return "data_bits";
    if (!get_name(json, "parity", PARITY_NAMES, ch.parity)) return "parity";
    if (!get_int(json, "stop_bits", 1, 2, ch.stop_bits)) return "stop_bits";
    if (!get_int(json, "buffer_size", BUFFER_SIZE_MIN, BUFFER_SIZE_MAX, ch.buffer_size)) return "buffer_size";
    if (!get_int(json, "gap_time", 0, GAP_TIME_MAX_MS, ch.gap_time)) return "gap_time";
    if (!get_name(json, "flow_control", FLOW_CONTROL_NAMES, ch.flow_control)) return "flow_control";
    if (!get_name(json, "protocol", PROTOCOL_NAMES, ch.protocol)) return "protocol";
    if (!get_int(json, "tcp_port", 1, 65535, ch.tcp_port) || ch.tcp_port == 80) return "tcp_port";
    if (!get_int(json, "max_clients", 1, TCP_CLIENTS_MAX, ch.max_clients)) return "max_clients";
    if (!get_name(json, "when_full", WHEN_FULL_NAMES, ch.when_full)) return "when_full";
    if (ch.protocol == Protocol::Modbus && ch.data_bits != 8) return "modbus_data_bits";
    return nullptr;
}

namespace settings_json {

cJSON *to_json(const AppConfig &cfg, bool passwords) {
    cJSON *root = cJSON_CreateObject();
    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddStringToObject(wifi, "ssid", cfg.sta_ssid);
    cJSON_AddBoolToObject(wifi, "has_password", cfg.sta_password[0] != '\0');
    if (passwords) {
        cJSON_AddStringToObject(wifi, "password", cfg.sta_password);
        cJSON_AddStringToObject(cJSON_AddObjectToObject(root, "ap"), "password", cfg.ap_password);
    }
    cJSON *time = cJSON_AddObjectToObject(root, "time");
    cJSON_AddStringToObject(time, "ntp_server", cfg.ntp_server);
    cJSON_AddNumberToObject(time, "utc_offset", cfg.utc_offset);
    cJSON *channels = cJSON_AddArrayToObject(root, "channels");
    for (const auto &ch : cfg.channel) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "baudrate", ch.baudrate);
        cJSON_AddNumberToObject(item, "data_bits", ch.data_bits);
        cJSON_AddStringToObject(item, "parity", PARITY_NAMES[(int)ch.parity]);
        cJSON_AddNumberToObject(item, "stop_bits", ch.stop_bits);
        cJSON_AddNumberToObject(item, "buffer_size", ch.buffer_size);
        cJSON_AddNumberToObject(item, "gap_time", ch.gap_time);
        cJSON_AddStringToObject(item, "flow_control", FLOW_CONTROL_NAMES[(int)ch.flow_control]);
        cJSON_AddStringToObject(item, "protocol", PROTOCOL_NAMES[(int)ch.protocol]);
        cJSON_AddNumberToObject(item, "tcp_port", ch.tcp_port);
        cJSON_AddNumberToObject(item, "max_clients", ch.max_clients);
        cJSON_AddStringToObject(item, "when_full", WHEN_FULL_NAMES[(int)ch.when_full]);
        cJSON_AddItemToArray(channels, item);
    }
    return root;
}

const char *from_json(const cJSON *json, AppConfig &cfg) {
    AppConfig updated = cfg;
    const cJSON *wifi = cJSON_GetObjectItemCaseSensitive(json, "wifi");
    const cJSON *channels = cJSON_GetObjectItemCaseSensitive(json, "channels");
    const cJSON *ap = cJSON_GetObjectItemCaseSensitive(json, "ap");
    const cJSON *time = cJSON_GetObjectItemCaseSensitive(json, "time");
    if (!wifi && !ap && !time && !channels) return "json";

    const char *error = wifi ? wifi_from_json(wifi, updated) : nullptr;
    if (!error && ap) error = ap_from_json(ap, updated);
    if (!error && time) error = time_from_json(time, updated);
    if (error) return error;
    if (channels) {
        if (!cJSON_IsArray(channels) || cJSON_GetArraySize(channels) != RS485_CHANNEL_COUNT) return "channels";
        for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
            error = channel_from_json(cJSON_GetArrayItem(channels, i), updated.channel[i]);
            if (error) return error;
        }
    }
    if (updated.channel[0].tcp_port == updated.channel[1].tcp_port) return "same_port";

    cfg = updated;
    return nullptr;
}

}  // namespace settings_json
