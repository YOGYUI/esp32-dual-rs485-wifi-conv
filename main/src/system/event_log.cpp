/**
 * @file event_log.cpp
 * @brief 시스템 로그의 구현. 구조는 event_log.h 참고
 */
#include "system/event_log.h"

#include <cstring>
#include <mutex>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "network/time_sync.h"

/** 저장된 내용이 이 구조라는 표시. Record나 Storage를 바꾸면 이 값도 바꿈 */
static constexpr uint32_t MAGIC = 0x4C4F4731;
/** 묶음 하나의 기록 수. 전체는 두 배 */
static constexpr uint32_t RING_SIZE = 256;
/** 이보다 작은 시각은 "부팅 후 초"를 뜻함 */
static constexpr uint32_t EARLIEST = 1700000000;

/** 고리 모양의 저장 공간. 꽉 차면 가장 오래된 자리를 덮어씀 */
struct Ring {
    uint32_t next;   ///< 다음에 쓸 자리
    uint32_t count;  ///< 저장된 기록 수
    event_log::Record records[RING_SIZE];

    /** 오래된 순서로 i번째 기록 */
    event_log::Record &at(uint32_t i) { return records[(next + RING_SIZE - count + i) % RING_SIZE]; }
};

/** LP RAM에 두는 전체 내용 */
struct Storage {
    uint32_t magic;
    uint32_t id;    ///< event_log::id()
    uint32_t seq;   ///< 마지막으로 사용한 순서 번호
    Ring rings[2];  ///< 0: 시스템과 Wi-Fi, 1: TCP 접속과 로그인
};

// 부팅할 때 지워지지 않는 변수. 전원을 처음 켜면 임의의 값이 들어 있음
static RTC_NOINIT_ATTR Storage s_log;
static std::mutex s_mutex;         ///< s_log를 보호
static uint32_t s_first_seq;       ///< 이번 부팅의 첫 순서 번호

/** 종류의 이름. Event와 같은 순서 */
static const char *const NAMES[] = {
    "boot", "restart", "settings_saved", "factory_reset", "firmware_installed", "firmware_failed", "firmware_confirmed",
    "firmware_rolled_back",
    "wifi_connected", "wifi_disconnected", "wifi_no_address", "ap_started", "ap_stopped",
    "client_connected", "client_closed", "client_error", "client_timeout", "client_slow", "client_replaced",
    "client_removed", "client_restart", "client_not_modbus", "client_refused", "client_blocked",
    "login", "login_failed", "login_locked", "account_changed",
};
static_assert(sizeof(NAMES) / sizeof(NAMES[0]) == (size_t)Event::COUNT);

/** 부팅한 뒤 지난 시간 (초) */
static uint32_t uptime() { return (uint32_t)(esp_timer_get_time() / 1000000); }

/** 모두 지우고 새 번호를 붙임. s_mutex를 잡은 상태에서 호출 */
static void erase() {
    memset(&s_log, 0, sizeof(s_log));  // s_log = {}는 스택에 8KB 임시 객체를 만들 수 있음
    s_log.id = esp_random();
    s_log.magic = MAGIC;
    s_first_seq = 1;
}

/**
 * @brief 남아 있는 내용을 믿을 수 있는지 확인
 *
 * 순서 번호가 계속 커지고 종류가 올바른지 모두 확인합니다. 하나라도 이상하면 전체를 버립니다.
 */
static bool is_intact() {
    if (s_log.magic != MAGIC) return false;
    for (Ring &ring : s_log.rings) {
        if (ring.next >= RING_SIZE || ring.count > RING_SIZE) return false;
        uint32_t seq = 0;
        for (uint32_t i = 0; i < ring.count; i++) {
            const event_log::Record &record = ring.at(i);
            if (record.seq <= seq || record.seq > s_log.seq || record.event >= (int)Event::COUNT) return false;
            seq = record.seq;
        }
    }
    return true;
}

namespace event_log {

void init() {
    const esp_reset_reason_t reason = esp_reset_reason();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        // 전원이 잠깐 끊기면 일부만 손상될 수 있으므로, 전원을 켠 경우에는 내용이 멀쩡해 보여도 버림
        if (reason == ESP_RST_POWERON || !is_intact()) erase();
        s_first_seq = s_log.seq + 1;
    }
    add(Event::Boot, reason, build_id());
}

void add(Event event, uint16_t value, uint32_t data, int channel) {
    const uint32_t now = (uint32_t)time_sync::now();
    const uint32_t time = now ? now : uptime();

    std::lock_guard<std::mutex> lock(s_mutex);
    Ring &ring = s_log.rings[event >= Event::ClientConnected];
    if (ring.count > 0) {
        Record &last = ring.at(ring.count - 1);
        if (last.event == (int)event && last.value == value && last.data == data && last.channel == channel &&
            last.repeat < UINT8_MAX) {
            last.seq = ++s_log.seq;
            last.time = time;
            last.repeat = last.repeat + 1;
            return;
        }
    }
    Record record = {};
    record.seq = ++s_log.seq;
    record.time = time;
    record.data = data;
    record.value = value;
    record.event = (int)event;
    record.channel = channel;
    record.repeat = 1;
    ring.records[ring.next] = record;
    ring.next = (ring.next + 1) % RING_SIZE;
    if (ring.count < RING_SIZE) ring.count++;
}

/** 두 묶음은 각각 순서대로 저장되어 있으므로, 앞에서부터 번호가 작은 쪽을 꺼내 하나로 합침 */
size_t read(uint32_t after, Record *records, size_t max) {
    std::lock_guard<std::mutex> lock(s_mutex);
    Ring &a = s_log.rings[0], &b = s_log.rings[1];
    uint32_t i = 0, k = 0;
    while (i < a.count && a.at(i).seq <= after) i++;
    while (k < b.count && b.at(k).seq <= after) k++;

    size_t size = 0;
    while (size < max && (i < a.count || k < b.count)) {
        const bool first = k == b.count || (i < a.count && a.at(i).seq < b.at(k).seq);
        records[size++] = first ? a.at(i++) : b.at(k++);
    }
    return size;
}

void clear() {
    std::lock_guard<std::mutex> lock(s_mutex);
    erase();
}

uint32_t id() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_log.id;
}

void on_time_known() {
    const uint32_t start = (uint32_t)time_sync::now() - uptime();
    std::lock_guard<std::mutex> lock(s_mutex);
    for (Ring &ring : s_log.rings) {
        for (uint32_t i = 0; i < ring.count; i++) {
            Record &record = ring.at(i);
            if (record.seq >= s_first_seq && record.time < EARLIEST) record.time += start;
        }
    }
}

const char *name(Event event) { return event < Event::COUNT ? NAMES[(int)event] : ""; }

uint32_t build_id() {
    const uint8_t *hash = esp_app_get_description()->app_elf_sha256;
    return (uint32_t)hash[0] << 24 | hash[1] << 16 | hash[2] << 8 | hash[3];
}

}  // namespace event_log
