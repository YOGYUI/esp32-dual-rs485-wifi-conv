#include "peripheral/led.h"

#include <atomic>

#include "definition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef CONFIG_APP_LED_ACTIVE_HIGH
static constexpr bool ACTIVE_HIGH = true;
#else
static constexpr bool ACTIVE_HIGH = false;
#endif

static constexpr uint32_t TICK_MS = 50;

static std::atomic<LedStatus> s_status{LedStatus::Connecting};
static std::atomic<bool> s_activity{false};

static void set_led(gpio_num_t gpio, bool on) {
    if (gpio >= 0) gpio_set_level(gpio, on == ACTIVE_HIGH);
}

static void init_led(gpio_num_t gpio) {
    if (gpio < 0) return;
    gpio_reset_pin(gpio);
    set_led(gpio, false);
    gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
}

static bool status_level(LedStatus status, uint32_t tick) {
    const uint32_t ms = tick * TICK_MS;
    switch (status) {
        case LedStatus::Connecting:
            return ms % 1000 < 500;
        case LedStatus::AccessPoint: {
            const uint32_t phase = ms % 1500;
            return phase < 100 || (phase >= 250 && phase < 350);
        }
        case LedStatus::Connected:
            return true;
        case LedStatus::FactoryReset:
            return ms % 100 < 50;
    }
    return false;
}

static void led_task(void *) {
    bool activity = false;
    for (uint32_t tick = 0;; tick++) {
        set_led(STATUS_LED_GPIO, status_level(s_status, tick));
        // always turn off in between, so that continuous traffic is visible as blinking
        activity = !activity && s_activity.exchange(false);
        set_led(ACTIVITY_LED_GPIO, activity);
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }
}

namespace led {

void init() {
    init_led(STATUS_LED_GPIO);
    init_led(ACTIVITY_LED_GPIO);
    xTaskCreate(led_task, "led", 2048, nullptr, 2, nullptr);
}

void set_status(LedStatus status) {
    // factory reset ends with a restart, nothing may override it
    if (s_status != LedStatus::FactoryReset) s_status = status;
}

void notify_activity() { s_activity = true; }

}  // namespace led
