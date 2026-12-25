#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "esp_err.h"
#include "peripheral/rs485.h"

// Transparent bridge between one RS485 channel and one TCP server port.
// RS485 data goes to every client, data from clients is sent in order of arrival.
class TcpBridge {
public:
    esp_err_t begin(int channel, Rs485 &rs485, uint16_t port);

    int client_count() const { return client_count_; }
    // Bytes since start
    uint32_t rs485_received() const { return rs485_received_; }
    uint32_t rs485_sent() const { return rs485_sent_; }

private:
    static constexpr int MAX_CLIENTS = 4;

    struct Client {
        int fd = -1;
        bool drop = false;  // set by the RS485 task, closed by the TCP task
    };

    void run_tcp();
    void run_rs485();
    int open_listener();
    void accept_client(int listener);
    void close_client(Client &client, const char *reason);
    void broadcast(const uint8_t *data, size_t size);

    int channel_ = 0;
    uint16_t port_ = 0;
    Rs485 *rs485_ = nullptr;
    // Only the TCP task opens and closes clients. The mutex keeps
    // a socket from being closed while the RS485 task is sending to it.
    std::mutex mutex_;
    Client clients_[MAX_CLIENTS];
    std::atomic<int> client_count_{0};
    std::atomic<uint32_t> rs485_received_{0};
    std::atomic<uint32_t> rs485_sent_{0};
};
