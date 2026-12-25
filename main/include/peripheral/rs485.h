#pragma once

#include <cstddef>
#include <cstdint>

#include "definition.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "system/config.h"

class Rs485 {
public:
    // Put every transceiver in receive mode. Call as early as possible.
    static void hold_receive_mode();

    esp_err_t begin(const Rs485Pins &pins, const ChannelConfig &cfg);
    // Block until data arrives. Returns when the line goes idle or the buffer is full.
    size_t read(uint8_t *data, size_t size);
    // Queue data for transmission. Blocks while the transmit buffer is full.
    bool write(const uint8_t *data, size_t size);

private:
    uart_port_t port_ = UART_NUM_MAX;
    QueueHandle_t events_ = nullptr;
};
