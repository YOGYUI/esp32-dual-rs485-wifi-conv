#pragma once

#include "driver/gpio.h"
#include "driver/uart.h"
#include "sdkconfig.h"

constexpr int RS485_CHANNEL_COUNT = 2;

struct Rs485Pins {
    uart_port_t port;
    gpio_num_t txd;
    gpio_num_t rxd;
    gpio_num_t rts;  // DE and /RE tied together, high: transmit
};

constexpr Rs485Pins RS485_PINS[RS485_CHANNEL_COUNT] = {
    {UART_NUM_0, (gpio_num_t)CONFIG_APP_CH1_TXD_GPIO, (gpio_num_t)CONFIG_APP_CH1_RXD_GPIO, (gpio_num_t)CONFIG_APP_CH1_RTS_GPIO},
    {UART_NUM_1, (gpio_num_t)CONFIG_APP_CH2_TXD_GPIO, (gpio_num_t)CONFIG_APP_CH2_RXD_GPIO, (gpio_num_t)CONFIG_APP_CH2_RTS_GPIO},
};

constexpr gpio_num_t STATUS_LED_GPIO = (gpio_num_t)CONFIG_APP_STATUS_LED_GPIO;
constexpr gpio_num_t ACTIVITY_LED_GPIO = (gpio_num_t)CONFIG_APP_ACTIVITY_LED_GPIO;
constexpr gpio_num_t BUTTON_GPIO = (gpio_num_t)CONFIG_APP_BUTTON_GPIO;

namespace pin_check {
constexpr int PINS[] = {
    CONFIG_APP_CH1_TXD_GPIO, CONFIG_APP_CH1_RXD_GPIO, CONFIG_APP_CH1_RTS_GPIO,
    CONFIG_APP_CH2_TXD_GPIO, CONFIG_APP_CH2_RXD_GPIO, CONFIG_APP_CH2_RTS_GPIO,
    CONFIG_APP_STATUS_LED_GPIO, CONFIG_APP_ACTIVITY_LED_GPIO, CONFIG_APP_BUTTON_GPIO,
};

constexpr bool usable() {
    for (int pin : PINS) {
        // 13, 14: USB, 15 ~ 22: flash and PSRAM
        if (pin >= 13 && pin <= 22) return false;
    }
    return true;
}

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
