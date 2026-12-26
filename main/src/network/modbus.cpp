/**
 * @file modbus.cpp
 * @brief Modbus 메시지 변환의 구현. 바이트 위치의 의미는 modbus.h의 메시지 구조 참고
 */
#include "network/modbus.h"

#include <cstring>

namespace modbus {

/**
 * @brief Modbus RTU의 CRC-16 (초깃값 0xFFFF, 다항식 0xA001)
 * @return CRC. 프레임에는 하위 바이트를 먼저 넣음
 */
static uint16_t crc16(const uint8_t *data, size_t size) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < size; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return crc;
}

/**
 * @brief 메시지의 전체 크기를 판단
 *
 * 프로토콜 번호(2, 3번째 바이트)가 0이 아니거나 길이가 규격을 벗어나면 Modbus TCP가 아닌 것으로 봅니다.
 */
int tcp_size(const uint8_t *data, size_t size) {
    if (size >= 4 && (data[2] != 0 || data[3] != 0)) return -1;
    if (size < 6) return 0;
    const size_t length = data[4] << 8 | data[5];  // 유닛과 PDU의 길이
    if (length < 2 || length > 1 + PDU_MAX) return -1;
    return 6 + length;
}

/** 앞의 6바이트(트랜잭션, 프로토콜, 길이)를 떼고 CRC를 붙임 */
size_t tcp_to_rtu(const uint8_t *tcp, size_t size, uint8_t (&rtu)[RTU_MAX]) {
    const size_t length = size - 6;
    memcpy(rtu, tcp + 6, length);
    const uint16_t crc = crc16(rtu, length);
    rtu[length] = crc & 0xFF;
    rtu[length + 1] = crc >> 8;
    return length + 2;
}

/** 기능 코드의 최상위 비트(0x80)는 예외 응답 표시이므로 빼고 비교 */
bool is_response(const uint8_t *rtu, size_t size, const uint8_t *tcp_request) {
    if (size < 4 || size > RTU_MAX) return false;
    if (rtu[0] != tcp_request[6] || (rtu[1] & 0x7F) != tcp_request[7]) return false;
    return crc16(rtu, size - 2) == (rtu[size - 2] | rtu[size - 1] << 8);
}

/**
 * @brief 응답의 앞 6바이트를 채움. 트랜잭션과 프로토콜은 요청의 값을 복사
 * @param length 유닛과 PDU의 길이
 * @return 메시지의 전체 크기
 */
static size_t finish(size_t length, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]) {
    memcpy(tcp, tcp_request, 4);
    tcp[4] = length >> 8;
    tcp[5] = length & 0xFF;
    return 6 + length;
}

/** CRC 2바이트를 떼고 헤더를 붙임 */
size_t rtu_to_tcp(const uint8_t *rtu, size_t size, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]) {
    memcpy(tcp + 6, rtu, size - 2);
    return finish(size - 2, tcp_request, tcp);
}

/** 유닛, 기능 코드에 0x80을 더한 값, 예외 코드로 된 3바이트 응답 */
size_t exception(uint8_t code, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]) {
    tcp[6] = tcp_request[6];
    tcp[7] = tcp_request[7] | 0x80;
    tcp[8] = code;
    return finish(3, tcp_request, tcp);
}

}  // namespace modbus
