#include "network/modbus.h"

#include <cstring>

namespace modbus {

static uint16_t crc16(const uint8_t *data, size_t size) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < size; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return crc;
}

int tcp_size(const uint8_t *data, size_t size) {
    if (size >= 4 && (data[2] != 0 || data[3] != 0)) return -1;
    if (size < 6) return 0;
    const size_t length = data[4] << 8 | data[5];  // unit and PDU
    if (length < 2 || length > 1 + PDU_MAX) return -1;
    return 6 + length;
}

size_t tcp_to_rtu(const uint8_t *tcp, size_t size, uint8_t (&rtu)[RTU_MAX]) {
    const size_t length = size - 6;
    memcpy(rtu, tcp + 6, length);
    const uint16_t crc = crc16(rtu, length);
    rtu[length] = crc & 0xFF;
    rtu[length + 1] = crc >> 8;
    return length + 2;
}

bool is_response(const uint8_t *rtu, size_t size, const uint8_t *tcp_request) {
    if (size < 4 || size > RTU_MAX) return false;
    if (rtu[0] != tcp_request[6] || (rtu[1] & 0x7F) != tcp_request[7]) return false;
    return crc16(rtu, size - 2) == (rtu[size - 2] | rtu[size - 1] << 8);
}

static size_t finish(size_t length, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]) {
    memcpy(tcp, tcp_request, 4);
    tcp[4] = length >> 8;
    tcp[5] = length & 0xFF;
    return 6 + length;
}

size_t rtu_to_tcp(const uint8_t *rtu, size_t size, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]) {
    memcpy(tcp + 6, rtu, size - 2);
    return finish(size - 2, tcp_request, tcp);
}

size_t exception(uint8_t code, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]) {
    tcp[6] = tcp_request[6];
    tcp[7] = tcp_request[7] | 0x80;
    tcp[8] = code;
    return finish(3, tcp_request, tcp);
}

}  // namespace modbus
