/**
 * @file definition.h
 * @brief 여러 파일이 함께 쓰는 기본 정의와 핀 배정 검사
 *
 * 실제 GPIO 번호는 hardware.h에 있고, 여기서는 그 값을 채널별로 묶고 잘못된 배정을 컴파일할 때 찾아냅니다.
 */
#pragma once

#include "driver/gpio.h"
#include "driver/uart.h"
#include "hardware.h"
#include "sdkconfig.h"

/** RS485 채널 수. 설정, 브리지, 웹 API가 모두 이 크기의 배열을 사용합니다. */
constexpr int RS485_CHANNEL_COUNT = 2;

/** RS485 채널 하나가 사용하는 UART와 핀 */
struct Rs485Pins {
    uart_port_t port;  ///< 사용할 UART
    gpio_num_t txd;  ///< 송신 데이터, 트랜시버의 DI
    gpio_num_t rxd;  ///< 수신 데이터, 트랜시버의 RO
    gpio_num_t rts;  ///< 송수신 방향, DE와 /RE를 묶어 연결. High면 송신
};

/** 채널별 핀 표. 인덱스 0이 CH1, 1이 CH2입니다. */
constexpr Rs485Pins RS485_PINS[RS485_CHANNEL_COUNT] = {
    {UART_NUM_0, CH1_TXD_GPIO, CH1_RXD_GPIO, CH1_RTS_GPIO},
    {UART_NUM_1, CH2_TXD_GPIO, CH2_RXD_GPIO, CH2_RTS_GPIO},
};

/** 핀 배정 검사. 컴파일할 때만 계산되고 펌웨어에는 남지 않습니다. */
namespace pin_check {
/** 검사할 모든 핀. 새 핀을 추가하면 여기에도 넣어야 검사됩니다. */
constexpr int PINS[] = {
    CH1_TXD_GPIO, CH1_RXD_GPIO, CH1_RTS_GPIO,
    CH2_TXD_GPIO, CH2_RXD_GPIO, CH2_RTS_GPIO,
    STATUS_LED_GPIO, ACTIVITY_LED_GPIO, BUTTON_GPIO,
};

/**
 * @brief 예약된 핀을 쓰지 않는지 확인
 * @return 모든 핀을 사용할 수 있으면 true
 */
constexpr bool usable() {
    for (int pin : PINS) {
        // 13, 14: USB, 15 ~ 22: 플래시와 PSRAM
        if (pin >= 13 && pin <= 22) return false;
    }
    return true;
}

/**
 * @brief 같은 핀을 두 번 지정하지 않았는지 확인
 *
 * GPIO_NUM_NC(-1, 사용하지 않음)는 여러 번 나와도 됩니다.
 * @return 중복이 없으면 true
 */
constexpr bool unique() {
    for (const int &a : PINS) {
        for (const int &b : PINS) {
            if (&a != &b && a >= 0 && a == b) return false;
        }
    }
    return true;
}
}  // namespace pin_check

static_assert(pin_check::usable(), "GPIO13-22 are reserved for USB, flash and PSRAM");
static_assert(pin_check::unique(), "The same GPIO is assigned twice");
