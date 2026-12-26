/**
 * @file session.cpp
 * @brief 로그인 세션의 구현
 *
 * 세션은 다시 시작해도 지워지지 않는 RTC 메모리에 둡니다. 설정을 저장해 보드가 다시 시작해도 로그인이 유지됩니다.
 */
#include "network/session.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "esp_attr.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/constant_time.h"

/** 동시에 로그인할 수 있는 수 */
static constexpr int SESSION_COUNT = 4;
/** 사용하지 않으면 만료되는 시간 (초) */
static constexpr uint32_t EXPIRE_S = 60 * 60;
/** RTC 메모리의 내용이 유효하다는 표시 */
static constexpr uint32_t MAGIC = 0x53455331;

/** 세션 하나 */
struct Session {
    char token[session::TOKEN_SIZE];  ///< 토큰. 비어 있으면 빈 자리
    uint32_t last_used;                ///< 마지막으로 사용한 시각 (부팅 후 초)
};

// 부팅할 때 지워지지 않는 변수. 전원을 처음 켜면 임의의 값이 들어 있음
static RTC_NOINIT_ATTR uint32_t s_magic;
static RTC_NOINIT_ATTR Session s_sessions[SESSION_COUNT];

/** 부팅한 뒤 지난 시간 (초) */
static uint32_t now() { return (uint32_t)(esp_timer_get_time() / 1000000); }

/**
 * @brief 토큰에 해당하는 세션을 찾음. 만료된 세션은 이때 지움
 * @return 없으면 nullptr
 */
static Session *find(const char *token) {
    if (strlen(token) != session::TOKEN_SIZE - 1) return nullptr;
    for (auto &item : s_sessions) {
        if (item.token[0] == '\0') continue;
        if (now() - item.last_used > EXPIRE_S) {
            item.token[0] = '\0';
        } else if (mbedtls_ct_memcmp(item.token, token, session::TOKEN_SIZE) == 0) {
            return &item;
        }
    }
    return nullptr;
}

namespace session {

/**
 * @brief 이전 세션을 유지할지 결정
 *
 * 소프트웨어가 다시 시작한 경우(ESP_RST_SW)에만 유지합니다. 오류로 다시 시작했으면 메모리를 믿을 수 없으므로 모두 지웁니다.
 * 유지할 때는 시계가 0부터 다시 시작하므로 마지막 사용 시각을 지금으로 맞춥니다.
 */
void init() {
    if (esp_reset_reason() != ESP_RST_SW || s_magic != MAGIC) remove_all();
    s_magic = MAGIC;
    for (auto &item : s_sessions) item.last_used = now();
}

/** 하드웨어 난수로 토큰을 만들어 빈 자리에 저장 */
void create(char (&token)[TOKEN_SIZE]) {
    uint8_t random[(TOKEN_SIZE - 1) / 2];
    esp_fill_random(random, sizeof(random));
    for (size_t i = 0; i < sizeof(random); i++) snprintf(token + 2 * i, 3, "%02x", random[i]);

    // 빈 자리가 없으면 가장 오래 사용하지 않은 세션을 대신함
    Session *slot = &s_sessions[0];
    for (auto &item : s_sessions) {
        if (item.token[0] == '\0') {
            slot = &item;
            break;
        }
        if (item.last_used < slot->last_used) slot = &item;
    }
    memcpy(slot->token, token, TOKEN_SIZE);
    slot->last_used = now();
}

bool is_valid(const char *token, bool renew) {
    Session *item = find(token);
    if (item && renew) item->last_used = now();
    return item != nullptr;
}

void remove(const char *token) {
    Session *item = find(token);
    if (item) item->token[0] = '\0';
}

void remove_all() { memset(s_sessions, 0, sizeof(s_sessions)); }

}  // namespace session
