#pragma once
// Connected-but-dead network watchdog (#102 follow-up). Pings the router every
// 30 s and feeds that, plus MQTT state, into wb_netdead::Policy, which restarts
// the WiFi stack and finally reboots when WiFi says connected but nothing gets
// through. See wb_netdead.h for the policy.
#include <stdint.h>
#include <ArduinoJson.h>

namespace wb_netprobe {

// Main-loop tick. Cheap when idle. No-op on the Ethernet build.
void tick();

// For /diag: last evidence age, whether the router answers ping, episodes.
void toJson(JsonObject out);

}  // namespace wb_netprobe
