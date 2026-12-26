#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network/ble_provisioning.h"
#include "network/tcp_bridge.h"
#include "network/time_sync.h"
#include "network/web_server.h"
#include "network/wifi.h"
#include "peripheral/button.h"
#include "peripheral/led.h"
#include "peripheral/rs485.h"
#include "system/config.h"
#include "system/ota.h"

static const char *TAG = "main";

static Rs485 s_rs485[RS485_CHANNEL_COUNT];
static TcpBridge s_bridge[RS485_CHANNEL_COUNT];

extern "C" void app_main() {
    Rs485::hold_receive_mode();
    led::init();
    ESP_ERROR_CHECK(config::init());
    button::init();

    const AppConfig cfg = config::load();
    ESP_ERROR_CHECK(wifi::begin(cfg));

    static const char PARITY[] = {'N', 'E', 'O'};
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
        const ChannelConfig &ch = cfg.channel[i];
        ESP_LOGI(TAG, "CH%d: %lu %u%c%u, %s TCP port %u", i + 1, (unsigned long)ch.baudrate, ch.data_bits,
                 PARITY[(int)ch.parity], ch.stop_bits, ch.protocol == Protocol::Modbus ? "Modbus" : "transparent",
                 ch.tcp_port);
        ESP_ERROR_CHECK(s_rs485[i].begin(RS485_PINS[i], ch));
        ESP_ERROR_CHECK(s_bridge[i].begin(i, s_rs485[i], ch));
    }
    ESP_ERROR_CHECK(web::begin(s_bridge));
    if (cfg.sta_ssid[0] != '\0') time_sync::begin(cfg.ntp_server);

    if (cfg.sta_ssid[0] == '\0') {
        const esp_err_t err = ble_provisioning::begin();
        if (err != ESP_OK) ESP_LOGE(TAG, "Bluetooth (%s)", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "free heap %lu bytes", (unsigned long)esp_get_free_heap_size());

    // A new firmware that crashes or hangs before this is replaced by the previous one
    vTaskDelay(pdMS_TO_TICKS(10000));
    ota::confirm();
}
