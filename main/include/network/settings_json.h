/**
 * @file settings_json.h
 * @brief 설정(AppConfig)과 JSON 사이의 변환
 *
 * 설정 페이지의 API와 설정 내보내기/가져오기가 같은 형식을 사용합니다.
 * { "wifi": {}, "ap": {}, "device": {}, "time": {}, "access": {}, "channels": [{}, {}] }
 */
#pragma once

#include "cJSON.h"
#include "system/config.h"

/** 설정의 JSON 변환과 입력 검사 */
namespace settings_json {

/**
 * @brief 설정을 JSON으로 변환
 * @param cfg       변환할 설정
 * @param passwords true이면 공유기와 SoftAP의 비밀번호도 넣음 (내보내기 전용)
 * @return 새로 만든 JSON. 호출한 쪽에서 cJSON_Delete()로 해제
 */
cJSON *to_json(const AppConfig &cfg, bool passwords = false);

/**
 * @brief 받은 JSON을 검사하고 설정에 반영
 *
 * 들어 있는 항목만 바꾸고 나머지는 그대로 둡니다. 오류가 하나라도 있으면 cfg를 전혀 바꾸지 않습니다.
 * @param json        받은 JSON
 * @param[in,out] cfg 현재 설정이 들어 있는 구조체
 * @return 성공하면 nullptr, 실패하면 오류 코드. 코드에 해당하는 문장은 index.html의 ERRORS에 있음
 */
const char *from_json(const cJSON *json, AppConfig &cfg);

}  // namespace settings_json
