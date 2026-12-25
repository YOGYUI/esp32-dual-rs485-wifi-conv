#include "network/tcp_bridge.h"

#include <cerrno>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "bridge";

static constexpr size_t BUFFER_SIZE = 512;
static constexpr uint32_t TASK_STACK = 4096;
static constexpr int KEEPALIVE_IDLE_S = 30;
static constexpr int KEEPALIVE_INTERVAL_S = 5;
static constexpr int KEEPALIVE_COUNT = 3;

static void set_option(int fd, int level, int name, int value) { setsockopt(fd, level, name, &value, sizeof(value)); }

esp_err_t TcpBridge::begin(int channel, Rs485 &rs485, uint16_t port) {
    channel_ = channel;
    rs485_ = &rs485;
    port_ = port;

    char name[24];
    snprintf(name, sizeof(name), "tcp%d", channel_ + 1);
    if (xTaskCreate([](void *self) { ((TcpBridge *)self)->run_tcp(); }, name, TASK_STACK, this, 5, nullptr) != pdPASS)
        return ESP_ERR_NO_MEM;
    // Higher priority: received RS485 data can not wait
    snprintf(name, sizeof(name), "rs485_%d", channel_ + 1);
    if (xTaskCreate([](void *self) { ((TcpBridge *)self)->run_rs485(); }, name, TASK_STACK, this, 6, nullptr) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

int TcpBridge::open_listener() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    set_option(fd, SOL_SOCKET, SO_REUSEADDR, 1);

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port_);
    // Non-blocking: a client may be gone between select and accept
    if (bind(fd, (const sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, MAX_CLIENTS) != 0 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
        const int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

void TcpBridge::accept_client(int listener) {
    sockaddr_in addr = {};
    socklen_t addr_len = sizeof(addr);
    const int fd = accept(listener, (sockaddr *)&addr, &addr_len);
    if (fd < 0) return;

    char ip[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));

    fcntl(fd, F_SETFL, O_NONBLOCK);
    set_option(fd, IPPROTO_TCP, TCP_NODELAY, 1);
    // Free the slot of a client that disappeared without closing
    set_option(fd, SOL_SOCKET, SO_KEEPALIVE, 1);
    set_option(fd, IPPROTO_TCP, TCP_KEEPIDLE, KEEPALIVE_IDLE_S);
    set_option(fd, IPPROTO_TCP, TCP_KEEPINTVL, KEEPALIVE_INTERVAL_S);
    set_option(fd, IPPROTO_TCP, TCP_KEEPCNT, KEEPALIVE_COUNT);

    for (auto &client : clients_) {
        if (client.fd >= 0) continue;
        std::lock_guard<std::mutex> lock(mutex_);
        client.drop = false;
        client.fd = fd;
        client_count_++;
        ESP_LOGI(TAG, "CH%d: client %s connected", channel_ + 1, ip);
        return;
    }
    ESP_LOGW(TAG, "CH%d: client %s refused, %d clients already connected", channel_ + 1, ip, MAX_CLIENTS);
    close(fd);
}

void TcpBridge::close_client(Client &client, const char *reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    close(client.fd);
    client.fd = -1;
    client_count_--;
    ESP_LOGI(TAG, "CH%d: client closed (%s)", channel_ + 1, reason);
}

void TcpBridge::run_tcp() {
    int listener;
    while ((listener = open_listener()) < 0) {
        ESP_LOGE(TAG, "CH%d: can not listen on port %u (%s)", channel_ + 1, port_, strerror(errno));
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    ESP_LOGI(TAG, "CH%d: listening on port %u", channel_ + 1, port_);

    uint8_t buffer[BUFFER_SIZE];
    while (true) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listener, &fds);
        int max_fd = listener;
        for (auto &client : clients_) {
            if (client.fd < 0) continue;
            FD_SET(client.fd, &fds);
            if (client.fd > max_fd) max_fd = client.fd;
        }

        timeval timeout = {0, 200 * 1000};  // to notice dropped clients
        const int ready = select(max_fd + 1, &fds, nullptr, nullptr, &timeout);
        if (ready < 0) {
            ESP_LOGE(TAG, "CH%d: select (%s)", channel_ + 1, strerror(errno));
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        for (auto &client : clients_) {
            if (client.fd < 0) continue;
            bool drop;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                drop = client.drop;
            }
            if (drop) {
                close_client(client, "not receiving");
                continue;
            }
            if (ready == 0 || !FD_ISSET(client.fd, &fds)) continue;

            const int len = recv(client.fd, buffer, sizeof(buffer), 0);
            if (len > 0) {
                // Blocks while the RS485 side is busy, TCP flow control then slows down the clients
                if (rs485_->write(buffer, len)) {
                    rs485_sent_ += len;
                } else {
                    ESP_LOGE(TAG, "CH%d: RS485 write failed", channel_ + 1);
                }
            } else if (len == 0) {
                close_client(client, "by peer");
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                close_client(client, strerror(errno));
            }
        }

        // After the clients, so that a slot freed above can be used
        if (ready > 0 && FD_ISSET(listener, &fds)) accept_client(listener);
    }
}

void TcpBridge::broadcast(const uint8_t *data, size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &client : clients_) {
        if (client.fd < 0 || client.drop) continue;
        // A client that does not keep up is dropped, it must not delay the others
        // or continue with a gap in the data
        if (send(client.fd, data, size, 0) != (ssize_t)size) client.drop = true;
    }
}

void TcpBridge::run_rs485() {
    uint8_t buffer[BUFFER_SIZE];
    while (true) {
        const size_t size = rs485_->read(buffer, sizeof(buffer));
        rs485_received_ += size;
        if (size > 0) broadcast(buffer, size);
    }
}
