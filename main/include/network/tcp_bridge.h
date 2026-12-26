/**
 * @file tcp_bridge.h
 * @brief RS485 채널 하나와 TCP 서버 포트 하나를 잇는 브리지
 *
 * 태스크 구성 (채널마다)
 * - rs485_N 태스크: RS485에서 받은 프레임을 모든 TCP 클라이언트에게 보냄. Modbus에서는 사용하지 않음
 * - tcpN 태스크: 접속을 받고 끊으며, 클라이언트의 데이터를 RS485로 보냄. 설정 변경도 여기서 적용
 *
 * 소켓을 열고 닫는 일은 tcpN 태스크만 합니다. 다른 태스크는 Client::drop을 세워 요청합니다.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include "esp_err.h"
#include "network/ip_filter.h"
#include "network/modbus.h"
#include "peripheral/rs485.h"
#include "system/event_log.h"

/** 한쪽 방향(RS485 쪽 또는 TCP 쪽)의 통신량. 부팅한 뒤부터 누적됩니다. */
struct Traffic {
    uint64_t received_bytes = 0;   ///< 받은 바이트 수
    uint64_t sent_bytes = 0;       ///< 보낸 바이트 수
    uint64_t failed_bytes = 0;     ///< 실패한 바이트 수. 의미는 Stats 참고
    uint32_t received_frames = 0;  ///< 받은 횟수
    uint32_t sent_frames = 0;      ///< 보낸 횟수
    uint32_t failed_frames = 0;    ///< 실패한 횟수
};

/**
 * @brief RS485 채널 하나와 TCP 서버 포트 하나를 잇는 브리지
 *
 * - Protocol::None: RS485에서 받은 데이터는 모든 클라이언트에게 보내고, 클라이언트의 데이터는 도착한 순서대로 RS485로 보냄
 * - Protocol::Modbus: Modbus TCP 요청을 하나씩 RTU로 보내고, 응답은 요청한 클라이언트에게만 보냄
 */
class TcpBridge {
public:
    /** 상태 화면에 표시할 클라이언트 정보 */
    struct ClientInfo {
        char ip[16];       ///< IP 주소 문자열
        uint16_t port;     ///< 클라이언트 쪽 포트
        uint32_t seconds;  ///< 접속한 뒤 지난 시간 (초)
    };
    /** 채널의 통계. 부팅한 뒤부터 누적되며 설정을 바꿔도 지워지지 않습니다. */
    struct Stats {
        Traffic serial;  ///< RS485 쪽. 실패: 수신 중 손상되거나 잃어버린 데이터, 올바른 응답이 없는 Modbus 요청
        Traffic tcp;     ///< TCP 쪽. 실패: 클라이언트에게 전달하지 못한 데이터
        uint32_t accepted = 0;  ///< 받아들인 접속 수
        uint32_t refused = 0;   ///< 최대 수를 넘어 거부한 접속 수
        uint32_t blocked = 0;   ///< 허용되지 않은 IP라서 거부한 접속 수
        uint32_t replaced = 0;  ///< 새 접속을 받으려고 끊은 접속 수
        std::vector<ClientInfo> clients;  ///< 현재 접속 중인 클라이언트
    };

    /**
     * @brief 브리지를 시작하고 태스크를 만듦
     * @param channel 채널 번호, 0부터
     * @param rs485   이미 begin()을 마친 RS485 채널. 계속 참조하므로 없어지면 안 됨
     * @param cfg     채널 설정
     * @return ESP_OK, 메모리가 부족하면 ESP_ERR_NO_MEM
     */
    esp_err_t begin(int channel, Rs485 &rs485, const ChannelConfig &cfg);
    /**
     * @brief 새 설정을 적용하도록 요청
     *
     * 요청만 남기고 바로 돌아오며, 실제 작업은 TCP 태스크가 다음 반복(보통 0.2초 이내)에서 합니다.
     * @param cfg    새 설정
     * @param serial true이면 UART를 다시 시작. TCP 접속은 유지됨
     * @param tcp    true이면 모든 클라이언트를 끊고 포트를 다시 염
     */
    void restart(const ChannelConfig &cfg, bool serial, bool tcp);
    /** @brief 허용 IP 목록을 바꿈. 바로 적용되며, 더 이상 허용되지 않는 클라이언트는 끊음 */
    void set_ip_filter(const IpFilter &filter);
    /** @brief 현재 통계의 복사본. 어느 태스크에서나 호출 가능 */
    Stats stats();

private:
    /** TCP 클라이언트 자리 하나. fd가 -1이면 빈 자리입니다. */
    struct Client {
        int fd = -1;        ///< 소켓. -1이면 빈 자리
        bool drop = false;  ///< 끊어 달라는 요청. 실제로 닫는 일은 TCP 태스크가 함
        ClientInfo info = {};  ///< 표시용 정보
        uint32_t address = 0;  ///< 허용 IP를 다시 확인할 때 쓰는 주소, 호스트 바이트 순서
        uint32_t connected_at = 0;  ///< 접속한 시각 (부팅 후 초)
        uint32_t last_data_at = 0;  ///< 마지막으로 데이터를 주고받은 시각. Timeout 판단에 사용
        /** 아직 다 받지 못한 Modbus TCP 요청 */
        uint8_t request[modbus::TCP_MAX];
        size_t request_size = 0;  ///< request에 들어 있는 바이트 수
    };

