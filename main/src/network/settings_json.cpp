/**
 * @file settings_json.cpp
 * @brief 설정의 JSON 변환과 입력 검사
 *
 * 각 xxx_from_json() 함수는 JSON의 한 부분을 확인해 설정에 넣고, 성공하면 nullptr, 실패하면 오류 코드를 돌려줍니다.
 * 오류 코드는 index.html의 ERRORS에서 문장으로 바뀝니다. 규칙을 바꾸면 scripts/web_preview.py도 함께 바꿔야 합니다.
 */
#include "network/settings_json.h"

#include <cstring>

/** 열거형의 JSON 이름. 아래 네 배열 모두 순서가 config.h의 열거형 값과 같아야 함 */
static const char *const PARITY_NAMES[] = {"none", "even", "odd"};
static const char *const FLOW_CONTROL_NAMES[] = {"none", "half", "full"};
static const char *const PROTOCOL_NAMES[] = {"none", "modbus"};
static const char *const WHEN_FULL_NAMES[] = {"reject", "replace"};

/**
 * @brief 정수 값을 읽음
 * @param object     값이 들어 있는 JSON 객체
 * @param name       항목 이름
 * @param min        최솟값
 * @param max        최댓값
 * @param[out] value 읽은 값. 항목이 없으면 바꾸지 않음
 * @return 숫자가 아니거나 정수가 아니거나 범위를 벗어나면 false. 항목이 없으면 true
 */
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

/**
 * @brief 이름으로 된 값(예: "even")을 열거형으로 읽음
 * @param object     값이 들어 있는 JSON 객체
 * @param name       항목 이름
 * @param names      허용하는 이름. 배열에서의 위치가 열거형 값이 됨
 * @param[out] value 읽은 값. 항목이 없으면 바꾸지 않음
 * @return 목록에 없는 이름이면 false. 항목이 없으면 true
 */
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

/**
 * @brief "wifi": 공유기의 이름과 비밀번호
 *
 * 페이지는 저장된 비밀번호를 받지 못하므로, 비밀번호를 바꾸지 않을 때는 password를 보내지 않습니다.
 * 이름이 그대로이면 저장된 비밀번호를 유지하고, 이름이 바뀌었으면 지웁니다.
 */
static const char *wifi_from_json(const cJSON *json, AppConfig &cfg) {
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    if (!cJSON_IsString(ssid) || strlen(ssid->valuestring) >= sizeof(cfg.sta_ssid)) return "ssid";

    const bool same_network = strcmp(ssid->valuestring, cfg.sta_ssid) == 0;
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(json, "password");
    if (password) {
        if (!cJSON_IsString(password)) return "password";
        const char *text = password->valuestring;
        const size_t len = strlen(text);
        // 64자는 16진수로 된 키
        const bool raw_key = len == 64 && strspn(text, "0123456789abcdefABCDEF") == 64;
        if (len != 0 && (len < 8 || len > 63) && !raw_key) return "password";
        strcpy(cfg.sta_password, text);
    } else if (!same_network) {
        cfg.sta_password[0] = '\0';  // 이전 비밀번호를 다른 공유기에 보내지 않음
    }
    strcpy(cfg.sta_ssid, ssid->valuestring);
    return nullptr;
}

/** "ap": SoftAP의 비밀번호와 항상 켜기. 각각 생략할 수 있음 */
static const char *ap_from_json(const cJSON *json, AppConfig &cfg) {
    if (!cJSON_IsObject(json)) return "ap";
    const cJSON *always = cJSON_GetObjectItemCaseSensitive(json, "always");
    if (always) {
        if (!cJSON_IsBool(always)) return "ap";
        cfg.ap_always = cJSON_IsTrue(always);
    }
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(json, "password");
    if (!password) return nullptr;
    if (!cJSON_IsString(password)) return "ap_password";
    const size_t len = strlen(password->valuestring);
    if (len < 8 || len >= sizeof(cfg.ap_password)) return "ap_password";  // WPA2의 제한
    strcpy(cfg.ap_password, password->valuestring);
    return nullptr;
}

/** "device": Host Name */
static const char *device_from_json(const cJSON *json, AppConfig &cfg) {
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "host_name"));
    if (!name || !config::is_valid_host_name(name)) return "host_name";
    strcpy(cfg.host_name, name);
    return nullptr;
}

/** "time": NTP 서버와 시간대. 서버 주소에 공백, '/', ':'이 있으면 URL을 잘못 넣은 것으로 보고 거부 */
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

