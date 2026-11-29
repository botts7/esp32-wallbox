#pragma once

// Plug state before the first status poll (#89 follow-up).
//
// Straight after a gateway boot (or a BLE reconnect) there is no r_dat yet,
// so r.st reads as -1. Treating that as "no car" published car_connected OFF
// for ~20 s after every Reboot Gateway, which can trip an unplug automation,
// and could raise a false plug-in reminder. Until a status arrives the plug
// state is unknown: /api/status reports null, MQTT keeps its retained value,
// and the plug-in reminder waits.
//
// Pure, Arduino-free, so it's host-tested (test/host/test_car_state.cpp).

namespace wb_car_state {

enum class Plug : int { Unknown = -1, Unplugged = 0, Plugged = 1 };

// `st` is r_dat.st (-1 when there is no status yet); `connected` is what
// WallboxBLE::carConnectedFromCodes() decided from it.
constexpr Plug fromStatus(int st, bool connected) {
    return st < 0 ? Plug::Unknown : (connected ? Plug::Plugged : Plug::Unplugged);
}

constexpr bool known(Plug p) { return p != Plug::Unknown; }

// JSON value for /api/status: true / false / null.
constexpr const char* json(Plug p) {
    return p == Plug::Plugged ? "true" : (p == Plug::Unplugged ? "false" : "null");
}

}  // namespace wb_car_state
