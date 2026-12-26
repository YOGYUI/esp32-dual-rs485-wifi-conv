/**
 * @file button.cpp
 * @brief 공장 초기화 버튼의 구현. 인터럽트 대신 20ms마다 핀을 읽음
 */
#include "peripheral/button.h"

#include "definition.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "peripheral/led.h"
#include "system/config.h"
#include "system/event_log.h"

static const char *TAG = "button";
/** 버튼을 확인하는 간격 */
static constexpr uint32_t POLL_MS = 20;

/** 버튼이 눌려 있는지. 누르면 GND에 연결되므로 Low가 눌린 상태 */
static bool pressed() { return gpio_get_level(BUTTON_GPIO) == 0; }

/**
 * @brief 버튼이 100ms 동안 계속 떨어져 있을 때까지 기다림
 *
 * 접점이 튀는 동안에는 시간을 처음부터 다시 셉니다.
 */
static void wait_release() {
    for (uint32_t released_ms = 0; released_ms < 100; released_ms += POLL_MS) {
        if (pressed()) released_ms = 0;
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

/**
 * @brief 버튼 감시 태스크
 *
 * 정해진 시간 동안 누르고 있으면 설정을 지우고, 손을 떼면 다시 시작합니다.
 */
static void button_task(void *) {
    // 부팅할 때부터 Low인 핀(배선 오류, 누른 채 전원 켜기) 때문에 설정이 지워지지 않게 함
    wait_release();

    uint32_t held_ms = 0;
    while (held_ms < CONFIG_APP_BUTTON_HOLD_MS) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        held_ms = pressed() ? held_ms + POLL_MS : 0;
    }

    ESP_LOGW(TAG, "factory reset");
    esp_err_t err = config::reset();
    if (err != ESP_OK) ESP_LOGE(TAG, "can not erase settings (%s)", esp_err_to_name(err));
    event_log::clear();  // 접속한 기기의 IP 같은 이전 사용 기록도 남기지 않음
    event_log::add(Event::FactoryReset, 1);
    led::set_status(LedStatus::FactoryReset);

    // GPIO28은 부팅 모드를 정하는 핀이므로, 손을 뗀 뒤에 다시 시작해야 정상 부팅함
    wait_release();
    esp_restart();
}

namespace button {

/** 내부 풀업 입력으로 설정하고 감시 태스크를 시작 */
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
