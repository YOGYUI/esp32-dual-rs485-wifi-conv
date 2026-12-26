/**
 * @file account.h
 * @brief 설정 페이지의 관리자 계정
 *
 * 비밀번호 원문은 저장하지 않고 솔트를 넣은 해시만 NVS에 저장합니다. 계정을 바꾸지 않았으면 아무것도 저장되지 않고 기본 계정을 씁니다.
 * config::reset()으로 설정을 지우면 계정도 함께 지워져 기본 계정으로 돌아갑니다.
 */
#pragma once

#include <cstddef>

#include "esp_err.h"

/** 관리자 계정의 확인과 변경 */
namespace account {

/** 처음 상태의 아이디 */
constexpr char DEFAULT_USER[] = "admin";
/** 처음 상태의 비밀번호 */
constexpr char DEFAULT_PASSWORD[] = "admin";
constexpr size_t USER_MAX = 32;      ///< 아이디 최대 길이 (UTF-8 바이트)
constexpr size_t PASSWORD_MIN = 4;   ///< 비밀번호 최소 길이 (바이트)
constexpr size_t PASSWORD_MAX = 64;  ///< 비밀번호 최대 길이 (바이트)

/**
 * @brief 현재 아이디를 가져옴
 * @param[out] name 아이디 (널 문자로 끝남)
 */
void user_name(char (&name)[USER_MAX + 1]);
/** @brief 아직 기본 계정(admin / admin)인지 확인. 페이지의 변경 안내에 사용 */
bool is_default();
/**
 * @brief 아이디와 비밀번호가 맞는지 확인
 *
 * 해시 계산이 필요해 일부러 약간 느립니다. 틀린 횟수 제한은 호출하는 쪽(web_server.cpp)에서 합니다.
 * @return 둘 다 맞으면 true
 */
bool verify(const char *user, const char *password);
/**
 * @brief 계정을 변경하고 저장
 *
 * 길이는 호출하기 전에 확인해야 합니다. 기본 계정과 같은 값으로 바꾸면 저장된 계정을 지웁니다.
 * @return ESP_OK, 또는 NVS 오류
 */
esp_err_t change(const char *user, const char *password);

}  // namespace account
