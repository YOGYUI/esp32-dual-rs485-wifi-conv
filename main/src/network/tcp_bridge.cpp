/**
 * @file tcp_bridge.cpp
 * @brief RS485와 TCP를 잇는 브리지의 구현. 태스크 구성은 tcp_bridge.h 참고
 */
#include "network/tcp_bridge.h"

#include <cerrno>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "bridge";

/** 클라이언트에게서 한 번에 읽는 최대 크기 (바이트) */
static constexpr size_t BUFFER_SIZE = 512;
/** 태스크의 스택 크기 (바이트) */
static constexpr uint32_t TASK_STACK = 4096;
/** Modbus 기기의 응답을 기다리는 시간. 전송 시간은 따로 더함 */
static constexpr uint32_t MODBUS_TIMEOUT_MS = 1000;
/** 모든 기기에게 보낸 Modbus 요청(유닛 0) 뒤에 기기들이 처리할 시간 */
static constexpr uint32_t MODBUS_BROADCAST_MS = 100;
/** Keep Alive 확인에 답이 없을 때 다시 확인하는 간격 (초) */
static constexpr int KEEPALIVE_INTERVAL_S = 5;
/** 이 횟수만큼 답이 없으면 끊어진 클라이언트로 봄 */
static constexpr int KEEPALIVE_COUNT = 3;

/** 정수 값을 갖는 소켓 옵션을 설정 */
static void set_option(int fd, int level, int name, int value) { setsockopt(fd, level, name, &value, sizeof(value)); }

/** 부팅한 뒤 지난 시간 (초) */
static uint32_t now_s() { return (uint32_t)(esp_timer_get_time() / 1000000); }

/** RS485 태스크를 먼저, TCP 태스크를 나중에 만듦. 태스크 함수는 this를 받아 멤버 함수를 부르는 람다 */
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

/** reader_running_은 태스크를 만들기 전에 세워야 함. 태스크가 끝나면서 직접 내림 */
esp_err_t TcpBridge::start_reader() {
    // Modbus는 요청 없이 수신하는 일이 없으므로 TCP 태스크가 응답을 직접 읽음
    if (cfg_.protocol == Protocol::Modbus) return ESP_OK;

    char name[24];
    snprintf(name, sizeof(name), "rs485_%d", channel_ + 1);
    stop_reader_ = false;
    reader_running_ = true;
    // TCP 태스크보다 높은 우선순위: 수신한 RS485 데이터는 늦어지면 안 됨
    if (xTaskCreate([](void *self) { ((TcpBridge *)self)->run_rs485(); }, name, TASK_STACK, this, 6, nullptr) != pdPASS) {
        reader_running_ = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/** 태스크가 스스로 끝나기를 기다림. read()의 시간 제한 때문에 보통 0.2초 안에 끝남 */
void TcpBridge::stop_reader() {
    stop_reader_ = true;
    while (reader_running_) vTaskDelay(pdMS_TO_TICKS(5));
}

/** 적용하기 전에 여러 번 호출되어도 요청이 사라지지 않도록 OR로 모음 */
void TcpBridge::restart(const ChannelConfig &cfg, bool serial, bool tcp) {
    std::lock_guard<std::mutex> lock(mutex_);
    next_cfg_ = cfg;
    restart_serial_ |= serial;
    restart_tcp_ |= tcp;
}

/** 목록을 바꾸고, 허용되지 않는 클라이언트에는 끊어 달라는 표시만 남김 */
void TcpBridge::set_ip_filter(const IpFilter &filter) {
    std::lock_guard<std::mutex> lock(mutex_);
    filter_ = filter;
    for (auto &client : clients_) {
        if (client.fd >= 0 && !filter_.allows(client.address)) client.drop = true;
    }
}

/**
 * @brief 요청된 설정 변경을 적용. TCP 태스크에서만 호출
 *
 * serial과 tcp에 해당하는 항목만 각각 cfg_에 옮깁니다. 시리얼 설정만 바뀌었을 때 TCP 접속을 유지하기 위해서입니다.
 * ChannelConfig에 TCP 쪽 항목을 추가하면 아래의 두 곳(tcp에서 복사, serial에서 이전 값 유지)에 모두 넣어야 합니다.
 */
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
            if (client.fd >= 0) close_client(client, Event::ClientRestart, "restart");
        }
        if (listener >= 0) close(listener);
        listener = -1;
        cfg_.tcp_port = cfg.tcp_port;
        cfg_.max_clients = cfg.max_clients;
        cfg_.when_full = cfg.when_full;
        cfg_.keep_alive = cfg.keep_alive;
        cfg_.tcp_timeout = cfg.tcp_timeout;
    }
    if (serial) {
        stop_reader();
        for (auto &client : clients_) client.request_size = 0;
        const ChannelConfig old = cfg_;
        cfg_ = cfg;
        cfg_.tcp_port = old.tcp_port;
        cfg_.max_clients = old.max_clients;
        cfg_.when_full = old.when_full;
        cfg_.keep_alive = old.keep_alive;
        cfg_.tcp_timeout = old.tcp_timeout;
        esp_err_t err = rs485_->restart(cfg_);
        if (err == ESP_OK) err = start_reader();
        ESP_LOGI(TAG, "CH%d: RS485 restarted (%s)", channel_ + 1, esp_err_to_name(err));
    }
}

