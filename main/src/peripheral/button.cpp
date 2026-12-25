#include "peripheral/button.h"

#include "definition.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "peripheral/led.h"
#include "system/config.h"

static const char *TAG = "button";
static constexpr uint32_t POLL_MS = 20;

static bool pressed() { return gpio_get_level(BUTTON_GPIO) == 0; }

static void wait_release() {
    for (uint32_t released_ms = 0; released_ms < 100; released_ms += POLL_MS) {
        if (pressed()) released_ms = 0;
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

static void button_task(void *) {
    // A pin that is low from the start must not erase the settings
    wait_release();

    uint32_t held_ms = 0;
    while (held_ms < CONFIG_APP_BUTTON_HOLD_MS) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        held_ms = pressed() ? held_ms + POLL_MS : 0;
    }

    ESP_LOGW(TAG, "factory reset");
    esp_err_t err = config::reset();
    if (err != ESP_OK) ESP_LOGE(TAG, "can not erase settings (%s)", esp_err_to_name(err));
    led::set_status(LedStatus::FactoryReset);

    // The button is on a boot mode pin, restart after it is released
    wait_release();
    esp_restart();
}

namespace button {

void init() {
    if (BUTTON_GPIO < 0) return;
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << (BUTTON_GPIO & 0x3f);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&io));
    xTaskCreate(button_task, "button", 3072, nullptr, 3, nullptr);
}

}  // namespace button
