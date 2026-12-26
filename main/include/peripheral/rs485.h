/**
 * @file rs485.h
 * @brief RS485 채널 하나를 다루는 드라이버 (UART + 트랜시버 방향 제어)
 *
 * ESP-IDF UART 드라이버의 RS485 반이중 모드를 사용합니다. 송신할 때 DE를 올리고 내리는 일은 UART 하드웨어가 합니다.
 * 수신은 "프레임" 단위입니다. 회선이 일정 시간 조용해지면 그때까지 받은 데이터를 하나의 프레임으로 돌려줍니다.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "definition.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "system/config.h"

/**
 * @brief RS485 채널 하나
 *
 * 사용 규칙
 * - read(), take_errors(), flush()는 한 태스크에서만 호출합니다.
 * - write()는 읽는 태스크와 다른 태스크에서 동시에 호출해도 됩니다.
 * - restart()를 부르는 동안에는 어떤 태스크도 이 채널을 사용하면 안 됩니다.
 */
class Rs485 {
public:
    /**
     * @brief 모든 트랜시버를 수신 상태로 고정
     *
     * 부팅 직후 핀이 떠 있으면 트랜시버가 버스에 신호를 내보낼 수 있으므로 app_main()에서 가장 먼저 호출합니다.
     * 다시 시작할 때도 수신 상태를 유지하도록 종료 처리 함수를 등록하고, 부트 ROM 로그가 CH1 TXD로 나가지 않게 끕니다.
     */
    static void hold_receive_mode();

    /**
     * @brief UART를 설정하고 수신을 시작
     * @param pins 사용할 UART와 핀
     * @param cfg  통신 속도, 데이터 형식, Gap Time, Flow Control. TCP 관련 값은 사용하지 않습니다.
     * @return ESP_OK, 또는 UART 드라이버의 오류
     */
    esp_err_t begin(const Rs485Pins &pins, const ChannelConfig &cfg);
    /**
     * @brief 다른 설정으로 다시 시작
     *
     * 송신 버퍼에 남은 데이터를 최대 1초 기다린 뒤 드라이버를 지우고 새로 설치합니다.
     * 실패하면 채널이 멈춘 상태가 되며, 이때 read()는 0을, write()는 false를 돌려줍니다.
     * @warning 호출하는 동안 다른 태스크가 이 채널을 사용하면 안 됩니다.
     */
    esp_err_t restart(const ChannelConfig &cfg);
    /**
     * @brief 프레임 하나를 수신
     *
     * 데이터가 올 때까지 기다리고, 회선이 Gap Time 동안 조용하거나 버퍼가 가득 차면 돌아옵니다.
     * 버퍼보다 긴 데이터의 나머지는 다음 호출에서 이어서 나옵니다.
     * @param[out] data 받은 데이터를 넣을 버퍼
     * @param size      버퍼 크기
     * @param timeout   첫 바이트를 기다리는 최대 시간 (틱)
     * @return 받은 바이트 수. 시간 안에 아무것도 오지 않으면 0
     */
    size_t read(uint8_t *data, size_t size, TickType_t timeout = portMAX_DELAY);
    /** 수신 오류 집계 */
    struct Errors {
        uint32_t bytes = 0;   ///< 손상(패리티, 프레임 오류)되거나 잃어버린 바이트 수
        uint32_t frames = 0;  ///< 그런 바이트가 하나 이상 있었던 프레임 수
    };
    /**
     * @brief 지난번 호출 이후의 수신 오류를 가져오고 0으로 되돌림
     *
     * read()를 호출하는 태스크에서만 사용합니다.
     */
    Errors take_errors();
    /**
     * @brief 수신했지만 아직 읽지 않은 데이터를 버림
     *
     * Modbus에서 새 요청을 보내기 전에, 늦게 도착한 이전 응답을 지우는 데 사용합니다.
     */
    void flush();
    /**
     * @brief 데이터를 송신 버퍼에 넣음
     *
     * 실제 송신은 UART가 이어서 하므로 송신이 끝나기 전에 돌아옵니다. 송신 버퍼가 가득 차면 자리가 날 때까지 기다립니다.
     * FlowControl::Half이면 먼저 수신이 끝날 때까지 최대 1초 기다립니다.
     * @param data 보낼 데이터
     * @param size 바이트 수
     * @return 모두 버퍼에 넣었으면 true. 채널이 멈춘 상태이면 false
     */
    bool write(const uint8_t *data, size_t size);
    /**
     * @brief 회선에서 이만큼의 데이터를 전송하는 데 걸리는 시간
     * @param bytes 바이트 수
     * @return 밀리초, 올림
     */
    uint32_t transfer_ms(size_t bytes) const { return bytes * symbol_us_ / 1000 + 1; }

private:
    /**
     * @brief 수신 오류를 집계. 한 프레임 안의 오류가 여러 개여도 프레임은 한 번만 셈
     * @param bytes 손상되거나 잃어버린 바이트 수
     */
    void count_error(size_t bytes);

    Rs485Pins pins_ = {};               ///< restart()에서 다시 쓰기 위해 보관
    uart_port_t port_ = UART_NUM_MAX;   ///< 사용 중인 UART
    Errors errors_;                     ///< take_errors()로 가져가기 전까지의 오류
    bool damaged_ = false;  ///< 지금 받는 프레임을 이미 오류로 셌는지
    QueueHandle_t events_ = nullptr;    ///< UART 이벤트 큐. nullptr이면 채널이 멈춘 상태
    uint32_t symbol_us_ = 0;            ///< 한 글자(시작, 데이터, 패리티, 정지 비트)의 전송 시간 (us)
    TickType_t gap_ticks_ = 0;          ///< 하드웨어의 유휴 감지 뒤에 더 기다릴 시간. 0이면 바로 프레임을 끝냄
    /** 수신 중에 이 시간 동안 이벤트가 없으면 회선이 조용해진 것으로 봄 (안전장치) */
    TickType_t guard_ticks_ = 0;
    bool wait_for_bus_ = false;         ///< FlowControl::Half: 수신이 끝난 뒤에 송신
    std::atomic<bool> receiving_{false};  ///< 프레임을 받는 중이고 아직 끝을 보지 못함
};
