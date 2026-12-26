#pragma once

#include <cstddef>

#include "esp_err.h"

// Administrator account of the settings page. Erased by config::reset().
namespace account {

constexpr char DEFAULT_USER[] = "admin";
constexpr char DEFAULT_PASSWORD[] = "admin";
constexpr size_t USER_MAX = 32;
constexpr size_t PASSWORD_MIN = 4;
constexpr size_t PASSWORD_MAX = 64;

void user_name(char (&name)[USER_MAX + 1]);
// The account is still the initial one
bool is_default();
bool verify(const char *user, const char *password);
esp_err_t change(const char *user, const char *password);

}  // namespace account
