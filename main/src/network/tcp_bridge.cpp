#include "network/tcp_bridge.h"

#include <cerrno>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "bridge";

static constexpr size_t BUFFER_SIZE = 512;
static constexpr uint32_t TASK_STACK = 4096;
// Time for a Modbus device to answer, without the transfer time
static constexpr uint32_t MODBUS_TIMEOUT_MS = 1000;
// Time for the devices to process a request to all of them
static constexpr uint32_t MODBUS_BROADCAST_MS = 100;
static constexpr int KEEPALIVE_IDLE_S = 30;
static constexpr int KEEPALIVE_INTERVAL_S = 5;
static constexpr int KEEPALIVE_COUNT = 3;

static void set_option(int fd, int level, int name, int value) { setsockopt(fd, level, name, &value, sizeof(value)); }

static uint32_t now_s() { return (uint32_t)(esp_timer_get_time() / 1000000); }

esp_err_t TcpBridge::begin(int channel, Rs485 &rs485, const ChannelConfig &cfg) {
    channel_ = channel;
    rs485_ = &rs485;
    cfg_ = cfg;

    const esp_err_t err = start_reader();
    if (err != ESP_OK) return err;
    char name[24];
    snprintf(name, sizeof(name), "tcp%d", channel_ + 1);
    if (xTaskCreate([](void *self) { ((TcpBridge *)self)->run_tcp(); }, name, TASK_STACK, this, 5, nullptr) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

esp_err_t TcpBridge::start_reader() {
    // With Modbus nothing is received without a request, the TCP task reads the response
    if (cfg_.protocol == Protocol::Modbus) return ESP_OK;

    char name[24];
    snprintf(name, sizeof(name), "rs485_%d", channel_ + 1);
    stop_reader_ = false;
    reader_running_ = true;
    // Higher priority than the TCP task: received RS485 data can not wait
    if (xTaskCreate([](void *self) { ((TcpBridge *)self)->run_rs485(); }, name, TASK_STACK, this, 6, nullptr) != pdPASS) {
        reader_running_ = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void TcpBridge::stop_reader() {
    stop_reader_ = true;
    while (reader_running_) vTaskDelay(pdMS_TO_TICKS(5));
}

void TcpBridge::restart(const ChannelConfig &cfg, bool serial, bool tcp) {
    std::lock_guard<std::mutex> lock(mutex_);
    next_cfg_ = cfg;
    restart_serial_ |= serial;
    restart_tcp_ |= tcp;
}

void TcpBridge::apply_restart(int &listener) {
    ChannelConfig cfg;
    bool serial, tcp;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        serial = restart_serial_;
        tcp = restart_tcp_;
        restart_serial_ = restart_tcp_ = false;
        cfg = next_cfg_;
    }
    if (tcp) {
        for (auto &client : clients_) {
            if (client.fd >= 0) close_client(client, "restart");
        }
        if (listener >= 0) close(listener);
        listener = -1;
        cfg_.tcp_port = cfg.tcp_port;
        cfg_.max_clients = cfg.max_clients;
        cfg_.when_full = cfg.when_full;
    }
    if (serial) {
        stop_reader();
        for (auto &client : clients_) client.request_size = 0;
        const ChannelConfig old = cfg_;
        cfg_ = cfg;
        cfg_.tcp_port = old.tcp_port;
        cfg_.max_clients = old.max_clients;
        cfg_.when_full = old.when_full;
        esp_err_t err = rs485_->restart(cfg_);
        if (err == ESP_OK) err = start_reader();
        ESP_LOGI(TAG, "CH%d: RS485 restarted (%s)", channel_ + 1, esp_err_to_name(err));
    }
}

TcpBridge::Stats TcpBridge::stats() {
    std::lock_guard<std::mutex> lock(mutex_);
    Stats result = stats_;
    for (const auto &client : clients_) {
        if (client.fd < 0) continue;
        result.clients.push_back(client.info);
        result.clients.back().seconds = now_s() - client.connected_at;
    }
    return result;
}

void TcpBridge::count_received(Traffic &traffic, size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    traffic.received_bytes += bytes;
    traffic.received_frames++;
}

void TcpBridge::count_serial_errors() {
    const Rs485::Errors errors = rs485_->take_errors();
    if (errors.bytes == 0 && errors.frames == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.serial.failed_bytes += errors.bytes;
    stats_.serial.failed_frames += errors.frames;
}

bool TcpBridge::write_serial(const uint8_t *data, size_t size) {
    // Blocks while the RS485 side is busy, TCP flow control then slows down the clients
    const bool ok = rs485_->write(data, size);
    if (!ok) ESP_LOGE(TAG, "CH%d: RS485 write failed", channel_ + 1);
    std::lock_guard<std::mutex> lock(mutex_);
    Traffic &traffic = stats_.serial;
    (ok ? traffic.sent_bytes : traffic.failed_bytes) += size;
    (ok ? traffic.sent_frames : traffic.failed_frames)++;
    return ok;
}

// The caller holds the mutex
bool TcpBridge::send_to(Client &client, const uint8_t *data, size_t size) {
    // A client that does not keep up is dropped, it must not delay the others
    // or continue with a gap in the data
    const bool ok = send(client.fd, data, size, 0) == (ssize_t)size;
    if (!ok) client.drop = true;
    Traffic &traffic = stats_.tcp;
    (ok ? traffic.sent_bytes : traffic.failed_bytes) += size;
    (ok ? traffic.sent_frames : traffic.failed_frames)++;
    return ok;
}

int TcpBridge::open_listener() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    set_option(fd, SOL_SOCKET, SO_REUSEADDR, 1);

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(cfg_.tcp_port);
    // Non-blocking: a client may be gone between select and accept
    if (bind(fd, (const sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, TCP_CLIENTS_MAX) != 0 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
        const int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

// Whether one more client is allowed
bool TcpBridge::make_room() {
    int count = 0;
    Client *oldest = nullptr;
    for (auto &client : clients_) {
        if (client.fd < 0) continue;
        count++;
        if (!oldest || client.connected_at < oldest->connected_at) oldest = &client;
    }
    if (count < cfg_.max_clients) return true;
    if (cfg_.when_full == WhenFull::Reject) return false;
    close_client(*oldest, "replaced by a new client");
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.replaced++;
    return true;
}

void TcpBridge::accept_client(int listener) {
    sockaddr_in addr = {};
    socklen_t addr_len = sizeof(addr);
    const int fd = accept(listener, (sockaddr *)&addr, &addr_len);
    if (fd < 0) return;

    ClientInfo info = {};
    inet_ntop(AF_INET, &addr.sin_addr, info.ip, sizeof(info.ip));
    info.port = ntohs(addr.sin_port);

    if (!make_room()) {
        ESP_LOGW(TAG, "CH%d: client %s refused, %d clients already connected", channel_ + 1, info.ip, cfg_.max_clients);
        close(fd);
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refused++;
        return;
    }

    fcntl(fd, F_SETFL, O_NONBLOCK);
    set_option(fd, IPPROTO_TCP, TCP_NODELAY, 1);
    // Free the slot of a client that disappeared without closing
    set_option(fd, SOL_SOCKET, SO_KEEPALIVE, 1);
    set_option(fd, IPPROTO_TCP, TCP_KEEPIDLE, KEEPALIVE_IDLE_S);
    set_option(fd, IPPROTO_TCP, TCP_KEEPINTVL, KEEPALIVE_INTERVAL_S);
    set_option(fd, IPPROTO_TCP, TCP_KEEPCNT, KEEPALIVE_COUNT);

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &client : clients_) {
        if (client.fd >= 0) continue;
        client.drop = false;
        client.request_size = 0;
        client.info = info;
        client.connected_at = now_s();
        client.fd = fd;
        stats_.accepted++;
        ESP_LOGI(TAG, "CH%d: client %s connected", channel_ + 1, info.ip);
        return;
    }
    close(fd);  // not reached, max_clients is limited to the size of the array
}

void TcpBridge::close_client(Client &client, const char *reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    close(client.fd);
    client.fd = -1;
    ESP_LOGI(TAG, "CH%d: client closed (%s)", channel_ + 1, reason);
}

void TcpBridge::receive(Client &client) {
    uint8_t buffer[BUFFER_SIZE];
    const int len = recv(client.fd, buffer, sizeof(buffer), 0);
    if (len > 0) {
        count_received(stats_.tcp, len);
        write_serial(buffer, len);
    } else if (len == 0) {
        close_client(client, "by peer");
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        close_client(client, strerror(errno));
    }
}

void TcpBridge::receive_modbus(Client &client) {
    const int len = recv(client.fd, client.request + client.request_size, sizeof(client.request) - client.request_size, 0);
    if (len == 0) return close_client(client, "by peer");
    if (len < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) close_client(client, strerror(errno));
        return;
    }
    client.request_size += len;

    while (true) {
        const int size = modbus::tcp_size(client.request, client.request_size);
        if (size < 0) return close_client(client, "not Modbus TCP");
        if (size == 0 || client.request_size < (size_t)size) return;
        count_received(stats_.tcp, size);
        modbus_request(client, size);
        client.request_size -= size;
        memmove(client.request, client.request + size, client.request_size);
    }
}

void TcpBridge::modbus_request(Client &client, size_t size) {
    uint8_t rtu[modbus::RTU_MAX];
    const size_t rtu_size = modbus::tcp_to_rtu(client.request, size, rtu);
    rs485_->flush();  // a late response to an earlier request
    if (!write_serial(rtu, rtu_size)) return;

    const uint32_t send_ms = rs485_->transfer_ms(rtu_size);
    if (rtu[0] == 0) {  // for all devices, nobody answers
        vTaskDelay(pdMS_TO_TICKS(send_ms + MODBUS_BROADCAST_MS));
        return;
    }

    uint8_t response[modbus::TCP_MAX];
    size_t response_size = 0;
    const TickType_t start = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(send_ms + MODBUS_TIMEOUT_MS + rs485_->transfer_ms(sizeof(rtu)));
    size_t received = 0;
    while (response_size == 0 && received < sizeof(rtu)) {
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= timeout) break;
        const size_t len = rs485_->read(rtu + received, sizeof(rtu) - received, timeout - elapsed);
        received += len;
        if (modbus::is_response(rtu, received, client.request)) {
            response_size = modbus::rtu_to_tcp(rtu, received, client.request, response);
        }
    }
    rs485_->take_errors();  // counted as one failed frame below
    if (response_size != 0) {
        count_received(stats_.serial, received);
    } else {
        ESP_LOGW(TAG, "CH%d: no valid Modbus response from %u, %u bytes received", channel_ + 1, client.request[6],
                 (unsigned)received);
        response_size = modbus::exception(modbus::EXCEPTION_NO_RESPONSE, client.request, response);
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.serial.failed_bytes += received;
        stats_.serial.failed_frames++;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    send_to(client, response, response_size);
}

void TcpBridge::run_tcp() {
    int listener = -1;
    while (true) {
        apply_restart(listener);
        if (listener < 0) {
            listener = open_listener();
            if (listener < 0) {
                ESP_LOGE(TAG, "CH%d: can not listen on port %u (%s)", channel_ + 1, cfg_.tcp_port, strerror(errno));
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            ESP_LOGI(TAG, "CH%d: listening on port %u", channel_ + 1, cfg_.tcp_port);
        }
        poll_sockets(listener);
    }
}

void TcpBridge::poll_sockets(int listener) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(listener, &fds);
    int max_fd = listener;
    for (auto &client : clients_) {
        if (client.fd < 0) continue;
        FD_SET(client.fd, &fds);
        if (client.fd > max_fd) max_fd = client.fd;
    }

    timeval timeout = {0, 200 * 1000};  // to notice dropped clients and restarts
    const int ready = select(max_fd + 1, &fds, nullptr, nullptr, &timeout);
    if (ready < 0) {
        ESP_LOGE(TAG, "CH%d: select (%s)", channel_ + 1, strerror(errno));
        vTaskDelay(pdMS_TO_TICKS(100));
        return;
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

        if (cfg_.protocol == Protocol::Modbus) {
            receive_modbus(client);
        } else {
            receive(client);
        }
    }

    // After the clients, so that a slot freed above can be used
    if (ready > 0 && FD_ISSET(listener, &fds)) accept_client(listener);
}

void TcpBridge::broadcast(const uint8_t *data, size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &client : clients_) {
        if (client.fd >= 0 && !client.drop) send_to(client, data, size);
    }
}

void TcpBridge::run_rs485() {
    std::vector<uint8_t> buffer(cfg_.buffer_size);
    while (!stop_reader_) {
        const size_t size = rs485_->read(buffer.data(), buffer.size(), pdMS_TO_TICKS(200));
        if (size > 0) {
            broadcast(buffer.data(), size);
            count_received(stats_.serial, size);
        }
        count_serial_errors();
    }
    buffer = {};  // vTaskDelete does not return
    reader_running_ = false;
    vTaskDelete(nullptr);
}