    /** TCP 태스크의 본체: 설정 변경 적용, 포트 열기, 소켓 처리를 반복 */
    void run_tcp();
    /** RS485 태스크의 본체: 받은 프레임을 모든 클라이언트에게 전달 */
    void run_rs485();
    /** RS485 태스크를 시작. Modbus이면 아무 일도 하지 않음 */
    esp_err_t start_reader();
    /** RS485 태스크를 멈추고 끝날 때까지 기다림 */
    void stop_reader();
    /** restart()로 요청된 설정 변경을 적용. TCP를 다시 시작하면 listener가 -1이 됨 */
    void apply_restart(int &listener);
    /** 소켓을 최대 0.2초 기다리고, 들어온 데이터와 새 접속을 처리 */
    void poll_sockets(int listener);
    /** TCP 포트를 열고 접속을 받을 소켓을 돌려줌. 실패하면 -1이고 errno에 이유가 남음 */
    int open_listener();
    /** 대기 중인 접속 하나를 받음. 허용 IP와 최대 수를 확인함 */
    void accept_client(int listener);
    /** 클라이언트를 하나 더 받을 수 있게 함. 받을 수 없으면 false */
    bool make_room();
    /** 클라이언트의 데이터를 읽어 그대로 RS485로 보냄 */
    void receive(Client &client);
    /** 클라이언트의 데이터를 모아 완성된 Modbus TCP 요청을 차례로 처리 */
    void receive_modbus(Client &client);
    /** Modbus 요청 하나를 RS485로 보내고 응답을 기다려 클라이언트에게 전달 */
    void modbus_request(Client &client, size_t size);
    /** 클라이언트를 끊고 자리를 비움. TCP 태스크에서만 호출 */
    void close_client(Client &client, Event event, const char *reason);
    /** 모든 클라이언트에게 데이터를 보냄 */
    void broadcast(const uint8_t *data, size_t size);
    /** 클라이언트 하나에게 데이터를 보냄. mutex_를 잡은 상태에서 호출 */
    bool send_to(Client &client, const uint8_t *data, size_t size);
    /** RS485로 데이터를 보내고 통계에 반영 */
    bool write_serial(const uint8_t *data, size_t size);
    /** 수신 통계를 한 프레임 늘림 */
    void count_received(Traffic &traffic, size_t bytes);
    /** RS485 드라이버가 모은 수신 오류를 통계에 더함 */
    void count_serial_errors();

    int channel_ = 0;         ///< 채널 번호, 0부터
    ChannelConfig cfg_ = {};  ///< 적용 중인 설정. RS485 태스크를 멈춘 동안 TCP 태스크만 바꿈
    Rs485 *rs485_ = nullptr;  ///< 연결된 RS485 채널
    std::atomic<bool> reader_running_{false};  ///< RS485 태스크가 아직 실행 중인지
    std::atomic<bool> stop_reader_{false};     ///< RS485 태스크에 끝내 달라는 요청

    /**
     * @brief 클라이언트, 허용 IP, 통계, 설정 변경 요청을 보호
     *
     * 클라이언트를 열고 닫는 일은 TCP 태스크만 합니다. RS485 태스크가 소켓에 보내는 동안 그 소켓이 닫히지 않게 하는 역할도 합니다.
     * 잠금은 재귀적이지 않으므로, 잡은 상태에서 close_client()나 count_received()를 부르면 멈춥니다.
     */
    std::mutex mutex_;
    Client clients_[TCP_CLIENTS_MAX];  ///< 클라이언트 자리
    Stats stats_;                      ///< 누적 통계. clients는 stats()에서 채움
    IpFilter filter_ = {};              ///< 허용 IP
    ChannelConfig next_cfg_ = {};       ///< restart()로 받은 새 설정
    bool restart_serial_ = false;       ///< UART를 다시 시작해야 함
    bool restart_tcp_ = false;          ///< TCP를 다시 시작해야 함
};
