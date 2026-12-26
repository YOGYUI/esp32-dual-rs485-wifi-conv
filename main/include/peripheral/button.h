/**
 * @file button.h
 * @brief 공장 초기화 버튼 (GPIO28)
 */
#pragma once

namespace button {

/**
 * @brief 버튼 감시를 시작
 *
 * 버튼을 CONFIG_APP_BUTTON_HOLD_MS(기본 5초) 동안 누르고 있으면 저장된 설정과 관리자 계정을 모두 지우고 다시 시작합니다.
 * 버튼을 쓰지 않는 보드(BUTTON_GPIO가 GPIO_NUM_NC)에서는 아무 일도 하지 않습니다.
 * config::init() 뒤에 호출해야 합니다.
 */
void init();

}  // namespace button
