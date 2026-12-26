/**
 * @file ble_provisioning.h
 * @brief 블루투스로 공유기 정보를 설정
 */
#pragma once

#include "esp_err.h"

namespace ble_provisioning {

/**
 * @brief 블루투스 설정 서비스를 시작
 *
 * "ESP BLE Provisioning" 앱(Android, iOS)으로 공유기를 설정합니다. 연결에 성공하면 저장하고 다시 시작합니다.
 * CONFIG_APP_BLE_TIMEOUT_MIN분 동안 앱이 접속하지 않으면 블루투스를 끕니다.
 * wifi::begin() 뒤에, 공유기가 설정되지 않았을 때만 호출합니다.
 * @return ESP_OK, 또는 시작하지 못한 이유. 실패해도 SoftAP로는 설정할 수 있습니다.
 */
esp_err_t begin();

}  // namespace ble_provisioning
