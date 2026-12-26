/**
 * @file wifi.h
 * @brief 공유기 연결, SoftAP, 주변 Wi-Fi 검색
 *
 * - 공유기가 설정되어 있으면 연결하고, 끊기면 계속 다시 시도합니다.
 * - 공유기가 설정되지 않았거나 연속으로 연결하지 못하면 SoftAP를 켜 설정 페이지에 접속할 수 있게 합니다.
 * - 공유기에 연결되면 SoftAP를 끕니다. "항상 켜기"로 설정하면 끄지 않습니다.
 */
#pragma once

#include <cstdint>
#include <vector>

#include "esp_err.h"
#include "system/config.h"

/** Wi-Fi 연결 관리 */
namespace wifi {

/**
 * @brief Wi-Fi를 시작
 *
 * 연결을 기다리지 않고 바로 돌아옵니다. 이후의 연결과 재시도는 이벤트에서 처리합니다. 한 번만 호출합니다.
 * @param cfg 공유기, SoftAP 비밀번호, Host Name을 사용
 */
esp_err_t begin(const AppConfig &cfg);

/**
 * @brief 기기 이름. 예: YOG-RS485-XXXXXX
 *
 * Wi-Fi MAC 주소의 마지막 3바이트를 붙여 보드마다 다릅니다. SoftAP와 블루투스의 이름으로 사용합니다.
 */
const char *device_name();
/**
 * @brief 네트워크에서 쓰는 이름. 설정하지 않았으면 기기 이름
 *
 * 공유기에 이 이름으로 표시되고, http://<이름>.local 로 접속할 수 있습니다.
 */
const char *host_name();

/** 현재 연결 상태 */
struct Status {
    bool connected;   ///< 공유기에서 IP 주소를 받은 상태
    char ssid[33];    ///< 연결된 공유기 이름
    int rssi;         ///< 신호 세기 (dBm)
    uint8_t channel;  ///< Wi-Fi 채널
    bool ap_active;   ///< SoftAP가 켜져 있는지
    // 아래 주소는 공유기 연결의 값. 연결이 없으면 SoftAP의 값
    char ip[16];       ///< IP 주소
    char netmask[16];  ///< 서브넷 마스크
    char gateway[16];  ///< 게이트웨이. SoftAP이면 빈 문자열
    char dns[16];      ///< DNS 서버. SoftAP이면 빈 문자열
};
/** @brief 현재 연결 상태를 가져옴. 어느 태스크에서나 호출 가능 */
Status status();
/** @brief 공유기와 연결을 끊고 다시 연결. IP 주소도 다시 받음 */
void reconnect();

/**
 * @brief SoftAP를 항상 켤지 바꾸고 바로 적용
 *
 * 끄면 SoftAP에 접속한 기기는 연결이 끊어지므로, 웹 응답을 보낸 뒤에 호출해야 합니다.
 * @param always true: 계속 켜 둠, false: 공유기에 연결되지 않았을 때만 켬
 */
void set_ap_always(bool always);

/** 검색된 Wi-Fi 하나 */
struct Network {
    char ssid[33];
    int rssi;
    bool secure;       ///< 비밀번호가 필요한지
    uint8_t bssid[6];  ///< 공유기의 MAC 주소
    uint8_t channel;
    uint8_t auth;  ///< 인증 방식, wifi_auth_mode_t 값
};
/**
 * @brief 주변 Wi-Fi 검색을 시작
 *
 * 백그라운드에서 약 10초 걸립니다. 이미 검색 중이면 아무 일도 하지 않습니다.
 */
void start_scan();
/**
 * @brief 지금까지 찾은 Wi-Fi를 가져옴
 * @param[out] networks 신호가 강한 순서의 목록. 같은 이름은 가장 강한 것만 남음
 * @return 아직 검색 중이면 true
 */
bool scan_result(std::vector<Network> &networks);

/**
 * @brief try_router()의 진행 상태
 *
 * None: 시도한 적 없음, Connecting: 연결 중, Connected: 성공, AuthError: 비밀번호 오류 등으로 실패, NotFound: 공유기를 찾지 못함
 */
enum class Attempt { None, Connecting, Connected, AuthError, NotFound };
/**
 * @brief 저장하지 않고 공유기에 연결해 봄. 공유기가 설정되지 않았을 때만 사용
 *
 * 블루투스 설정에서 입력한 값이 맞는지 확인하는 데 사용합니다. 결과는 attempt()로 확인합니다.
 * @return ESP_OK, 이미 연결 중이거나 연결되어 있으면 ESP_ERR_INVALID_STATE
 */
esp_err_t try_router(const char *ssid, const char *password);
/** @brief try_router()의 진행 상태를 가져옴 */
Attempt attempt();

}  // namespace wifi
