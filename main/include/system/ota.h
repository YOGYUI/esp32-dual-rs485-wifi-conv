#pragma once

#include <cstddef>
#include <functional>

// Firmware update into the unused one of the two app partitions
namespace ota {

// Reads up to size bytes, returns the number or a value <= 0 on failure
using Source = std::function<int(char *data, size_t size)>;

// Install an image of this size, it runs after the next restart.
// Returns nullptr, or an error code for the settings page.
const char *install(const Source &source, size_t size);

// Keep the running firmware. The bootloader goes back to the previous one when
// a new firmware restarts before this was called.
void confirm();

}  // namespace ota
