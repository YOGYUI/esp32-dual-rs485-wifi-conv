/**
 * @file hardware.h
 * @brief 보드 배선(GPIO 번호) 정의
 *
 * 다른 보드로 옮기거나 배선을 바꿀 때는 이 파일만 고치면 됩니다.
 * 예약된 핀을 쓰거나 같은 핀을 두 번 지정하면 definition.h의 static_assert가 빌드를 멈춥니다.
 *
 * 대상 모듈: ESP32-C5-WROOM-1U-N8R8
 * - GPIO13, 14: USB (사용 불가)
 * - GPIO15 ~ 22: 플래시와 PSRAM (사용 불가)
 */
#pragma once

#include "driver/gpio.h"

// RS485 채널 1 (UART0)
constexpr gpio_num_t CH1_TXD_GPIO = GPIO_NUM_11;  ///< CH1 송신 데이터 (트랜시버 DI)
constexpr gpio_num_t CH1_RXD_GPIO = GPIO_NUM_12;  ///< CH1 수신 데이터 (트랜시버 RO)
constexpr gpio_num_t CH1_RTS_GPIO = GPIO_NUM_24;  ///< CH1 방향 (DE와 /RE를 묶어 연결), High면 송신. 10k 풀다운

// RS485 채널 2 (UART1)
constexpr gpio_num_t CH2_TXD_GPIO = GPIO_NUM_0;   ///< CH2 송신 데이터
constexpr gpio_num_t CH2_RXD_GPIO = GPIO_NUM_1;   ///< CH2 수신 데이터
constexpr gpio_num_t CH2_RTS_GPIO = GPIO_NUM_23;  ///< CH2 방향, High면 송신. 10k 풀다운

// LED와 버튼. 없으면 GPIO_NUM_NC로 지정
constexpr gpio_num_t STATUS_LED_GPIO = GPIO_NUM_25;    ///< 동작 상태 LED
constexpr gpio_num_t ACTIVITY_LED_GPIO = GPIO_NUM_26;  ///< RS485 통신 LED
constexpr bool LED_ACTIVE_HIGH = true;               ///< true: High일 때 LED가 켜짐

constexpr gpio_num_t BUTTON_GPIO = GPIO_NUM_28;  ///< 공장 초기화 버튼, 누르면 Low
