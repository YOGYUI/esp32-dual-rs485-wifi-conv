#pragma once

#include "definition.h"
#include "esp_err.h"
#include "network/tcp_bridge.h"

namespace web {

// Settings page and API on port 80
esp_err_t begin(const TcpBridge (&bridges)[RS485_CHANNEL_COUNT]);

}  // namespace web