/** "access": 허용 IP. 목록은 전체를 새 목록으로 바꿈. 사용하도록 켜면서 목록을 비울 수는 없음 */
static const char *access_from_json(const cJSON *json, IpFilter &filter) {
    if (!cJSON_IsObject(json)) return "access";
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(json, "enabled");
    if (enabled) {
        if (!cJSON_IsBool(enabled)) return "access";
        filter.enabled = cJSON_IsTrue(enabled);
    }
    const cJSON *allowed = cJSON_GetObjectItemCaseSensitive(json, "allowed");
    if (allowed) {
        if (!cJSON_IsArray(allowed) || cJSON_GetArraySize(allowed) > IpFilter::RANGES_MAX) return "allowed_ips";
        filter.count = 0;
        const cJSON *item;
        cJSON_ArrayForEach(item, allowed) {
            if (!cJSON_IsString(item) || !IpFilter::parse(item->valuestring, filter.ranges[filter.count])) return "allowed_ips";
            filter.count++;
        }
    }
    return filter.enabled && filter.count == 0 ? "allowed_empty" : nullptr;
}

/** "channels"의 항목 하나: 채널의 시리얼 설정과 TCP 설정. 오류 코드는 항목 이름과 같음 */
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
    if (!get_int(json, "keep_alive", 0, KEEP_ALIVE_MAX_S, ch.keep_alive)) return "keep_alive";
    if (!get_int(json, "tcp_timeout", 0, TCP_TIMEOUT_MAX_S, ch.tcp_timeout)) return "tcp_timeout";
    if (ch.protocol == Protocol::Modbus && ch.data_bits != 8) return "modbus_data_bits";
    return nullptr;
}

namespace settings_json {

/** 비밀번호는 passwords가 true일 때만 넣고, 평소에는 저장되어 있는지(has_password)만 알려 줌 */
cJSON *to_json(const AppConfig &cfg, bool passwords) {
    cJSON *root = cJSON_CreateObject();
    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddStringToObject(wifi, "ssid", cfg.sta_ssid);
    cJSON_AddBoolToObject(wifi, "has_password", cfg.sta_password[0] != '\0');
    cJSON *ap = cJSON_AddObjectToObject(root, "ap");
    cJSON_AddBoolToObject(ap, "always", cfg.ap_always);
    if (passwords) {
        cJSON_AddStringToObject(wifi, "password", cfg.sta_password);
        cJSON_AddStringToObject(ap, "password", cfg.ap_password);
    }
    cJSON_AddStringToObject(cJSON_AddObjectToObject(root, "device"), "host_name", cfg.host_name);
    cJSON *time = cJSON_AddObjectToObject(root, "time");
    cJSON_AddStringToObject(time, "ntp_server", cfg.ntp_server);
    cJSON_AddNumberToObject(time, "utc_offset", cfg.utc_offset);
    cJSON *access = cJSON_AddObjectToObject(root, "access");
    cJSON_AddBoolToObject(access, "enabled", cfg.ip_filter.enabled);
    cJSON *allowed = cJSON_AddArrayToObject(access, "allowed");
    for (int i = 0; i < cfg.ip_filter.count; i++) {
        char text[IpFilter::TEXT_SIZE];
        IpFilter::format(cfg.ip_filter.ranges[i], text);
        cJSON_AddItemToArray(allowed, cJSON_CreateString(text));
    }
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
        cJSON_AddNumberToObject(item, "keep_alive", ch.keep_alive);
        cJSON_AddNumberToObject(item, "tcp_timeout", ch.tcp_timeout);
        cJSON_AddItemToArray(channels, item);
    }
    return root;
}

/** 복사본에 반영한 뒤 모든 검사를 통과했을 때만 cfg에 옮기므로, 일부만 바뀌는 일이 없음 */
const char *from_json(const cJSON *json, AppConfig &cfg) {
    AppConfig updated = cfg;
    const cJSON *wifi = cJSON_GetObjectItemCaseSensitive(json, "wifi");
    const cJSON *channels = cJSON_GetObjectItemCaseSensitive(json, "channels");
    const cJSON *ap = cJSON_GetObjectItemCaseSensitive(json, "ap");
    const cJSON *time = cJSON_GetObjectItemCaseSensitive(json, "time");
    const cJSON *access = cJSON_GetObjectItemCaseSensitive(json, "access");
    const cJSON *device = cJSON_GetObjectItemCaseSensitive(json, "device");
    if (!wifi && !ap && !device && !time && !access && !channels) return "json";

    const char *error = wifi ? wifi_from_json(wifi, updated) : nullptr;
    if (!error && ap) error = ap_from_json(ap, updated);
    if (!error && device) error = device_from_json(device, updated);
    if (!error && time) error = time_from_json(time, updated);
    if (!error && access) error = access_from_json(access, updated.ip_filter);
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
