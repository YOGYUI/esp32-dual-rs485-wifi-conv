#pragma once

#include <cstddef>

// Logins of the settings page. Only used by the web server task.
namespace session {

constexpr size_t TOKEN_SIZE = 33;  // hex string

// Keep the sessions over a restart from software, so that saving settings does not log out
void init();
void create(char (&token)[TOKEN_SIZE]);
// renew: count as activity. Unused sessions expire.
bool is_valid(const char *token, bool renew);
void remove(const char *token);
void remove_all();

}  // namespace session
