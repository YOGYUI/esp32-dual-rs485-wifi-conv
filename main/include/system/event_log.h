/**
 * @file event_log.h
 * @brief 시스템 로그 (부팅, Wi-Fi, TCP 접속, 로그인 등)
 *
 * 문장 대신 16바이트짜리 기록을 저장하고, 문장은 설정 페이지(index.html의 LOG_TEXT)가 만듭니다.
 *
 * 저장 위치는 다시 시작해도 지워지지 않는 LP RAM입니다. 오류로 멈춘 뒤에도 남지만 전원이 꺼지면 사라집니다.
 * 꽉 차면 오래된 것부터 덮어씁니다. 접속 기록이 많아도 부팅과 Wi-Fi 기록이 밀려나지 않도록 두 묶음으로 나눕니다.
 * 바로 앞과 같은 기록은 새로 저장하지 않고 횟수만 늘립니다.
 *
 * 새 종류를 추가할 때 고칠 곳
 * 1. Event의 COUNT 바로 앞 (중간에 넣으면 저장되어 있던 기록의 의미가 바뀜)
 * 2. event_log.cpp의 NAMES
 * 3. index.html의 LOG_TEXT와 영어 번역
 */
#pragma once

#include <cstddef>
#include <cstdint>

/** 기록의 종류. 괄호 안은 함께 저장하는 값 */
enum class Event : uint8_t {
    // 시스템
    Boot,               ///< 부팅 (value: esp_reset_reason_t, data: 빌드 번호)
    Restart,            ///< 다시 시작을 요청함 (value: RestartCause)
    SettingsSaved,      ///< 설정을 저장함
    FactoryReset,       ///< 공장 초기화 (value: 0 웹, 1 버튼)
    FirmwareInstalled,  ///< 새 펌웨어를 설치함 (data: 빌드 번호)
    FirmwareFailed,     ///< 펌웨어 설치에 실패함
    FirmwareConfirmed,  ///< 새 펌웨어를 정상으로 확정함 (data: 빌드 번호)
    FirmwareRolledBack, ///< 이전 펌웨어로 돌아감 (data: 실패한 빌드 번호)
    // Wi-Fi
    WifiConnected,      ///< 공유기에 연결됨 (data: 받은 IP, value: 신호 세기의 절댓값)
    WifiDisconnected,   ///< 연결이 끊기거나 실패함 (value: wifi_err_reason_t)
    WifiNoAddress,      ///< 공유기에서 IP 주소를 받지 못함
    ApStarted,          ///< SoftAP를 켬
    ApStopped,          ///< SoftAP를 끔
    // TCP 클라이언트 (channel, data: IP, value: 포트)
    ClientConnected,    ///< 접속
    ClientClosed,       ///< 클라이언트가 접속을 끊음
    ClientError,        ///< 연결 오류 (Keep Alive에 응답 없음 포함)
    ClientTimeout,      ///< 정해진 시간 동안 데이터가 없어 끊음
    ClientSlow,         ///< 데이터를 제때 받지 못해 끊음
    ClientReplaced,     ///< 새 접속을 받으려고 끊음
    ClientRemoved,      ///< 허용 IP에서 빠져 끊음
    ClientRestart,      ///< TCP 설정을 바꿔 끊음
    ClientNotModbus,    ///< Modbus TCP가 아닌 데이터를 보내 끊음
    ClientRefused,      ///< 최대 수를 넘어 거부함 (포트 없음)
    ClientBlocked,      ///< 허용되지 않은 IP라서 거부함 (포트 없음)
    // 설정 페이지 (data: IP)
    Login,              ///< 로그인
    LoginFailed,        ///< 비밀번호가 틀림
    LoginLocked,        ///< 여러 번 틀려 로그인을 잠시 막음
    AccountChanged,     ///< 관리자 계정을 바꿈
    COUNT
};

/** Event::Restart의 이유 */
enum class RestartCause : uint16_t {
    Settings = 0,      ///< 설정을 바꿈
    User = 1,          ///< 설정 페이지에서 요청함
    Firmware = 2,      ///< 새 펌웨어를 실행하기 위해
    Provisioned = 3,   ///< 블루투스로 공유기를 설정함
    NoConnection = 4,  ///< 새 펌웨어가 공유기에 연결하지 못해 되돌리기 위해
};

/** 시스템 로그 */
namespace event_log {

/** 기록 하나. LP RAM에 이 모양 그대로 저장되므로, 바꾸면 event_log.cpp의 MAGIC도 바꿔야 합니다. */
struct Record {
    uint32_t seq;          ///< 순서 번호. 계속 증가하며 횟수가 늘 때도 새 번호를 받음
    uint32_t time;         ///< 1970년부터의 초(UTC). 시각을 모를 때는 부팅 후 초
    uint32_t data;         ///< 종류별 값. IP 주소는 호스트 바이트 순서
    uint16_t value;        ///< 종류별 값
    uint16_t event : 6;    ///< Event
    uint16_t channel : 2;  ///< 1, 2: RS485 채널, 0: 해당 없음
    uint16_t repeat : 8;   ///< 이어서 일어난 횟수, 1부터
};
static_assert(sizeof(Record) == 16);
static_assert((int)Event::COUNT <= 64, "Record::event has 6 bits");

/**
 * @brief 이전 기록을 확인하고 부팅 기록을 남김
 *
 * 전원을 켠 경우나 내용이 손상된 경우에는 모두 지우고 새로 시작합니다. 다른 함수보다 먼저 한 번 호출합니다.
 */
void init();
/**
 * @brief 기록을 추가. 어느 태스크에서나 호출할 수 있지만 인터럽트에서는 안 됨
 * @param event   종류
 * @param value   종류별 값
 * @param data    종류별 값
 * @param channel RS485 채널 (1, 2), 없으면 0
 */
void add(Event event, uint16_t value = 0, uint32_t data = 0, int channel = 0);
/**
 * @brief 기록을 오래된 순서로 읽음
 * @param after        이 번호보다 뒤의 기록만 읽음. 0이면 처음부터
 * @param[out] records 읽은 기록
 * @param max          최대 개수
 * @return 읽은 개수. 0이면 더 없음
 */
size_t read(uint32_t after, Record *records, size_t max);
/** 모든 기록을 지움 */
void clear();
/** 기록 묶음의 번호. 지우거나 새로 시작하면 바뀌므로, 페이지가 가진 목록을 버려야 하는지 알 수 있음 */
uint32_t id();
/** 시각을 알게 되었을 때 호출. 이번 부팅에서 "부팅 후 초"로 남긴 기록을 실제 시각으로 바꿈 */
void on_time_known();
/** 종류의 이름. 웹 API에서 사용 */
const char *name(Event event);
/** 실행 중인 펌웨어의 빌드 번호 (ELF 해시의 앞 4바이트). 상태 화면의 값과 같음 */
uint32_t build_id();

}  // namespace event_log
