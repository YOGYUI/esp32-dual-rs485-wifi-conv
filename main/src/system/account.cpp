/**
 * @file account.cpp
 * @brief 관리자 계정의 구현
 *
 * NVS에 admin_user(아이디)와 admin_hash(솔트와 해시)를 저장합니다. 둘 중 하나라도 없으면 기본 계정으로 봅니다.
 */
#include "system/account.h"

#include <cstdint>
#include <cstring>

#include "esp_random.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/pkcs5.h"
#include "nvs.h"

static const char *NAMESPACE = "app";  ///< 설정과 같은 영역이라 config::reset()이 함께 지움
/** 해시 반복 횟수. 바꾸면 이미 저장된 비밀번호를 확인할 수 없게 됨 */
static constexpr unsigned ITERATIONS = 2000;

/** NVS에 저장하는 값. 비밀번호 원문은 저장하지 않음 */
struct PasswordHash {
    uint8_t salt[16];  ///< 임의의 값. 같은 비밀번호라도 해시가 달라지게 함
    uint8_t hash[32];  ///< PBKDF2-HMAC-SHA256 결과
};

/**
 * @brief value.salt를 사용해 비밀번호의 해시를 계산하고 value.hash에 넣음
 * @return 계산에 성공하면 true
 */
static bool calculate(const char *password, PasswordHash &value) {
    return mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const uint8_t *)password, strlen(password), value.salt,
                                         sizeof(value.salt), ITERATIONS, sizeof(value.hash), value.hash) == 0;
}

/**
 * @brief 저장된 계정을 읽음
 * @return 저장된 계정이 있으면 true, 없으면(기본 계정) false
 */
static bool load(char (&name)[account::USER_MAX + 1], PasswordHash &stored) {
    nvs_handle_t nvs;
    if (nvs_open(NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t name_size = sizeof(name), hash_size = sizeof(stored);
    const bool ok = nvs_get_str(nvs, "admin_user", name, &name_size) == ESP_OK &&
                    nvs_get_blob(nvs, "admin_hash", &stored, &hash_size) == ESP_OK && hash_size == sizeof(stored);
    nvs_close(nvs);
    return ok;
}

namespace account {

/** 기본 계정과 같은 값인지 확인 */
static bool matches_default(const char *user, const char *password) {
    return strcmp(user, DEFAULT_USER) == 0 && strcmp(password, DEFAULT_PASSWORD) == 0;
}

void user_name(char (&name)[USER_MAX + 1]) {
    PasswordHash stored;
    if (!load(name, stored)) strcpy(name, DEFAULT_USER);
}

bool is_default() {
    char name[USER_MAX + 1];
    PasswordHash stored;
    return !load(name, stored);
}

/** 저장된 솔트로 해시를 계산해 비교함. 걸리는 시간으로 내용을 짐작하지 못하도록 항상 끝까지 비교하는 함수를 사용 */
bool verify(const char *user, const char *password) {
    char name[USER_MAX + 1];
    PasswordHash stored;
    if (!load(name, stored)) return matches_default(user, password);

    PasswordHash given = stored;
    if (!calculate(password, given)) return false;
    const bool same_password = mbedtls_ct_memcmp(given.hash, stored.hash, sizeof(stored.hash)) == 0;
    return strcmp(user, name) == 0 && same_password;
}

/** 새 솔트를 만들어 해시를 저장. 기본 계정으로 되돌리면 해시를 지워 is_default()가 true가 되게 함 */
esp_err_t change(const char *user, const char *password) {
    PasswordHash value;
    esp_fill_random(value.salt, sizeof(value.salt));
    if (!calculate(password, value)) return ESP_FAIL;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    if (matches_default(user, password)) {
        err = nvs_erase_key(nvs, "admin_hash");
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    } else {
        // 아이디를 먼저 저장. 해시 없이는 효과가 없어, 처음 변경하다 전원이 꺼져도 기본 계정으로 로그인할 수 있음
        err = nvs_set_str(nvs, "admin_user", user);
        if (err == ESP_OK) err = nvs_set_blob(nvs, "admin_hash", &value, sizeof(value));
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

}  // namespace account
