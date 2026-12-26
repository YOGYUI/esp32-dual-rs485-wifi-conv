/**
 * @file modbus.h
 * @brief Modbus TCP와 Modbus RTU 사이의 메시지 변환
 *
 * 통신은 하지 않고 바이트 배열만 바꿉니다. 요청을 보내고 응답을 기다리는 일은 tcp_bridge.cpp가 합니다.
 *
 * 메시지 구조
 * - TCP: 트랜잭션(2) + 프로토콜(2, 항상 0) + 길이(2) + 유닛(1) + PDU
 * - RTU: 유닛(1) + PDU + CRC(2, 하위 바이트 먼저)
 */
#pragma once

#include <cstddef>
#include <cstdint>

/** Modbus 메시지 변환 */
namespace modbus {

constexpr size_t TCP_HEADER_SIZE = 7;  ///< 트랜잭션, 프로토콜, 길이, 유닛
constexpr size_t PDU_MAX = 253;         ///< 기능 코드와 데이터의 최대 크기 (Modbus 규격)
constexpr size_t TCP_MAX = TCP_HEADER_SIZE + PDU_MAX;  ///< Modbus TCP 메시지 최대 크기
constexpr size_t RTU_MAX = 1 + PDU_MAX + 2;  ///< RTU 프레임 최대 크기: 유닛, PDU, CRC

/** 예외 코드 0x0B: 게이트웨이 뒤의 기기가 응답하지 않음 */
constexpr uint8_t EXCEPTION_NO_RESPONSE = 0x0B;

/**
 * @brief 이 바이트로 시작하는 Modbus TCP 메시지의 전체 크기
 *
 * TCP는 메시지 경계를 지키지 않으므로, 받은 데이터에서 메시지 하나를 잘라낼 때 사용합니다.
 * @param data 받은 데이터
 * @param size 받은 바이트 수
 * @return 전체 크기. 아직 판단할 수 없으면 0, Modbus TCP가 아니면 -1
 */
int tcp_size(const uint8_t *data, size_t size);
/**
 * @brief Modbus TCP 요청을 RTU 프레임으로 변환 (헤더를 떼고 CRC를 붙임)
 * @param tcp      완전한 Modbus TCP 메시지
 * @param size     tcp_size()가 돌려준 크기
 * @param[out] rtu RTU 프레임
 * @return RTU 프레임의 크기
 */
size_t tcp_to_rtu(const uint8_t *tcp, size_t size, uint8_t (&rtu)[RTU_MAX]);
/**
 * @brief 받은 데이터가 요청에 대한 완전한 응답인지 확인
 *
 * 유닛 번호와 기능 코드가 요청과 같고 CRC가 맞아야 합니다. 예외 응답도 응답으로 봅니다.
 * @param rtu         지금까지 받은 RTU 데이터
 * @param size        받은 바이트 수
 * @param tcp_request 원래의 Modbus TCP 요청
 */
bool is_response(const uint8_t *rtu, size_t size, const uint8_t *tcp_request);
/**
 * @brief RTU 응답을 Modbus TCP 응답으로 변환. is_response()로 확인한 뒤에 사용
 * @param rtu         RTU 응답
 * @param size        RTU 응답의 크기 (CRC 포함)
 * @param tcp_request 원래의 요청. 트랜잭션 번호를 그대로 돌려주기 위해 필요
 * @param[out] tcp    Modbus TCP 응답
 * @return Modbus TCP 메시지의 크기
 */
size_t rtu_to_tcp(const uint8_t *rtu, size_t size, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]);
/**
 * @brief Modbus TCP 예외 응답을 만듦
 * @param code        예외 코드
 * @param tcp_request 원래의 요청
 * @param[out] tcp    예외 응답
 * @return Modbus TCP 메시지의 크기
 */
size_t exception(uint8_t code, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]);

}  // namespace modbus
