/**
 * @file ota.cpp
 * @brief 펌웨어 업데이트의 구현
 */
#include "system/ota.h"

#include <cstring>
#include <memory>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "system/event_log.h"

static const char *TAG = "ota";
/** 한 번에 받아 기록하는 크기. 플래시의 섹터 크기와 같음 */
static constexpr size_t BUFFER_SIZE = 4096;

/** ESP-IDF 이미지 파일의 맨 앞 구조. 프로젝트 이름과 버전이 여기에 있음 */
struct ImageStart {
    esp_image_header_t image;
    esp_image_segment_header_t segment;
    esp_app_desc_t app;
};

/**
 * @brief 이 프로젝트의 펌웨어인지 확인
 *
 * 다른 파일이나 다른 프로젝트의 펌웨어는 플래시를 지우기 전에 거부합니다.
 * 칩 종류와 프로젝트 이름(CMakeLists.txt의 project)이 현재 펌웨어와 같아야 합니다.
 * @param data 파일의 첫 부분. BUFFER_SIZE 이상
 */
static bool is_this_project(const char *data) {
    ImageStart start;
    memcpy(&start, data, sizeof(start));
    return start.image.magic == ESP_IMAGE_HEADER_MAGIC && start.image.chip_id == CONFIG_IDF_FIRMWARE_CHIP_ID &&
           start.app.magic_word == ESP_APP_DESC_MAGIC_WORD &&
           strncmp(start.app.project_name, esp_app_get_description()->project_name, sizeof(start.app.project_name)) == 0;
}

/**
 * @brief 버퍼가 가득 찰 때까지 데이터를 받음
 * @return 도중에 끊기면 false
 */
static bool fill(const ota::Source &source, char *data, size_t size) {
    while (size > 0) {
        const int len = source(data, size);
        if (len <= 0) return false;
        data += len;
        size -= len;
    }
    return true;
}

namespace ota {

/**
 * @brief 펌웨어를 받아 사용하지 않는 앱 영역에 기록
 *
 * 첫 블록은 검사하려고 미리 받아 두었다가, 반복문의 첫 회에서 그대로 기록합니다.
 * 마지막에 esp_ota_end()가 해시를 확인해야만 부팅 영역을 바꾸므로, 그 전에 실패하면 현재 펌웨어가 유지됩니다.
 */
const char *install(const Source &source, size_t size) {
    const esp_partition_t *partition = esp_ota_get_next_update_partition(nullptr);
    if (!partition) return "firmware_write";
    if (size < BUFFER_SIZE || size > partition->size) return "firmware_type";

    std::unique_ptr<char[]> buffer(new (std::nothrow) char[BUFFER_SIZE]);
    if (!buffer) return "memory";
    if (!fill(source, buffer.get(), BUFFER_SIZE)) return "firmware_transfer";
    if (!is_this_project(buffer.get())) return "firmware_type";
    const uint8_t *hash = (const uint8_t *)buffer.get() + offsetof(ImageStart, app.app_elf_sha256);
    const uint32_t build = (uint32_t)hash[0] << 24 | hash[1] << 16 | hash[2] << 8 | hash[3];

    ESP_LOGI(TAG, "installing %u bytes to %s", (unsigned)size, partition->label);
    esp_ota_handle_t handle;
    // 기록하면서 조금씩 지움. 한꺼번에 지우면 RS485 통신이 몇 초 동안 멈춤
    esp_err_t err = esp_ota_begin(partition, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "begin (%s)", esp_err_to_name(err));
        return "firmware_write";
    }

    size_t length = BUFFER_SIZE;
    for (size_t done = 0; done < size;) {
        if (done > 0) {
            length = size - done < BUFFER_SIZE ? size - done : BUFFER_SIZE;
            if (!fill(source, buffer.get(), length)) {
                esp_ota_abort(handle);
                ESP_LOGE(TAG, "transfer stopped after %u bytes", (unsigned)done);
                return "firmware_transfer";
            }
        }
        err = esp_ota_write(handle, buffer.get(), length);
        if (err != ESP_OK) {
            esp_ota_abort(handle);
            ESP_LOGE(TAG, "write (%s)", esp_err_to_name(err));
            return "firmware_write";
        }
        done += length;
    }

    err = esp_ota_end(handle);  // 이미지의 해시를 확인
    if (err == ESP_OK) err = esp_ota_set_boot_partition(partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "image (%s)", esp_err_to_name(err));
        return "firmware_damaged";
    }
    event_log::add(Event::FirmwareInstalled, 0, build);
    return nullptr;
}

bool is_pending() {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

/** 마지막 설치 기록 뒤에 확정이나 복구 기록이 없고 빌드 번호가 다르면 되돌아온 것 */
void log_rollback() {
    uint32_t installed = 0;
    event_log::Record records[16];
    for (uint32_t after = 0; const size_t count = event_log::read(after, records, 16);) {
        for (size_t i = 0; i < count; i++) {
            const Event event = (Event)records[i].event;
            if (event == Event::FirmwareInstalled) installed = records[i].data;
            if (event == Event::FirmwareConfirmed || event == Event::FirmwareRolledBack) installed = 0;
        }
        after = records[count - 1].seq;
    }
    if (installed != 0 && installed != event_log::build_id()) event_log::add(Event::FirmwareRolledBack, 0, installed);
}

void confirm() {
    if (!is_pending()) return;
    ESP_LOGI(TAG, "new firmware confirmed");
    event_log::add(Event::FirmwareConfirmed, 0, event_log::build_id());
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ota_mark_app_valid_cancel_rollback());
}

}  // namespace ota
