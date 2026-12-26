/**
 * @file ota.h
 * @brief 펌웨어 업데이트(OTA)와 자동 복구
 *
 * 앱 영역 두 개를 번갈아 사용합니다. 새 펌웨어는 쓰지 않는 쪽에 기록하므로 도중에 실패해도 현재 펌웨어는 그대로입니다.
 *
 * 새 펌웨어로 부팅한 뒤에는 confirm()을 호출하기 전까지 "확인 대기" 상태입니다.
 * 이 상태에서 다시 시작하면(오류로 멈춘 경우 포함) 부트로더가 이전 펌웨어로 돌아갑니다. 확인 조건은 main.cpp에 있습니다.
 */
#pragma once

#include <cstddef>
#include <functional>

/** 펌웨어 설치와 확인 */
namespace ota {

/**
 * @brief 펌웨어 데이터를 공급하는 함수
 *
 * 최대 size바이트를 data에 넣고 넣은 바이트 수를 돌려줍니다. 0 이하이면 실패입니다.
 */
using Source = std::function<int(char *data, size_t size)>;

/**
 * @brief 펌웨어 이미지를 설치. 다음에 다시 시작할 때 실행됨
 *
 * 이 프로젝트의 펌웨어인지 먼저 확인하고, 다 받은 뒤에는 이미지의 해시를 검사합니다.
 * @param source 데이터를 공급하는 함수
 * @param size   이미지 전체 크기
 * @return 성공하면 nullptr, 실패하면 설정 페이지에 보낼 오류 코드
 *         (firmware_type, firmware_transfer, firmware_write, firmware_damaged, memory)
 */
const char *install(const Source &source, size_t size);

/** @brief 실행 중인 펌웨어가 새로 설치되어 아직 확인되지 않았는지 */
bool is_pending();
/** 부팅할 때 호출. 설치했던 펌웨어가 아닌 것이 실행 중이면 이전 펌웨어로 돌아온 것이므로 시스템 로그에 남김 */
void log_rollback();
/**
 * @brief 실행 중인 펌웨어를 계속 쓰기로 확정
 *
 * 호출하기 전에 다시 시작하면 부트로더가 이전 펌웨어로 돌아갑니다. 이미 확정된 상태이면 아무 일도 하지 않습니다.
 */
void confirm();

}  // namespace ota
