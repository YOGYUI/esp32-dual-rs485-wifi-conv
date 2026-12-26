#include "network/session.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "esp_attr.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/constant_time.h"

static constexpr int SESSION_COUNT = 4;
static constexpr uint32_t EXPIRE_S = 60 * 60;
static constexpr uint32_t MAGIC = 0x53455331;

struct Session {
    char token[session::TOKEN_SIZE];  // empty: unused
    uint32_t last_used;
};

// Not cleared at startup, random after power on
static RTC_NOINIT_ATTR uint32_t s_magic;
static RTC_NOINIT_ATTR Session s_sessions[SESSION_COUNT];

static uint32_t now() { return (uint32_t)(esp_timer_get_time() / 1000000); }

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

void init() {
    if (esp_reset_reason() != ESP_RST_SW || s_magic != MAGIC) remove_all();
    s_magic = MAGIC;
    for (auto &item : s_sessions) item.last_used = now();
}

void create(char (&token)[TOKEN_SIZE]) {
    uint8_t random[(TOKEN_SIZE - 1) / 2];
    esp_fill_random(random, sizeof(random));
    for (size_t i = 0; i < sizeof(random); i++) snprintf(token + 2 * i, 3, "%02x", random[i]);

    // Replace the session that was not used for the longest time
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
