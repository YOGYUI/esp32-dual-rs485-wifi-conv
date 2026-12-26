/**
 * @file time_sync.cpp
 * @brief NTP 동기화의 구현. ESP-IDF의 SNTP가 주기적으로 시간을 맞춤
 */
#include "network/time_sync.h"

#include <atomic>
#include <cstring>
#include <ctime>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "system/event_log.h"

static const char *TAG = "time";
static constexpr time_t EARLIEST = 1700000000;  ///< 이보다 이르면 아직 맞추지 않은 시계로 봄 (부팅 직후는 1970년)

static char s_server[64];  ///< 서버 주소. SNTP가 포인터를 계속 사용하므로 전역에 보관
static std::atomic<uint32_t> s_synced_at{0};  ///< 마지막으로 응답을 받은 시각 (부팅 후 초), 0: 받은 적 없음

/** 부팅한 뒤 지난 시간 (초) */
static uint32_t uptime() { return (uint32_t)(esp_timer_get_time() / 1000000); }

namespace time_sync {

/** 기존 동기화를 끝내고 새 서버로 다시 시작. 응답을 기다리지 않음 */
void begin(const char *server) {
    esp_netif_sntp_deinit();
    strlcpy(s_server, server, sizeof(s_server));
    if (s_server[0] == '\0') return;

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_server);
    cfg.wait_for_sync = false;
    cfg.sync_cb = [](timeval *) {
        const bool first = s_synced_at == 0;
        s_synced_at = uptime();
        if (!first) return;
        ESP_LOGI(TAG, "synchronized with %s", s_server);
        event_log::on_time_known();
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
