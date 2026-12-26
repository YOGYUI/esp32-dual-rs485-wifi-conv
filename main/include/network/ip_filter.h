/**
 * @file ip_filter.h
 * @brief TCP 포트에 접속할 수 있는 IPv4 주소 목록
 *
 * 주소는 모두 호스트 바이트 순서입니다. 192.168.0.10은 0xC0A8000A입니다.
 */
#pragma once

#include <cstddef>
#include <cstdint>

/** 허용 IP 목록. 설정 구조체에 그대로 들어가고, ranges는 NVS에 바이트 그대로 저장됩니다. */
struct IpFilter {
    static constexpr int RANGES_MAX = 16;    ///< 최대 항목 수
    static constexpr size_t TEXT_SIZE = 19;  ///< "255.255.255.255/32"와 널 문자가 들어가는 크기

    /** 주소 하나 또는 대역 하나. NVS에 저장되는 형식이므로 바꾸면 저장된 목록을 읽을 수 없습니다. */
    struct Range {
        uint32_t address;  ///< 주소, 호스트 바이트 순서
        uint32_t prefix;   ///< 앞에서부터 비교할 비트 수 (1 ~ 32). 32이면 주소 하나
    };

    bool enabled;              ///< false이면 모든 주소를 허용
    uint8_t count;             ///< ranges에서 사용 중인 항목 수
    Range ranges[RANGES_MAX];  ///< 허용 목록

    /**
     * @brief 이 주소의 접속을 허용하는지 확인
     *
     * 사용하도록 켰는데 목록이 비어 있으면 아무도 허용하지 않습니다.
     * @param address 클라이언트 주소, 호스트 바이트 순서
     */
    bool allows(uint32_t address) const;

    /**
     * @brief 문자열을 해석
     * @param text       "192.168.0.10" 또는 "192.168.0.0/24"
     * @param[out] range 해석한 결과. 실패하면 값이 의미 없음
     * @return 형식이 맞으면 true
     */
    static bool parse(const char *text, Range &range);
    /** @brief parse()가 읽을 수 있는 문자열로 변환. 주소 하나이면 "/32"는 쓰지 않음 */
    static void format(const Range &range, char (&text)[TEXT_SIZE]);
};
