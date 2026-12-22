// See wb_netprobe.h.
#include "wb_netprobe.h"

#include <Arduino.h>

#include "wb_netdead.h"
#include "wb_net.h"
#include "wb_log.h"

#ifndef WB_ETH_W5500
#include <WiFi.h>
#include "ping/ping_sock.h"
#include "wb_config.h"
#include "wb_mqtt.h"
#endif

namespace wb_netprobe {

#ifdef WB_ETH_W5500

void tick() {}
void toJson(JsonObject) {}

#else

static const uint32_t kProbeEveryMs = 30000;

static wb_netdead::Policy _policy;
static esp_ping_handle_t  _ping = nullptr;
static volatile bool      _pingDone = false;
// Session generation, passed to the callbacks: a stopped session's late
// on_ping_end must not mark the next session done.
static volatile uint32_t  _gen = 0;
static volatile uint32_t  _pingOkAt = 0;    // millis of the last reply (ping task)
static volatile uint32_t  _pingReplies = 0;
static uint32_t           _pingSeenOkAt = 0;
static uint32_t           _lastProbeAt = 0;
static uint32_t           _seenLinkUp = 0;
static uint32_t           _restarts = 0;

// Ping callbacks run on the ping task: only store words.
static void _onReply(esp_ping_handle_t, void*) {
    _pingOkAt = millis();
    _pingReplies = _pingReplies + 1;
}
static void _onEnd(esp_ping_handle_t, void* arg) {
    if ((uint32_t)(uintptr_t)arg == _gen) _pingDone = true;
}

static void _startProbe(uint32_t now) {
    // Count the attempt whatever happens: a failed start (no heap, no socket)
    // waits for the next interval instead of retrying every loop pass.
    _lastProbeAt = now;
    IPAddress gw = WiFi.gatewayIP();
    if (gw == IPAddress()) return;
#ifdef WB_NETPROBE_TEST_DEAD
    // Test builds only: after the first probe, ping an unreachable address
    // (TEST-NET-1) so the restart and reboot path can be exercised.
    if (_pingReplies > 0) gw = IPAddress(192, 0, 2, 1);
#endif
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr.type = IPADDR_TYPE_V4;
    cfg.target_addr.u_addr.ip4.addr = static_cast<uint32_t>(gw);
    cfg.count       = 3;
    cfg.interval_ms = 1000;
    cfg.timeout_ms  = 1500;
    cfg.task_stack_size = 2560;
    esp_ping_callbacks_t cbs = {};
    cbs.on_ping_success = _onReply;
    cbs.on_ping_end     = _onEnd;
    _gen = _gen + 1;
    cbs.cb_args         = (void*)(uintptr_t)_gen;
    _pingDone = false;
    if (esp_ping_new_session(&cfg, &cbs, &_ping) != ESP_OK) { _ping = nullptr; return; }
    if (esp_ping_start(_ping) != ESP_OK) {
        esp_ping_delete_session(_ping);
        _ping = nullptr;
        return;
    }
}

void tick() {
    const uint32_t now = millis();
    const bool up = wb_net::isConnected();

    // Finish a probe whose session ended (delete it from this task, not the
    // ping task's own callback).
    if (_ping && _pingDone) {
        esp_ping_stop(_ping);
        esp_ping_delete_session(_ping);
        _ping = nullptr;
    }

    const uint32_t linkUp = wb_net::lastConnectedAtMs();
    if (linkUp && linkUp != _seenLinkUp) {
        _seenLinkUp = linkUp;
        _policy.onLinkUp(linkUp);
    }

    const uint32_t okAt = _pingOkAt;
    if (okAt && okAt != _pingSeenOkAt) {
        _pingSeenOkAt = okAt;
        _policy.onOk(okAt, true);
    }
#ifndef WB_NETPROBE_TEST_DEAD
    if (wallboxMQTT.isConnected()) _policy.onOk(now, false);
#endif

    if (up && !_ping && (_lastProbeAt == 0 || (uint32_t)(now - _lastProbeAt) >= kProbeEveryMs))
        _startProbe(now);

    switch (_policy.tick(now, up)) {
        case wb_netdead::Action::None:
            break;
        case wb_netdead::Action::RestartWifi: {
            _restarts++;
            const uint32_t age = _policy.lastOk() ? (now - _policy.lastOk()) / 1000 : 0;
            Log.printf("[NET] WiFi says connected but nothing gets through (no %s for %us)\n",
                       _policy.pingKnown() ? "router ping reply or MQTT" : "MQTT connection",
                       (unsigned)age);
            if (_ping) { esp_ping_stop(_ping); esp_ping_delete_session(_ping); _ping = nullptr; }
            _gen = _gen + 1;   // ignore that session's late on_ping_end
            wb_net::restartStack("connected but dead (#102)");
            break;
        }
        case wb_netdead::Action::Reboot:
            Log.println("[NET] still no traffic after WiFi restarts, rebooting to recover");
            delay(50);
            ESP.restart();
            break;
    }
}

void toJson(JsonObject out) {
    const uint32_t now = millis();
    out["net_ping_ok"] = _policy.pingKnown();
    const int32_t age = _policy.lastOk() ? (int32_t)(now - _policy.lastOk()) : -1000;
    out["net_ok_age_s"] = (age < 0 && _policy.lastOk()) ? 0 : age / 1000;
    out["net_dead_episodes"] = _policy.episodes();
    out["net_dead_restarts"] = _restarts;
}

#endif  // WB_ETH_W5500

}  // namespace wb_netprobe
