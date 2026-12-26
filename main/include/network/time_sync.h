#pragma once

#include <cstdint>

// System time from an NTP server
namespace time_sync {

// Start, or start again with another server. Empty: off.
void begin(const char *server);
// Seconds since 1970 (UTC), 0 while the time is unknown
int64_t now();
// Seconds since the last answer of the server, -1: none since start
int64_t last_sync_age();

}  // namespace time_sync
