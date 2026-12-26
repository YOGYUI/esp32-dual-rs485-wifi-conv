#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include "esp_err.h"
#include "network/modbus.h"
#include "peripheral/rs485.h"

// Counted since start
struct Traffic {
    uint64_t received_bytes = 0;
    uint64_t sent_bytes = 0;
    uint64_t failed_bytes = 0;
    uint32_t received_frames = 0;
    uint32_t sent_frames = 0;
    uint32_t failed_frames = 0;
};

// Bridge between one RS485 channel and one TCP server port.
// Protocol::None: RS485 data goes to every client, data from clients is sent in order of arrival.
// Protocol::Modbus: Modbus TCP requests are sent as Modbus RTU one after the other,
// each response goes to the client that asked.
class TcpBridge {
public:
    struct ClientInfo {
        char ip[16];
        uint16_t port;
        uint32_t seconds;  // since it connected
    };
    struct Stats {
        Traffic serial;  // failed: damaged or lost while receiving, Modbus requests without a valid response
        Traffic tcp;     // failed: not delivered to a client
        uint32_t accepted = 0;
        uint32_t refused = 0;
        uint32_t replaced = 0;  // disconnected to accept a new client
        std::vector<ClientInfo> clients;
    };

    // The RS485 channel has to be started already
    esp_err_t begin(int channel, Rs485 &rs485, const ChannelConfig &cfg);
    // Apply new settings. serial: restart the UART, tcp: disconnect all clients and
    // open the port again. Returns at once, the TCP task does it.
    void restart(const ChannelConfig &cfg, bool serial, bool tcp);
    Stats stats();

private:
    struct Client {
        int fd = -1;
        bool drop = false;  // set by the RS485 task, closed by the TCP task
        ClientInfo info = {};
        uint32_t connected_at = 0;
        // Incomplete Modbus TCP request
        uint8_t request[modbus::TCP_MAX];
        size_t request_size = 0;
    };

    void run_tcp();
    void run_rs485();
    esp_err_t start_reader();
    void stop_reader();
    void apply_restart(int &listener);
    void poll_sockets(int listener);
    int open_listener();
    void accept_client(int listener);
    bool make_room();
    void receive(Client &client);
    void receive_modbus(Client &client);
    void modbus_request(Client &client, size_t size);
    void close_client(Client &client, const char *reason);
    void broadcast(const uint8_t *data, size_t size);
    bool send_to(Client &client, const uint8_t *data, size_t size);
    bool write_serial(const uint8_t *data, size_t size);
    void count_received(Traffic &traffic, size_t bytes);
    void count_serial_errors();

    int channel_ = 0;
    ChannelConfig cfg_ = {};  // changed by the TCP task while the RS485 task is stopped
    Rs485 *rs485_ = nullptr;
    std::atomic<bool> reader_running_{false};
    std::atomic<bool> stop_reader_{false};

    // Protects the clients, the statistics and the restart request.
    // Only the TCP task opens and closes clients. The mutex keeps
    // a socket from being closed while the RS485 task is sending to it.
    std::mutex mutex_;
    Client clients_[TCP_CLIENTS_MAX];
    Stats stats_;
    ChannelConfig next_cfg_ = {};
    bool restart_serial_ = false;
    bool restart_tcp_ = false;
};
