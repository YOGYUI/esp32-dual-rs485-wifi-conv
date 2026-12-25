#include "peripheral/rs485.h"

#include "esp_check.h"
#include "esp_log.h"
#include "peripheral/led.h"

static const char *TAG = "rs485";

static constexpr int RX_BUFFER_SIZE = 4096;
static constexpr int TX_BUFFER_SIZE = 4096;
static constexpr int EVENT_QUEUE_SIZE = 32;
// Idle time that ends a frame, in symbols (Modbus RTU: 3.5)
static constexpr uint8_t IDLE_SYMBOLS = 4;
// Longest time received data is held back while more is arriving
static constexpr uint32_t COLLECT_MS = 20;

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

void Rs485::hold_receive_mode() {
    for (const auto &pins : RS485_PINS) {
        gpio_set_level(pins.rts, 0);
        gpio_set_direction(pins.rts, GPIO_MODE_OUTPUT);
    }
}

esp_err_t Rs485::begin(const Rs485Pins &pins, const ChannelConfig &cfg) {
    port_ = pins.port;
    const uart_config_t uart = make_uart_config(cfg);
    ESP_RETURN_ON_ERROR(uart_driver_install(port_, RX_BUFFER_SIZE, TX_BUFFER_SIZE, EVENT_QUEUE_SIZE, &events_, 0), TAG,
                        "install");
    ESP_RETURN_ON_ERROR(uart_param_config(port_, &uart), TAG, "config");
    // The mode sets RTS low. It must come before the pins, otherwise DE is high for a moment.
    ESP_RETURN_ON_ERROR(uart_set_mode(port_, UART_MODE_RS485_HALF_DUPLEX), TAG, "mode");
    ESP_RETURN_ON_ERROR(uart_set_pin(port_, pins.txd, pins.rxd, pins.rts, UART_PIN_NO_CHANGE), TAG, "pins");
    // RO is high impedance while transmitting
    ESP_RETURN_ON_ERROR(gpio_pullup_en(pins.rxd), TAG, "pull-up");
    ESP_RETURN_ON_ERROR(uart_set_rx_timeout(port_, IDLE_SYMBOLS), TAG, "timeout");
    // Report the end of a frame even if its length is a multiple of the FIFO threshold
    uart_set_always_rx_timeout(port_, true);
    return uart_flush_input(port_);
}

size_t Rs485::read(uint8_t *data, size_t size) {
    size_t received = 0;
    while (true) {
        // Data left over from an earlier call has no event of its own
        size_t buffered = 0;
        uart_get_buffered_data_len(port_, &buffered);
        if (buffered > 0) {
            const size_t want = buffered < size - received ? buffered : size - received;
            const int len = uart_read_bytes(port_, data + received, want, 0);
            if (len > 0) received += len;
            if (received == size) break;
        }

        uart_event_t event;
        if (!xQueueReceive(events_, &event, received ? pdMS_TO_TICKS(COLLECT_MS) : portMAX_DELAY)) break;
        if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
            ESP_LOGW(TAG, "UART%d receive overflow", port_);
            uart_flush_input(port_);
            xQueueReset(events_);
            received = 0;
        } else if (event.type == UART_DATA && event.timeout_flag) {
            uart_get_buffered_data_len(port_, &buffered);
            const size_t want = buffered < size - received ? buffered : size - received;
            const int len = want ? uart_read_bytes(port_, data + received, want, 0) : 0;
            if (len > 0) received += len;
            if (received > 0) break;
        }
    }
    led::notify_activity();
    return received;
}

bool Rs485::write(const uint8_t *data, size_t size) {
    led::notify_activity();
    return uart_write_bytes(port_, data, size) == (int)size;
}