/** 누적 통계를 복사하고 현재 접속 중인 클라이언트의 목록을 채움 */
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

/** mutex_를 직접 잡으므로, 이미 잡은 상태에서 부르면 안 됨 */
void TcpBridge::count_received(Traffic &traffic, size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    traffic.received_bytes += bytes;
    traffic.received_frames++;
}

/** 오류가 없으면 잠금 없이 바로 돌아옴 */
void TcpBridge::count_serial_errors() {
    const Rs485::Errors errors = rs485_->take_errors();
    if (errors.bytes == 0 && errors.frames == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.serial.failed_bytes += errors.bytes;
    stats_.serial.failed_frames += errors.frames;
}

/**
 * @brief RS485로 데이터를 보내고 통계에 반영
 *
 * 송신 버퍼가 가득 차면 여기서 기다립니다. 그동안 소켓을 읽지 않으므로 TCP의 흐름 제어가 클라이언트의 전송을 늦춥니다.
 */
bool TcpBridge::write_serial(const uint8_t *data, size_t size) {
    // RS485 쪽이 바쁘면 여기서 기다림
    const bool ok = rs485_->write(data, size);
    if (!ok) ESP_LOGE(TAG, "CH%d: RS485 write failed", channel_ + 1);
    std::lock_guard<std::mutex> lock(mutex_);
    Traffic &traffic = stats_.serial;
    (ok ? traffic.sent_bytes : traffic.failed_bytes) += size;
    (ok ? traffic.sent_frames : traffic.failed_frames)++;
    return ok;
}

/**
 * @brief 클라이언트 하나에게 데이터를 보냄
 *
 * 소켓이 비차단 방식이라 기다리지 않습니다. 제때 받지 못해 일부라도 보내지 못하면 그 클라이언트를 끊습니다.
 * 기다리면 다른 클라이언트까지 늦어지고, 건너뛰면 데이터 중간이 빠지기 때문입니다.
 * @pre mutex_를 잡고 있어야 함
 * @return 모두 보냈으면 true
 */
bool TcpBridge::send_to(Client &client, const uint8_t *data, size_t size) {
    // 끊는 표시만 하고, 실제로 닫는 일은 TCP 태스크가
    // poll_sockets()에서 함
    const bool ok = send(client.fd, data, size, 0) == (ssize_t)size;
    if (ok) {
        client.last_data_at = now_s();
    } else {
        client.drop = true;
    }
    Traffic &traffic = stats_.tcp;
    (ok ? traffic.sent_bytes : traffic.failed_bytes) += size;
    (ok ? traffic.sent_frames : traffic.failed_frames)++;
    return ok;
}

/** SO_REUSEADDR: 포트를 닫은 직후에도 같은 포트를 다시 열 수 있게 함 */
int TcpBridge::open_listener() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    set_option(fd, SOL_SOCKET, SO_REUSEADDR, 1);

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(cfg_.tcp_port);
    // 비차단: select와 accept 사이에 클라이언트가 사라져도 멈추지 않게 함
    if (bind(fd, (const sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, TCP_CLIENTS_MAX) != 0 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
        const int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

/**
 * @brief 클라이언트를 하나 더 받을 수 있는지 확인
 *
 * 최대 수에 도달했으면 설정에 따라 거부하거나, 가장 먼저 접속한 클라이언트를 끊습니다.
 * @return 새 접속을 받아도 되면 true
 */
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
    close_client(*oldest, Event::ClientReplaced, "replaced by a new client");
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.replaced++;
    return true;
}

/**
 * @brief 대기 중인 접속 하나를 처리
 *
 * 순서: 접속을 받음 -> 허용 IP 확인 -> 자리 확인 -> 소켓 옵션 설정 -> 빈 자리에 저장.
 * 거부할 때도 일단 받은 뒤 바로 닫아야 클라이언트가 연결이 끊긴 것을 알 수 있습니다.
 */
void TcpBridge::accept_client(int listener) {
    sockaddr_in addr = {};
    socklen_t addr_len = sizeof(addr);
    const int fd = accept(listener, (sockaddr *)&addr, &addr_len);
    if (fd < 0) return;

    ClientInfo info = {};
    inet_ntop(AF_INET, &addr.sin_addr, info.ip, sizeof(info.ip));
    info.port = ntohs(addr.sin_port);

    const uint32_t address = ntohl(addr.sin_addr.s_addr);
    bool allowed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        allowed = filter_.allows(address);
        if (!allowed) stats_.blocked++;
    }
    if (!allowed) {  // make_room보다 먼저 확인. 허용되지 않은 접속이 기존 접속을 밀어내면 안 됨
        ESP_LOGW(TAG, "CH%d: client %s is not allowed", channel_ + 1, info.ip);
        event_log::add(Event::ClientBlocked, 0, address, channel_ + 1);  // 포트를 빼야 반복이 하나로 합쳐짐
        close(fd);
        return;
    }

    if (!make_room()) {
        ESP_LOGW(TAG, "CH%d: client %s refused, %d clients already connected", channel_ + 1, info.ip, cfg_.max_clients);
        event_log::add(Event::ClientRefused, 0, address, channel_ + 1);
        close(fd);
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refused++;
        return;
    }

    fcntl(fd, F_SETFL, O_NONBLOCK);
    set_option(fd, IPPROTO_TCP, TCP_NODELAY, 1);  // 작은 데이터도 모으지 않고 바로 보냄
    // 연결을 닫지 않고 사라진 클라이언트(전원 차단 등)의 자리를 되찾음
    if (cfg_.keep_alive > 0) {
        set_option(fd, SOL_SOCKET, SO_KEEPALIVE, 1);
        set_option(fd, IPPROTO_TCP, TCP_KEEPIDLE, cfg_.keep_alive);
        set_option(fd, IPPROTO_TCP, TCP_KEEPINTVL, KEEPALIVE_INTERVAL_S);
        set_option(fd, IPPROTO_TCP, TCP_KEEPCNT, KEEPALIVE_COUNT);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &client : clients_) {
        if (client.fd >= 0) continue;
        client.drop = !filter_.allows(address);  // 그 사이에 목록이 바뀌었을 수 있음
        client.address = address;
        client.request_size = 0;
        client.info = info;
        client.connected_at = client.last_data_at = now_s();
        client.fd = fd;
        stats_.accepted++;
        ESP_LOGI(TAG, "CH%d: client %s connected", channel_ + 1, info.ip);
        event_log::add(Event::ClientConnected, info.port, address, channel_ + 1);
        return;
    }
    close(fd);  // 여기까지 오지 않음. max_clients는 배열 크기를 넘을 수 없음
}

/**
 * @brief 클라이언트를 끊고 자리를 비움
 *
 * mutex_를 잡아, RS485 태스크가 이 소켓에 보내는 도중에 닫히지 않게 합니다.
 * @param client 끊을 클라이언트
 * @param event  시스템 로그에 남길 종류
 * @param reason 콘솔 로그에 남길 이유
 */
void TcpBridge::close_client(Client &client, Event event, const char *reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    close(client.fd);
    client.fd = -1;
    ESP_LOGI(TAG, "CH%d: client closed (%s)", channel_ + 1, reason);
    event_log::add(event, client.info.port, client.address, channel_ + 1);
}

/** recv()가 0을 돌려주면 상대가 연결을 닫은 것. EAGAIN은 읽을 데이터가 없다는 뜻이므로 무시 */
void TcpBridge::receive(Client &client) {
    uint8_t buffer[BUFFER_SIZE];
    const int len = recv(client.fd, buffer, sizeof(buffer), 0);
    if (len > 0) {
        count_received(stats_.tcp, len);
        write_serial(buffer, len);
    } else if (len == 0) {
        close_client(client, Event::ClientClosed, "by peer");
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        close_client(client, Event::ClientError, strerror(errno));
    }
}

/**
 * @brief Modbus TCP 요청을 모아 차례로 처리
 *
 * 요청이 나뉘어 오거나 여러 개가 함께 올 수 있으므로, 버퍼에 모으고 완성된 것부터 처리한 뒤 나머지를 앞으로 당깁니다.
 */
void TcpBridge::receive_modbus(Client &client) {
    const int len = recv(client.fd, client.request + client.request_size, sizeof(client.request) - client.request_size, 0);
    if (len == 0) return close_client(client, Event::ClientClosed, "by peer");
    if (len < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) close_client(client, Event::ClientError, strerror(errno));
        return;
    }
    client.request_size += len;

    while (true) {
        const int size = modbus::tcp_size(client.request, client.request_size);
        if (size < 0) return close_client(client, Event::ClientNotModbus, "not Modbus TCP");
        if (size == 0 || client.request_size < (size_t)size) return;
        count_received(stats_.tcp, size);
        modbus_request(client, size);
        client.request_size -= size;
        memmove(client.request, client.request + size, client.request_size);
    }
}

