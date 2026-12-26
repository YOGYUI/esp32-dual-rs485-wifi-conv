/**
 * @file rs485.cpp
 * @brief RS485 드라이버의 구현
 *
 * 프레임의 끝을 찾는 방법
 * 1. UART 하드웨어가 약 4글자 시간 동안 수신이 없으면 "유휴" 이벤트를 보냅니다.
 * 2. Gap Time이 0이면 이때 바로 프레임을 끝냅니다.
 * 3. Gap Time이 있으면 이벤트 뒤에 그만큼 더 기다리고, 그 사이에 데이터가 오면 같은 프레임으로 이어 붙입니다.
 */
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

/** 드라이버의 수신 버퍼 크기 (바이트). TCP 쪽이 잠시 늦어도 잃어버리지 않을 여유 */
static constexpr int RX_BUFFER_SIZE = 4096;
/** 드라이버의 송신 버퍼 크기 (바이트) */
static constexpr int TX_BUFFER_SIZE = 4096;
/** UART 이벤트 큐의 길이 */
static constexpr int EVENT_QUEUE_SIZE = 64;
/** 프레임의 끝으로 보는 유휴 시간 (글자 수). Modbus RTU 규격은 3.5글자 */
static constexpr uint8_t IDLE_SYMBOLS = 4;
/**
 * @brief 이벤트를 일으키는 FIFO 바이트 수의 하한
 *
 * 드라이버는 프레임의 끝을 찾으려고 FIFO에 항상 한 바이트를 남깁니다. 그래서 1로 하면 처리되지 않습니다.
 */
static constexpr uint32_t FIFO_THRESHOLD_MIN = 2;
/** 이벤트를 일으키는 FIFO 바이트 수의 상한. FIFO(128바이트)가 넘치기 전에 처리할 여유를 둠 */
static constexpr uint32_t FIFO_THRESHOLD_MAX = 120;
/** Half: 송신 전에 버스가 비기를 기다리는 최대 시간. 쉬지 않고 보내는 기기가 있어도 송신이 영원히 막히지 않게 함 */
static constexpr uint32_t BUS_WAIT_MS = 1000;

/** 채널 설정을 ESP-IDF의 UART 설정으로 변환 */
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

/** DE 핀을 UART에서 떼어 일반 출력 Low로 바꿔 송신기를 끔 */
static void disable_transmitter(gpio_num_t rts) {
    gpio_set_level(rts, 0);
    esp_rom_gpio_connect_out_signal(rts, SIG_GPIO_OUT_IDX, false, false);
}

/**
 * @brief 다시 시작하기 직전에 호출되는 종료 처리 함수
 *
 * DE를 Low로 고정(hold)합니다. 고정하지 않으면 다시 시작하는 동안 핀이 떠서 트랜시버가 송신 상태가 될 수 있습니다.
 */
static void hold_during_restart() {
    for (const auto &pins : RS485_PINS) {
        disable_transmitter(pins.rts);
        gpio_hold_en(pins.rts);
    }
}

/** DE를 Low 출력으로 만든 뒤에 고정을 풀어, 레벨이 흔들리는 순간이 없게 함 */
void Rs485::hold_receive_mode() {
    for (const auto &pins : RS485_PINS) {
        gpio_set_level(pins.rts, 0);
        gpio_set_direction(pins.rts, GPIO_MODE_OUTPUT);
        gpio_hold_dis(pins.rts);
    }
    ESP_ERROR_CHECK(esp_register_shutdown_handler(hold_during_restart));
    // 부트 ROM은 로그를 CH1의 TXD 핀으로 출력함. 전원을 끌 때까지 이후의 모든 재시작에서
    // 로그를 끔. 종료 처리 함수가 실행되지 않는 비정상 재시작에도 적용됨
    esp_deep_sleep_disable_rom_logging();
}

/**
 * @brief 설정에 맞춰 시간 값을 계산하고 UART 드라이버를 설치
 *
 * threshold는 FIFO에 몇 바이트가 모이면 이벤트를 받을지를 정합니다. 작을수록 수신이 시작된 것을 빨리 알지만 인터럽트가 늘어납니다.
 * - Half: 약 1ms 안에 수신을 알아차려 송신과 겹치지 않게 함
 * - Gap Time 사용: 간격의 1/4 안에 다음 데이터를 알아차리게 함
 */
