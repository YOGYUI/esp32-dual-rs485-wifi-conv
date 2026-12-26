/**
 * @file ip_filter.cpp
 * @brief 허용 IP 목록의 비교와 문자열 변환
 */
#include "network/ip_filter.h"

#include <cstdio>

/** prefix만큼의 앞쪽 비트가 같은 항목이 하나라도 있으면 허용. prefix가 1 이상이어야 시프트가 안전함 */
bool IpFilter::allows(uint32_t address) const {
    if (!enabled) return true;
    for (int i = 0; i < count; i++) {
        const uint32_t mask = UINT32_MAX << (32 - ranges[i].prefix);
        if ((address & mask) == (ranges[i].address & mask)) return true;
    }
    return false;
}

/**
 * @brief 10진수 하나를 읽음
 *
 * "010"처럼 0으로 시작하는 수는 8진수로 오해할 수 있어 거부합니다.
 * @param[in,out] text 읽을 위치. 읽은 뒤에는 숫자 바로 뒤를 가리킴
 * @param max          허용하는 최댓값
 * @param[out] value   읽은 값
 * @return 올바른 숫자이면 true
 */
static bool parse_number(const char *&text, uint32_t max, uint32_t &value) {
    const char *start = text;
    value = 0;
    while (*text >= '0' && *text <= '9') {
        value = value * 10 + (*text++ - '0');
        if (value > max) return false;
    }
    return text != start && (*start != '0' || text == start + 1);
}

/** 점으로 나뉜 숫자 네 개와 선택적인 "/비트 수"를 읽음. 뒤에 다른 글자가 남아 있으면 실패 */
bool IpFilter::parse(const char *text, Range &range) {
    range = {0, 32};
    for (int i = 0; i < 4; i++) {
        uint32_t part;
        if (i > 0 && *text++ != '.') return false;
        if (!parse_number(text, 255, part)) return false;
        range.address = range.address << 8 | part;
    }
    if (*text == '/') {
        text++;
        if (!parse_number(text, 32, range.prefix) || range.prefix == 0) return false;
    }
    return *text == '\0';
}

/** 주소를 문자열로 바꾸고, 대역이면 "/비트 수"를 붙임 */
void IpFilter::format(const Range &range, char (&text)[TEXT_SIZE]) {
    const auto part = [&](int shift) { return (unsigned)(range.address >> shift & 0xFF); };
    const int len = snprintf(text, sizeof(text), "%u.%u.%u.%u", part(24), part(16), part(8), part(0));
    if (range.prefix < 32) snprintf(text + len, sizeof(text) - len, "/%u", (unsigned)range.prefix);
}
