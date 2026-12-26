#include "network/time_sync.h"

#include <atomic>
#include <cstring>
#include <ctime>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"

static const char *TAG = "time";
static constexpr time_t EARLIEST = 1700000000;  // the clock starts at 1970

static char s_server[64];  // SNTP keeps the pointer
static std::atomic<uint32_t> s_synced_at{0};  // seconds since start, 0: never

static uint32_t uptime() { return (uint32_t)(esp_timer_get_time() / 1000000); }

namespace time_sync {

void begin(const char *server) {
    esp_netif_sntp_deinit();
    strlcpy(s_server, server, sizeof(s_server));
    if (s_server[0] == '\0') return;

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_server);
    cfg.wait_for_sync = false;
    cfg.sync_cb = [](timeval *) {
        if (s_synced_at == 0) ESP_LOGI(TAG, "synchronized with %s", s_server);
        s_synced_at = uptime();
    };
    const esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) ESP_LOGE(TAG, "NTP (%s)", esp_err_to_name(err));
}

int64_t now() {
    const time_t value = time(nullptr);
    return value > EARLIEST ? value : 0;
}

int64_t last_sync_age() { return s_synced_at == 0 ? -1 : (int64_t)uptime() - s_synced_at; }

}  // namespace time_sync