/**
 * @brief Modbus 요청 하나를 처리
 *
 * 1. 늦게 온 이전 응답을 버리고 요청을 RTU로 보냄
 * 2. 응답이 완성되거나 시간이 지날 때까지 읽음
 * 3. 응답을 Modbus TCP로 바꿔 요청한 클라이언트에게 보냄. 응답이 없으면 예외 0x0B를 보냄
 *
 * 끝날 때까지 돌아오지 않으므로 여러 클라이언트의 요청이 버스에서 겹치지 않습니다.
 * @param client 요청한 클라이언트. client.request의 앞부분에 요청이 들어 있음
 * @param size   요청의 크기
 */
void TcpBridge::modbus_request(Client &client, size_t size) {
    uint8_t rtu[modbus::RTU_MAX];
    const size_t rtu_size = modbus::tcp_to_rtu(client.request, size, rtu);
    rs485_->flush();  // 늦게 도착한 이전 요청의 응답을 버림
    if (!write_serial(rtu, rtu_size)) return;

    const uint32_t send_ms = rs485_->transfer_ms(rtu_size);
    if (rtu[0] == 0) {  // 유닛 0: 모든 기기에게 보내는 요청이라 응답이 없음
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
    rs485_->take_errors();  // 수신 오류는 아래에서 실패 한 번으로 세므로 비움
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

/** 포트를 열지 못하면 2초마다 다시 시도함 */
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

/**
 * @brief 소켓에 일이 생기기를 기다렸다가 처리
 *
 * RS485에서 TCP로 가는 데이터는 이 함수를 거치지 않으므로, 아래의 0.2초는 통신 지연과 관계가 없습니다.
 * 클라이언트마다 끊기 요청, Timeout, 수신 데이터의 순서로 확인하고, 마지막에 새 접속을 받습니다.
 */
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

    timeval timeout = {0, 200 * 1000};  // 끊기 요청과 설정 변경을 확인하기 위한 시간 제한
    const int ready = select(max_fd + 1, &fds, nullptr, nullptr, &timeout);
    if (ready < 0) {
        ESP_LOGE(TAG, "CH%d: select (%s)", channel_ + 1, strerror(errno));
        vTaskDelay(pdMS_TO_TICKS(100));
        return;
    }

    for (auto &client : clients_) {
        if (client.fd < 0) continue;
        const bool readable = ready > 0 && FD_ISSET(client.fd, &fds);
        bool drop, idle, allowed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (readable) client.last_data_at = now_s();
            drop = client.drop;
            allowed = filter_.allows(client.address);
            idle = cfg_.tcp_timeout > 0 && now_s() - client.last_data_at > cfg_.tcp_timeout;
        }
        if (drop) {
            if (allowed) {
                close_client(client, Event::ClientSlow, "not receiving");
            } else {
                close_client(client, Event::ClientRemoved, "not allowed");
            }
            continue;
        }
        if (idle) {
            close_client(client, Event::ClientTimeout, "timeout");
            continue;
        }
        if (!readable) continue;

        if (cfg_.protocol == Protocol::Modbus) {
            receive_modbus(client);
        } else {
            receive(client);
        }
    }

    // 위에서 비운 자리를 쓸 수 있도록 마지막에 접속을 받음
    if (ready > 0 && FD_ISSET(listener, &fds)) accept_client(listener);
}

/** 끊기로 표시된 클라이언트에게는 보내지 않음 */
void TcpBridge::broadcast(const uint8_t *data, size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &client : clients_) {
        if (client.fd >= 0 && !client.drop) send_to(client, data, size);
    }
}

/**
 * @brief RS485에서 받은 프레임을 바로 모든 클라이언트에게 보냄
 *
 * 설정된 Buffer Size만큼의 버퍼를 사용합니다. 0.2초의 시간 제한은 stop_reader_를 확인하기 위한 것이며, 데이터가 오면 바로 돌아옵니다.
 * 클라이언트가 없으면 받은 데이터는 버려집니다.
 */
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
    buffer = {};  // vTaskDelete는 돌아오지 않아 소멸자가 실행되지 않으므로 직접 비움
    reader_running_ = false;
    vTaskDelete(nullptr);
}
