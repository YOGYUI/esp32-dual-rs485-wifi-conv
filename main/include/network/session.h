/**
 * @file session.h
 * @brief 설정 페이지의 로그인 세션
 *
 * 로그인하면 임의의 토큰을 만들어 쿠키로 보내고, 이후의 요청은 이 토큰으로 확인합니다.
 * 잠금이 없으므로 웹 서버 태스크에서만 사용합니다.
 */
#pragma once

#include <cstddef>

/** 로그인 세션 관리. 웹 서버 태스크 전용 */
namespace session {

constexpr size_t TOKEN_SIZE = 33;  ///< 16진수 32자와 널 문자

/**
 * @brief 세션 저장소를 준비
 *
 * 설정 저장처럼 소프트웨어가 다시 시작한 경우에는 이전 세션을 유지해 로그아웃되지 않게 하고, 그 밖의 경우에는 모두 지웁니다.
 */
void init();
/**
 * @brief 새 세션을 만듦. 자리가 없으면 가장 오래 사용하지 않은 세션을 대신함
 * @param[out] token 쿠키로 보낼 토큰
 */
void create(char (&token)[TOKEN_SIZE]);
/**
 * @brief 유효한 세션인지 확인
 * @param token 쿠키에서 읽은 토큰
 * @param renew true이면 사용한 것으로 보고 만료 시간을 미룸
 */
bool is_valid(const char *token, bool renew);
/** @brief 세션 하나를 끝냄 (로그아웃) */
void remove(const char *token);
/** @brief 모든 세션을 끝냄 (계정 변경, 공장 초기화) */
void remove_all();

}  // namespace session
