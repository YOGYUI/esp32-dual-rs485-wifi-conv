/**
 * @file led.cpp
 * @brief LED 표시의 구현. 태스크 하나가 50ms마다 두 LED를 갱신함
 */
#include "peripheral/led.h"

#include <atomic>

#include "definition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/** LED를 갱신하는 간격. 깜빡임 시간은 이 값의 배수여야 함 */
static constexpr uint32_t TICK_MS = 50;

/** 상태 LED가 표시할 상태 */
static std::atomic<LedStatus> s_status{LedStatus::Connecting};
/** 지난번 확인 이후 RS485 통신이 있었는지 */
static std::atomic<bool> s_activity{false};

/**
 * @brief LED를 켜거나 끔. LED_ACTIVE_HIGH에 맞춰 출력 레벨을 정함
 * @param gpio 핀 번호. GPIO_NUM_NC이면 무시
 * @param on   true이면 켬
 */
static void set_led(gpio_num_t gpio, bool on) {
    if (gpio >= 0) gpio_set_level(gpio, on == LED_ACTIVE_HIGH);
}

/** 꺼진 상태를 먼저 정한 뒤 출력으로 바꿔, 시작할 때 번쩍이지 않게 함 */
static void init_led(gpio_num_t gpio) {
    if (gpio < 0) return;
    gpio_reset_pin(gpio);
    set_led(gpio, false);
    gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
}

/**
 * @brief 상태별 깜빡임 모양을 계산
 * @param status 표시할 상태
 * @param tick   led_task가 시작한 뒤의 갱신 횟수
 * @return 지금 LED를 켜야 하면 true
 */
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

/** LED 표시 태스크 */
static void led_task(void *) {
    bool activity = false;
    for (uint32_t tick = 0;; tick++) {
        set_led(STATUS_LED_GPIO, status_level(s_status, tick));
        // 한 번 켠 뒤에는 반드시 한 번 꺼서, 통신이 계속되어도 깜빡이는 것으로 보이게 함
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
    // 공장 초기화는 다시 시작하면서 끝나므로 다른 상태로 덮어쓰지 않음
    if (s_status != LedStatus::FactoryReset) s_status = status;
}

void notify_activity() { s_activity = true; }

}  // namespace led
