#pragma once

#include <cstddef>
#include <cstdint>

// Conversion between Modbus TCP and Modbus RTU
namespace modbus {

constexpr size_t TCP_HEADER_SIZE = 7;  // transaction, protocol, length, unit
constexpr size_t PDU_MAX = 253;
constexpr size_t TCP_MAX = TCP_HEADER_SIZE + PDU_MAX;
constexpr size_t RTU_MAX = 1 + PDU_MAX + 2;  // unit, PDU, CRC

constexpr uint8_t EXCEPTION_NO_RESPONSE = 0x0B;

// Size of the complete Modbus TCP message that starts with these bytes.
// 0: more bytes are needed to tell, -1: not Modbus TCP
int tcp_size(const uint8_t *data, size_t size);
// Returns the size of the RTU frame
size_t tcp_to_rtu(const uint8_t *tcp, size_t size, uint8_t (&rtu)[RTU_MAX]);
// Whether this is the complete answer to the request
bool is_response(const uint8_t *rtu, size_t size, const uint8_t *tcp_request);
// Both return the size of the Modbus TCP message
size_t rtu_to_tcp(const uint8_t *rtu, size_t size, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]);
size_t exception(uint8_t code, const uint8_t *tcp_request, uint8_t (&tcp)[TCP_MAX]);

}  // namespace modbus
