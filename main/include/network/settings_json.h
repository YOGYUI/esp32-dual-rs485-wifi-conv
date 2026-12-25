#pragma once

#include "cJSON.h"
#include "system/config.h"

namespace settings_json {

// The Wi-Fi password is never included. The caller frees the result.
cJSON *to_json(const AppConfig &cfg);

// Apply received settings to cfg. Returns nullptr, or an error code for the
// settings page. cfg is unchanged on error.
const char *from_json(const cJSON *json, AppConfig &cfg);

}  // namespace settings_json
