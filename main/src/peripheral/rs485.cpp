#include "peripheral/rs485.h"

#include <algorithm>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_gpio.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "freertos/task.h"
#include "hal/uart_ll.h"
#include "peripheral/led.h"
#include "soc/gpio_sig_map.h"

static const char *TAG = "rs485";

static constexpr int RX_BUFFER_SIZE = 4096;
static constexpr int TX_BUFFER_SIZE = 4096;
static constexpr int EVENT_QUEUE_SIZE = 64;
// Idle time that ends a frame, in symbols (Modbus RTU: 3.5)
static constexpr uint8_t IDLE_SYMBOLS = 4;
// Bytes in the FIFO that cause an event. The driver always leaves one byte
// in the FIFO to detect the end of a frame, 1 would never be served.
static constexpr uint32_t FIFO_THRESHOLD_MIN = 2;
static constexpr uint32_t FIFO_THRESHOLD_MAX = 120;
// Half duplex: a sender that never pauses must not block transmission forever
static constexpr uint32_t BUS_WAIT_MS = 1000;

static uart_config_t make_uart_config(const ChannelConfig &cfg) {
    uart_config_t uart = {};
    uart.baud_rate = (int)cfg.baudrate;
    uart.data_bits = cfg.data_bits == 7 ? UART_DATA_7_BITS : UART_DATA_8_BITS;
    uart.parity = cfg.parity == Parity::Even  ? UART_PARITY_EVEN
                  : cfg.parity == Parity::Odd ? UART_PARITY_ODD
                                              : UART_PARITY_DISABLE;
    uart.stop_bits = cfg.stop_bits == 2 ? UART_STOP_BITS_2 : UART_STOP_BITS_1;
    uart.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart.source_clk = UART_SCLK_DEFAULT;
    return uart;
}

// Take DE from the UART and turn the transmitter off
static void disable_transmitter(gpio_num_t rts) {
    gpio_set_level(rts, 0);
    esp_rom_gpio_connect_out_signal(rts, SIG_GPIO_OUT_IDX, false, false);
}

// Without this the pins float during a restart and the transceivers may transmit
static void hold_during_restart() {
    for (const auto &pins : RS485_PINS) {
        disable_transmitter(pins.rts);
        gpio_hold_en(pins.rts);
    }
}

void Rs485::hold_receive_mode() {
    for (const auto &pins : RS485_PINS) {
        gpio_set_level(pins.rts, 0);
        gpio_set_direction(pins.rts, GPIO_MODE_OUTPUT);
        gpio_hold_dis(pins.rts);
    }
    ESP_ERROR_CHECK(esp_register_shutdown_handler(hold_during_restart));
    // The boot ROM prints its log on the TXD pin of channel 1. This turns it off for every
    // following reset until the power is removed, also for those without shutdown handler.
    esp_deep_sleep_disable_rom_logging();
}

esp_err_t Rs485::begin(const Rs485Pins &pins, const ChannelConfig &cfg) {
    pins_ = pins;
    port_ = pins.port;
    gap_ticks_ = 0;
    receiving_ = false;
    wait_for_bus_ = cfg.flow_control == FlowControl::Half;

    const uint32_t bits = 1 + cfg.data_bits + (cfg.parity != Parity::None) + cfg.stop_bits;
    symbol_us_ = (bits * 1000000 + cfg.baudrate - 1) / cfg.baudrate;
    // Notice the start of a frame early enough to measure the gap and to keep the bus free
    uint32_t threshold = FIFO_THRESHOLD_MAX;
    if (wait_for_bus_) threshold = std::min(threshold, 1000 / symbol_us_);
    if (cfg.gap_time > 0) threshold = std::min(threshold, cfg.gap_time * 250 / symbol_us_);
    threshold = std::max(threshold, FIFO_THRESHOLD_MIN);
    if (cfg.gap_time > 0) gap_ticks_ = pdMS_TO_TICKS(cfg.gap_time + transfer_ms(threshold));
    guard_ticks_ = pdMS_TO_TICKS(transfer_ms(threshold + 2 * IDLE_SYMBOLS) + 20);

    const uart_config_t uart = make_uart_config(cfg);
    ESP_RETURN_ON_ERROR(uart_driver_install(port_, RX_BUFFER_SIZE, TX_BUFFER_SIZE, EVENT_QUEUE_SIZE, &events_, 0), TAG,
                        "install");
    ESP_RETURN_ON_ERROR(uart_param_config(port_, &uart), TAG, "config");
    // The mode sets RTS low. It must come before the pins, otherwise DE is high for a moment.
    ESP_RETURN_ON_ERROR(uart_set_mode(port_, UART_MODE_RS485_HALF_DUPLEX), TAG, "mode");
    ESP_RETURN_ON_ERROR(uart_set_pin(port_, pins.txd, pins.rxd, pins.rts, UART_PIN_NO_CHANGE), TAG, "pins");
    ESP_RETURN_ON_ERROR(uart_enable_intr_mask(port_, UART_INTR_FRAM_ERR), TAG, "interrupts");
    // RO is high impedance while transmitting
    ESP_RETURN_ON_ERROR(gpio_pullup_en(pins.rxd), TAG, "pull-up");
    ESP_RETURN_ON_ERROR(uart_set_rx_timeout(port_, IDLE_SYMBOLS), TAG, "timeout");
    ESP_RETURN_ON_ERROR(uart_set_rx_full_threshold(port_, (int)threshold), TAG, "threshold");
    // Report the end of a frame even if its length is a multiple of the FIFO threshold
    uart_set_always_rx_timeout(port_, true);
    return uart_flush_input(port_);
}

