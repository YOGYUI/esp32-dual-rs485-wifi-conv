/**
 * @file main.cpp
 * @brief 프로그램의 시작점. 각 기능을 순서대로 시작하고 새 펌웨어를 확인함
 *
 * 전체 구조
 * - peripheral: 하드웨어 (rs485, led, button)
 * - network: 통신 (wifi, tcp_bridge, web_server, ble_provisioning, time_sync 등)
 * - system: 설정 저장(config), 관리자 계정(account), 펌웨어 업데이트(ota), 시스템 로그(event_log)
 * - web/index.html: 설정 페이지. 펌웨어 안에 포함됨
 *
 * 데이터 흐름
 * - RS485 -> TCP: Rs485::read() -> TcpBridge::run_rs485() -> broadcast() -> 모든 클라이언트
 * - TCP -> RS485: TcpBridge::poll_sockets() -> receive() -> Rs485::write()
 *
 * 직접 만든 태스크와 우선순위 (숫자가 클수록 먼저 실행, 코어는 하나)
 * - 6: rs485_1, rs485_2 (RS485 수신은 늦어지면 안 됨)
 * - 5: tcp1, tcp2 (다시 시작할 때 잠깐 만드는 restart, reconnect도 같음)
 * - 4: 웹 서버
 * - 3: button, scan(검색 중에만), ble_prov(공유기가 설정되지 않았을 때만)
 * - 2: led
 */
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network/ble_provisioning.h"
#include "network/tcp_bridge.h"
#include "network/time_sync.h"
#include "network/web_server.h"
#include "network/wifi.h"
#include "peripheral/button.h"
#include "peripheral/led.h"
#include "peripheral/rs485.h"
#include "system/config.h"
#include "system/event_log.h"
#include "system/ota.h"

static const char *TAG = "main";
/** 새 펌웨어가 공유기에 연결할 때까지 기다리는 시간 (초). 공유기가 함께 켜지는 경우도 고려한 값 */
static constexpr int NEW_FIRMWARE_CONNECT_S = 180;

/** 채널별 RS485 드라이버. 브리지가 계속 참조하므로 전역으로 둠 */
static Rs485 s_rs485[RS485_CHANNEL_COUNT];
/** 채널별 브리지. 웹 서버가 계속 참조하므로 전역으로 둠 */
static TcpBridge s_bridge[RS485_CHANNEL_COUNT];

/**
 * @brief 부팅 후 ESP-IDF가 호출하는 함수
 *
 * 시작 순서가 중요합니다.
 * 1. 트랜시버를 수신 상태로 고정 (버스에 잡음을 내보내지 않도록 가장 먼저)
 * 2. 시스템 로그 (이후의 모든 일을 기록할 수 있도록 일찍 시작), LED, 설정 저장소, 버튼. 버튼은 이후 단계가 실패해도 초기화할 수 있도록 일찍 시작
 * 3. Wi-Fi (연결은 백그라운드에서 진행)
 * 4. 채널별 RS485와 TCP 브리지
 * 5. 웹 서버, NTP. 공유기가 설정되지 않았으면 블루투스 설정도 시작
 * 6. 새 펌웨어라면 정상 동작을 확인한 뒤 확정
 *
 * 함수가 끝나면 이 태스크는 사라지고 나머지 태스크가 계속 동작합니다.
 */
extern "C" void app_main() {
    Rs485::hold_receive_mode();
    event_log::init();
    ota::log_rollback();
    led::init();
    ESP_ERROR_CHECK(config::init());
    button::init();

    const AppConfig cfg = config::load();
    ESP_ERROR_CHECK(wifi::begin(cfg));

    static const char PARITY[] = {'N', 'E', 'O'};
    for (int i = 0; i < RS485_CHANNEL_COUNT; i++) {
        const ChannelConfig &ch = cfg.channel[i];
        ESP_LOGI(TAG, "CH%d: %lu %u%c%u, %s TCP port %u", i + 1, (unsigned long)ch.baudrate, ch.data_bits,
                 PARITY[(int)ch.parity], ch.stop_bits, ch.protocol == Protocol::Modbus ? "Modbus" : "transparent",
                 ch.tcp_port);
        ESP_ERROR_CHECK(s_rs485[i].begin(RS485_PINS[i], ch));
        s_bridge[i].set_ip_filter(cfg.ip_filter);
        ESP_ERROR_CHECK(s_bridge[i].begin(i, s_rs485[i], ch));
    }
    ESP_ERROR_CHECK(web::begin(s_bridge));
    if (cfg.sta_ssid[0] != '\0') time_sync::begin(cfg.ntp_server);

    if (cfg.sta_ssid[0] == '\0') {
        const esp_err_t err = ble_provisioning::begin();
        if (err != ESP_OK) ESP_LOGE(TAG, "Bluetooth (%s)", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "free heap %lu bytes", (unsigned long)esp_get_free_heap_size());

    // 새 펌웨어가 오류로 멈추거나 공유기에 연결하지 못하면 이전 펌웨어로 돌아감.
    // 그대로 두면 Wi-Fi로 고칠 방법이 없기 때문. 확정하기 전에 다시 시작하면 부트로더가 되돌림
    vTaskDelay(pdMS_TO_TICKS(10000));
    for (int s = 10; ota::is_pending() && cfg.sta_ssid[0] != '\0' && !wifi::status().connected; s++) {
        if (s >= NEW_FIRMWARE_CONNECT_S) {
            ESP_LOGE(TAG, "no connection with the new firmware, going back");
            event_log::add(Event::Restart, (uint16_t)RestartCause::NoConnection);
            esp_restart();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ota::confirm();
}
