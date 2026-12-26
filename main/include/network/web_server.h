/**
 * @file web_server.h
 * @brief 설정 페이지와 API를 제공하는 웹 서버
 */
#pragma once

#include "definition.h"
#include "esp_err.h"
#include "network/tcp_bridge.h"

/** 설정 페이지 웹 서버 */
namespace web {

/**
 * @brief 80번 포트에서 웹 서버를 시작
 * @param bridges 통계를 읽고 설정을 적용할 채널별 브리지. 프로그램이 끝날 때까지 유효해야 함
 * @return ESP_OK, 또는 시작하지 못한 이유
 */
esp_err_t begin(TcpBridge (&bridges)[RS485_CHANNEL_COUNT]);

}  // namespace web