esp_err_t Rs485::restart(const ChannelConfig &cfg) {
    if (events_) {
        uart_wait_tx_done(port_, pdMS_TO_TICKS(1000));
        disable_transmitter(pins_.rts);
        events_ = nullptr;
        ESP_RETURN_ON_ERROR(uart_driver_delete(port_), TAG, "delete");
    }
    const esp_err_t err = begin(pins_, cfg);
    if (err != ESP_OK && uart_is_driver_installed(port_)) uart_driver_delete(port_);
    if (err != ESP_OK) events_ = nullptr;
    return err;
}

void Rs485::count_error(size_t bytes) {
    errors_.bytes += bytes;
    if (!damaged_) errors_.frames++;
    damaged_ = true;
}

Rs485::Errors Rs485::take_errors() {
    const Errors errors = errors_;
    errors_ = {};
    return errors;
}

size_t Rs485::read(uint8_t *data, size_t size, TickType_t timeout) {
    if (!events_) {  // the restart failed
        vTaskDelay(std::min(timeout, pdMS_TO_TICKS(1000)));
        return 0;
    }
    size_t received = 0;
    while (true) {
        // Data left over from an earlier call has no event of its own
        size_t buffered = 0;
        uart_get_buffered_data_len(port_, &buffered);
        if (buffered > 0) {
            const int len = uart_read_bytes(port_, data + received, std::min(buffered, size - received), 0);
            if (len > 0) received += len;
            if (received == size) break;
        }

        // The end of a frame is not reported when the driver clears the FIFO after a collision
        const TickType_t wait = receiving_ ? guard_ticks_ : received == 0 ? timeout : gap_ticks_;
        uart_event_t event;
        if (!xQueueReceive(events_, &event, wait)) {
            if (received == 0 && receiving_) {
                receiving_ = false;
                continue;
            }
            receiving_ = false;
            break;
        }
        if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
            ESP_LOGW(TAG, "UART%d receive overflow", port_);
            buffered = 0;
            uart_get_buffered_data_len(port_, &buffered);
            count_error(received + buffered);
            flush();
            received = 0;
        } else if (event.type == UART_DATA) {
            receiving_ = !event.timeout_flag;
        } else if (event.type == UART_PARITY_ERR || event.type == UART_FRAME_ERR) {
            count_error(1);
        }
    }
    damaged_ = false;
    if (received > 0) led::notify_activity();
    return received;
}

void Rs485::flush() {
    if (!events_) return;
    uart_flush_input(port_);
    xQueueReset(events_);
    receiving_ = false;
}

bool Rs485::write(const uint8_t *data, size_t size) {
    if (!events_) return false;
    if (wait_for_bus_) {
        for (uint32_t ms = 0; receiving_ && ms < BUS_WAIT_MS; ms++) vTaskDelay(pdMS_TO_TICKS(1));
    }
    led::notify_activity();
    return uart_write_bytes(port_, data, size) == (int)size;
}
