/**
 * @file led.h
 * @brief 상태 LED와 RS485 통신 LED
 */
#pragma once

/** 상태 LED가 표시하는 동작 상태 */
enum class LedStatus {
    Connecting,    ///< 공유기에 연결 중: 1초 주기로 느리게 깜빡임
    AccessPoint,   ///< SoftAP 동작 중: 1.5초마다 짧게 두 번 깜빡임
    Connected,     ///< 공유기에 연결됨: 계속 켜짐
    FactoryReset,  ///< 공장 초기화 중: 빠르게 깜빡임
};

namespace led {

/** @brief LED 핀을 설정하고 표시 태스크를 시작 */
void init();
/**
 * @brief 상태 LED의 표시를 변경
 *
 * 어느 태스크에서나 호출할 수 있습니다. FactoryReset으로 바뀐 뒤에는 다른 상태로 바뀌지 않습니다.
 * @param status 표시할 상태
 */
void set_status(LedStatus status);
/**
 * @brief RS485 송수신이 있었음을 알려 통신 LED를 한 번 깜빡임
 *
 * 플래그만 세우고 바로 돌아오므로 통신을 늦추지 않습니다. 송신과 수신마다 호출합니다.
 */
void notify_activity();

}  // namespace led
