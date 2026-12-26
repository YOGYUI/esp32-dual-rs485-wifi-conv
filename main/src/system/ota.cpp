#include "system/ota.h"

#include <cstring>
#include <memory>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"

static const char *TAG = "ota";
static constexpr size_t BUFFER_SIZE = 4096;

struct ImageStart {
    esp_image_header_t image;
    esp_image_segment_header_t segment;
    esp_app_desc_t app;
};

// The start of every ESP-IDF image. Refuse other files and other projects before erasing anything.
static bool is_this_project(const char *data) {
    ImageStart start;
    memcpy(&start, data, sizeof(start));
    return start.image.magic == ESP_IMAGE_HEADER_MAGIC && start.image.chip_id == CONFIG_IDF_FIRMWARE_CHIP_ID &&
           start.app.magic_word == ESP_APP_DESC_MAGIC_WORD &&
           strncmp(start.app.project_name, esp_app_get_description()->project_name, sizeof(start.app.project_name)) == 0;
}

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

const char *install(const Source &source, size_t size) {
    const esp_partition_t *partition = esp_ota_get_next_update_partition(nullptr);
    if (!partition) return "firmware_write";
    if (size < BUFFER_SIZE || size > partition->size) return "firmware_type";

    std::unique_ptr<char[]> buffer(new (std::nothrow) char[BUFFER_SIZE]);
    if (!buffer) return "memory";
    if (!fill(source, buffer.get(), BUFFER_SIZE)) return "firmware_transfer";
    if (!is_this_project(buffer.get())) return "firmware_type";

    ESP_LOGI(TAG, "installing %u bytes to %s", (unsigned)size, partition->label);
    esp_ota_handle_t handle;
    // Erase step by step: erasing everything at once stops RS485 for seconds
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

    err = esp_ota_end(handle);  // checks the hash of the image
    if (err == ESP_OK) err = esp_ota_set_boot_partition(partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "image (%s)", esp_err_to_name(err));
        return "firmware_damaged";
    }
    return nullptr;
}

void confirm() {
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK) return;
    if (state != ESP_OTA_IMG_PENDING_VERIFY) return;
    ESP_LOGI(TAG, "new firmware confirmed");
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ota_mark_app_valid_cancel_rollback());
}

}  // namespace ota
