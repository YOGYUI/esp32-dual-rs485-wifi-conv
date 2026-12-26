#pragma once

#include <atomic>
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
    // Start again with other settings. No task may use the channel meanwhile.
    esp_err_t restart(const ChannelConfig &cfg);
    // Block until data arrives. Returns when the line was idle for the gap time
    // or the buffer is full, and 0 when nothing arrived before the timeout.
    size_t read(uint8_t *data, size_t size, TickType_t timeout = portMAX_DELAY);
    struct Errors {
        uint32_t bytes = 0;   // damaged (parity, framing) or lost
        uint32_t frames = 0;  // with at least one such byte
    };
    // Errors since the last call. Only for the task that reads.
    Errors take_errors();
    // Discard received data
    void flush();
    // Queue data for transmission. Blocks while the transmit buffer is full.
    // With FlowControl::Half it waits first until the bus is free.
    bool write(const uint8_t *data, size_t size);
    // Time to transfer this many bytes, rounded up
    uint32_t transfer_ms(size_t bytes) const { return bytes * symbol_us_ / 1000 + 1; }

private:
    void count_error(size_t bytes);

    Rs485Pins pins_ = {};
    uart_port_t port_ = UART_NUM_MAX;
    Errors errors_;
    bool damaged_ = false;  // the current frame is already counted
    QueueHandle_t events_ = nullptr;
    uint32_t symbol_us_ = 0;
    TickType_t gap_ticks_ = 0;
    // No event for this time while receiving: the line is idle
    TickType_t guard_ticks_ = 0;
    bool wait_for_bus_ = false;
    std::atomic<bool> receiving_{false};  // the end of the frame was not seen yet
};
