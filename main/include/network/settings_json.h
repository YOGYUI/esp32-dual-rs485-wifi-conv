#pragma once

#include "cJSON.h"
#include "system/config.h"

namespace settings_json {

// passwords: include the Wi-Fi passwords. The caller frees the result.
cJSON *to_json(const AppConfig &cfg, bool passwords = false);

// Apply received settings to cfg. "wifi", "ap", "time", "channels" and the values of a channel
// may be left out to keep them. Returns nullptr, or an error code for the
// settings page. cfg is unchanged on error.
const char *from_json(const cJSON *json, AppConfig &cfg);

}  // namespace settings_json
