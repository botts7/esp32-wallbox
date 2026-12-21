#pragma once
// "Connected but dead" network watchdog policy (#102 follow-up).
//
// A classic ESP32 was seen with WiFi.status() == connected, RSSI fine, the
// main loop and BLE running, but no TCP traffic at all: MQTT writes stalled,
// every reconnect "TCP connect timed out", no ping reply, until power-cycled.
// wb_net's watchdog only acts when the driver reports a disconnect, so it never
// fired. This policy decides when to restart the WiFi stack, and when to reboot.
//
// Evidence the network works ("ok"): a ping reply from the router, or MQTT
// being connected. The router ping is the main signal; a router that never
// answers ping (ICMP blocked) is never held against us, and then only MQTT
// counts, with a longer timeout since a broker restart also drops MQTT.
//
// Pure C++ (no Arduino types) so it can be unit-tested on the host.
#include <stdint.h>

namespace wb_netdead {

// No evidence for this long while WiFi says connected = dead (ping baseline).
constexpr uint32_t kDeadPingMs = 120000;
// Same, when only MQTT can tell (the router never answered a ping).
constexpr uint32_t kDeadMqttMs = 300000;
// After the link comes (back) up, give it this long before judging.
constexpr uint32_t kLinkGraceMs = 60000;
// Still dead this long after the first WiFi restart of an episode: reboot.
// Only when the router ping is the evidence: with MQTT alone, a long broker
// outage (HA update, server down) looks the same, and a reboot can't fix that.
constexpr uint32_t kRebootAfterMs = 240000;
// Never restart WiFi again sooner than this: a restart needs time to associate
// and get an address, and the disconnect event can arrive late (or never, on a
// wedged stack), so "still connected" right after one means nothing.
constexpr uint32_t kRestartGapMs = 120000;

enum class Action { None, RestartWifi, Reboot };

class Policy {
public:
    // Call on every evidence that the network works (ping reply, MQTT up).
    void onOk(uint32_t now, bool viaPing) {
        _lastOk = now ? now : 1;
        if (viaPing) _pingKnown = true;
        else _mqttKnown = true;
        _firstActAt = 0;   // episode over
        _lastActAt = 0;
    }
    // WiFi went up (GOT_IP). The clock for "no evidence" restarts here.
    void onLinkUp(uint32_t now) { _linkUpAt = now ? now : 1; }

    // Decide, given whether WiFi currently reports connected.
    Action tick(uint32_t now, bool wifiUp) {
        if (!wifiUp || _linkUpAt == 0) return Action::None;
        if ((uint32_t)(now - _linkUpAt) < kLinkGraceMs) return Action::None;
        if (!_pingKnown && !_mqttKnown) return Action::None;   // nothing to judge by
        const uint32_t limit = _pingKnown ? kDeadPingMs : kDeadMqttMs;
        // Evidence older than the current link doesn't count against it.
        uint32_t since = _lastOk;
        if (since == 0 || (int32_t)(_linkUpAt - since) > 0) since = _linkUpAt;
        // Evidence stamped on another core after `now` was read: age 0.
        const int32_t age = (int32_t)(now - since);
        if (age < 0 || (uint32_t)age < limit) return Action::None;
        if (_firstActAt == 0) {
            _firstActAt = _lastActAt = now ? now : 1;
            _episodes++;
            return Action::RestartWifi;
        }
        if (_pingKnown && (uint32_t)(now - _firstActAt) >= kRebootAfterMs) return Action::Reboot;
        const uint32_t gap = _pingKnown ? kRestartGapMs : kDeadMqttMs;
        if ((uint32_t)(now - _lastActAt) < gap) return Action::None;
        _lastActAt = now ? now : 1;
        return Action::RestartWifi;
    }

    bool pingKnown() const { return _pingKnown; }
    uint32_t lastOk() const { return _lastOk; }
    uint32_t episodes() const { return _episodes; }

private:
    uint32_t _lastOk = 0;
    uint32_t _linkUpAt = 0;
    uint32_t _firstActAt = 0;
    uint32_t _lastActAt = 0;
    uint32_t _episodes = 0;
    bool _pingKnown = false;
    bool _mqttKnown = false;
};

}  // namespace wb_netdead
