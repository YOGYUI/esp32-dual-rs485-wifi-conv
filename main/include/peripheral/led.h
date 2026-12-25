#pragma once

enum class LedStatus {
    Connecting,    // slow blink
    AccessPoint,   // two short flashes
    Connected,     // on
    FactoryReset,  // fast blink
};

namespace led {

void init();
void set_status(LedStatus status);
// Called for every RS485 transfer
void notify_activity();

}  // namespace led
