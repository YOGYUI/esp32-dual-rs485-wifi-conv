#include "system/account.h"

#include <cstdint>
#include <cstring>

#include "esp_random.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/pkcs5.h"
#include "nvs.h"

static const char *NAMESPACE = "app";  // same as the settings
static constexpr unsigned ITERATIONS = 2000;

// Only a salted hash is stored
struct PasswordHash {
    uint8_t salt[16];
    uint8_t hash[32];
};

static bool calculate(const char *password, PasswordHash &value) {
    return mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const uint8_t *)password, strlen(password), value.salt,
                                         sizeof(value.salt), ITERATIONS, sizeof(value.hash), value.hash) == 0;
}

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

bool verify(const char *user, const char *password) {
    char name[USER_MAX + 1];
    PasswordHash stored;
    if (!load(name, stored)) return matches_default(user, password);

    PasswordHash given = stored;
    if (!calculate(password, given)) return false;
    const bool same_password = mbedtls_ct_memcmp(given.hash, stored.hash, sizeof(stored.hash)) == 0;
    return strcmp(user, name) == 0 && same_password;
}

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
        // The name first: it has no effect without the hash
        err = nvs_set_str(nvs, "admin_user", user);
        if (err == ESP_OK) err = nvs_set_blob(nvs, "admin_hash", &value, sizeof(value));
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

}  // namespace account
