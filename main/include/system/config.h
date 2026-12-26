/**
 * @file config.h
 * @brief 설정 값의 구조와 NVS 저장
 *
 * 새 설정을 추가할 때 고칠 곳
 * 1. 이 파일의 ChannelConfig 또는 AppConfig
 * 2. config.cpp의 defaults(), is_valid(), load(), write_all()
 * 3. settings_json.cpp의 to_json(), from_json() 쪽 함수
 * 4. web_server.cpp의 same_serial(), same_tcp() 또는 apply_config() (바뀌었을 때 무엇을 다시 시작할지)
 * 5. main/web/index.html의 입력란과 scripts/web_preview.py의 같은 규칙
 */
#pragma once

#include <cstdint>

#include "definition.h"
#include "esp_err.h"
#include "network/ip_filter.h"

/** 패리티. 숫자는 NVS에 저장되는 값이므로 바꾸지 않습니다. */
enum class Parity : uint8_t { None = 0, Even = 1, Odd = 2 };
/**
 * @brief RS485 송신 시점 제어
 *
 * - None: TCP 데이터를 받는 즉시 송신
 * - Half: 버스에서 수신 중이면 끝날 때까지 기다린 뒤 송신
 * - Full: None과 같음. DE와 /RE가 묶여 있어 이 보드는 동시에 송수신할 수 없음
 */
enum class FlowControl : uint8_t { None = 0, Half = 1, Full = 2 };
/**
 * @brief 데이터 변환 방식
 *
 * - None: 변환 없이 그대로 전달
 * - Modbus: Modbus TCP 서버로 동작하며 버스의 Modbus RTU 기기와 변환
 */
enum class Protocol : uint8_t { None = 0, Modbus = 1 };

/**
 * @brief 최대 수를 넘는 TCP 클라이언트가 접속할 때의 처리
 *
 * - Reject: 새 접속을 거부
 * - Replace: 가장 오래된 접속을 끊고 새 접속을 받음
 */
enum class WhenFull : uint8_t { Reject = 0, Replace = 1 };

constexpr int TCP_CLIENTS_MAX = 8;            ///< 채널당 최대 TCP 클라이언트 수. 늘리면 sdkconfig.defaults의 소켓 수도 늘려야 함
constexpr uint32_t BUFFER_SIZE_MIN = 16;      ///< Buffer Size 최솟값 (바이트)
constexpr uint32_t BUFFER_SIZE_MAX = 2048;    ///< Buffer Size 최댓값 (바이트)
constexpr uint32_t GAP_TIME_MAX_MS = 1000;    ///< Gap Time 최댓값 (ms)
constexpr uint32_t KEEP_ALIVE_MAX_S = 7200;   ///< Keep Alive 최댓값 (초)
constexpr uint32_t TCP_TIMEOUT_MAX_S = 36000; ///< Timeout 최댓값 (초)

/** RS485 채널 하나와 그 TCP 포트의 설정 */
struct ChannelConfig {
    uint32_t baudrate;  ///< 통신 속도 (bps), 300 ~ 5000000
    uint8_t data_bits;  ///< 데이터 비트, 7 또는 8 (Modbus는 8만 가능)
    Parity parity;      ///< 패리티
    uint8_t stop_bits;  ///< 정지 비트, 1 또는 2
    uint16_t tcp_port;  ///< TCP 서버 포트. 80은 설정 페이지가 사용하고, 두 채널이 서로 달라야 함
    uint8_t max_clients;  ///< 최대 클라이언트 수, 1 ~ TCP_CLIENTS_MAX
    WhenFull when_full;    ///< 최대 수를 넘을 때의 처리
    uint16_t keep_alive;   ///< 이만큼(초) 조용한 클라이언트가 살아 있는지 확인, 0: 안 함
    uint16_t tcp_timeout;  ///< 이만큼(초) 양방향 모두 데이터가 없으면 접속을 끊음, 0: 안 함
    uint16_t buffer_size;  ///< RS485 수신을 한 번에 모으는 최대 크기 (바이트)
    uint16_t gap_time;     ///< 프레임의 끝으로 보는 유휴 시간 (ms), 0: 약 4글자 시간
    FlowControl flow_control;  ///< 송신 시점 제어
    Protocol protocol;         ///< 데이터 변환 방식
};

/** 전체 설정. 관리자 계정은 따로 account에서 다룹니다. */
struct AppConfig {
    char sta_ssid[33];  ///< 연결할 공유기. 비어 있으면 아직 설정되지 않은 상태
    char sta_password[65];  ///< 공유기 비밀번호, 또는 16진수 64자의 키
    char ap_password[64];  ///< SoftAP 비밀번호. 비어 있으면 암호 없음
    bool ap_always;        ///< true: 공유기에 연결되어 있어도 SoftAP를 켜 둠, false: 연결되지 않았을 때만 켬
    char host_name[33];    ///< Host Name. 비어 있으면 기기 이름을 사용
    char ntp_server[64];   ///< NTP 서버. 비어 있으면 사용하지 않음
    int16_t utc_offset;    ///< 표시용 시간대 (분). 보드의 시계는 항상 UTC
    IpFilter ip_filter;    ///< TCP 포트에 접속할 수 있는 IP. 설정 페이지에는 적용하지 않음
    ChannelConfig channel[RS485_CHANNEL_COUNT];  ///< 채널별 설정
};

/** 설정의 기본값, 검사, 저장 */
namespace config {

/**
 * @brief NVS를 초기화. 다른 config, account 함수보다 먼저 호출
 *
 * NVS가 손상되었거나 형식이 다르면 지우고 새로 만듭니다(설정은 기본값이 됨).
 */
esp_err_t init();
/** @brief 기본 설정. 일부는 menuconfig(Kconfig.projbuild)에서 바꿀 수 있음 */
AppConfig defaults();
/** @brief 채널 설정과 Host Name이 허용 범위인지 확인 */
bool is_valid(const AppConfig &cfg);
/**
 * @brief Host Name으로 쓸 수 있는지 확인
 *
 * 영문, 숫자, 하이픈으로 32자까지이고 하이픈으로 시작하거나 끝날 수 없습니다. 빈 문자열은 허용합니다.
 */
bool is_valid_host_name(const char *name);
/**
 * @brief 저장된 설정을 읽음
 *
 * 저장되지 않은 항목은 기본값으로 채웁니다. 채널 설정이 잘못되어 있으면 두 채널 모두 기본값을 사용합니다.
 */
AppConfig load();
/**
 * @brief 설정을 저장
 *
 * 저장만 합니다. 실행 중인 기능에 적용하는 일은 web_server.cpp의 apply_config()가 합니다.
 * @return ESP_OK, 값이 잘못되면 ESP_ERR_INVALID_ARG, 또는 NVS 오류
 */
esp_err_t save(const AppConfig &cfg);
/** @brief 저장된 모든 설정과 관리자 계정을 지움 (공장 초기화). 다시 시작해야 적용됨 */
esp_err_t reset();

}  // namespace config