esp_err_t Rs485::begin(const Rs485Pins &pins, const ChannelConfig &cfg) {
    pins_ = pins;
    port_ = pins.port;
    gap_ticks_ = 0;
    receiving_ = false;
    wait_for_bus_ = cfg.flow_control == FlowControl::Half;

    const uint32_t bits = 1 + cfg.data_bits + (cfg.parity != Parity::None) + cfg.stop_bits;
    symbol_us_ = (bits * 1000000 + cfg.baudrate - 1) / cfg.baudrate;
    // 간격을 재고 버스 충돌을 피할 수 있을 만큼 프레임의 시작을 일찍 알아차려야 함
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
    // 이 모드가 RTS를 Low로 만듦. 핀을 연결하기 전에 해야 DE가 잠깐 High가 되지 않음
    ESP_RETURN_ON_ERROR(uart_set_mode(port_, UART_MODE_RS485_HALF_DUPLEX), TAG, "mode");
    ESP_RETURN_ON_ERROR(uart_set_pin(port_, pins.txd, pins.rxd, pins.rts, UART_PIN_NO_CHANGE), TAG, "pins");
    ESP_RETURN_ON_ERROR(uart_enable_intr_mask(port_, UART_INTR_FRAM_ERR), TAG, "interrupts");
    // 송신하는 동안 트랜시버의 RO가 떠 있으므로 풀업이 필요함
    ESP_RETURN_ON_ERROR(gpio_pullup_en(pins.rxd), TAG, "pull-up");
    ESP_RETURN_ON_ERROR(uart_set_rx_timeout(port_, IDLE_SYMBOLS), TAG, "timeout");
    ESP_RETURN_ON_ERROR(uart_set_rx_full_threshold(port_, (int)threshold), TAG, "threshold");
    // 프레임 길이가 threshold의 배수여도 끝을 알려 주게 함
    uart_set_always_rx_timeout(port_, true);
    return uart_flush_input(port_);
}

/** events_를 nullptr로 만들어 두므로, 실패하면 read()와 write()가 아무 일도 하지 않음 */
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

/** damaged_로 같은 프레임을 두 번 세지 않게 함. damaged_는 read()가 끝날 때 풀림 */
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

/**
 * @brief 프레임 하나를 수신
 *
 * 반복할 때마다 (1) 드라이버 버퍼에 있는 데이터를 옮기고 (2) 다음 이벤트를 기다립니다. 기다리는 시간은 상태에 따라 다릅니다.
 * - 수신 중(receiving_): guard_ticks_. 끝을 알리는 이벤트를 놓친 경우를 대비한 안전장치
 * - 아직 받은 것이 없음: 호출한 쪽이 준 timeout
 * - 유휴를 확인한 뒤: gap_ticks_. 이 안에 데이터가 더 오면 같은 프레임
 *
 * 수신이 밀려 넘치면 앞뒤가 끊긴 데이터를 전달하지 않도록 받은 것을 모두 버리고 오류로 셉니다.
 */
size_t Rs485::read(uint8_t *data, size_t size, TickType_t timeout) {
    if (!events_) {  // 다시 시작하는 데 실패한 상태
        vTaskDelay(std::min(timeout, pdMS_TO_TICKS(1000)));
        return 0;
    }
    size_t received = 0;
    while (true) {
        // 지난번 호출에서 남은 데이터는 새 이벤트가 없으므로 먼저 확인
        size_t buffered = 0;
        uart_get_buffered_data_len(port_, &buffered);
        if (buffered > 0) {
            const int len = uart_read_bytes(port_, data + received, std::min(buffered, size - received), 0);
            if (len > 0) received += len;
            if (received == size) break;
        }

        // 충돌 뒤에 드라이버가 FIFO를 비우면 프레임의 끝이 보고되지 않을 수 있어 guard_ticks_가 필요함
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

/** 버퍼와 이벤트를 함께 비움. 이벤트만 남으면 데이터 없는 수신으로 오해할 수 있음 */
void Rs485::flush() {
    if (!events_) return;
    uart_flush_input(port_);
    xQueueReset(events_);
    receiving_ = false;
}

/** Half이면 1ms 간격으로 수신이 끝났는지 확인한 뒤 송신 버퍼에 넣음 */
bool Rs485::write(const uint8_t *data, size_t size) {
    if (!events_) return false;
    if (wait_for_bus_) {
        for (uint32_t ms = 0; receiving_ && ms < BUS_WAIT_MS; ms++) vTaskDelay(pdMS_TO_TICKS(1));
    }
    led::notify_activity();
    return uart_write_bytes(port_, data, size) == (int)size;
}
