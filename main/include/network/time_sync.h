/**
 * @file time_sync.h
 * @brief NTP 서버로 시간 맞추기
 *
 * 상태 화면에 시간을 표시하는 데만 사용합니다. 시간을 몰라도 통신에는 영향이 없습니다.
 */
#pragma once

#include <cstdint>

/** NTP 시간 동기화 */
namespace time_sync {

/**
 * @brief 동기화를 시작. 다시 호출하면 새 서버로 다시 시작함
 * @param server 서버 주소. 빈 문자열이면 사용하지 않음
 */
void begin(const char *server);
/**
 * @brief 현재 시각
 * @return 1970년부터의 초 (UTC). 아직 시간을 모르면 0
 */
int64_t now();
/**
 * @brief 서버의 마지막 응답 이후 지난 시간
 * @return 초. 부팅한 뒤 응답을 받은 적이 없으면 -1
 */
int64_t last_sync_age();

}  // namespace time_sync
