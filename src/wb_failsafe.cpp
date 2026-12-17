// Heartbeat failsafe: gateway glue. The state machine and the clamp are pure
// C++ in include/wb_failsafe.h (host-tested); this file wires them to the
// /config settings, the BLE status cache, the BLE queue and MQTT.
#include "wb_failsafe.h"

#include <atomic>
#include <ArduinoJson.h>

#include "wb_config.h"
#include "wb_ble.h"
#include "wb_mqtt.h"
#include "wb_log.h"
#include "bapi.h"

namespace wb_failsafe {

// Owned by the main loop (begin()/loop()) only.
static Machine g_machine;

// Inputs posted from any task, consumed by loop().
static std::atomic<uint32_t> s_hbCount{0};
static std::atomic<uint32_t> s_hbConsumed{0};   // s_hbCount as of loop()'s last read
static std::atomic<int8_t>   s_haStatus{-1};   // -1 none, 0 offline, 1 online

// Snapshot published by loop() for readers on other tasks.
static std::atomic<bool>     s_enabled{false};
static std::atomic<bool>     s_tripped{false};
static std::atomic<uint8_t>  s_reason{0};
static std::atomic<int>      s_amps{kDefaultAmps};
static std::atomic<uint32_t> s_lastHbMs{0};
static std::atomic<bool>     s_everHb{false};

void begin() {
    const WBConfig& c = configMgr.get();
    Config fc;
    fc.enabled         = c.failsafeEnabled;
    fc.timeoutMs       = clampTimeoutS(c.failsafeTimeoutS) * 1000UL;
    fc.amps            = clampAmps(c.failsafeAmps);
    fc.reapplyMs       = kReapplyMs;
    fc.tripOnHaOffline = c.failsafeHaOffline;
    g_machine.configure(fc);
    g_machine.begin(millis());
    s_enabled = fc.enabled;
    s_amps    = fc.amps;
    if (fc.enabled) {
        Log.printf("[Failsafe] enabled: %lu s timeout, %d A, trip on HA offline: %s\n",
                   (unsigned long)(fc.timeoutMs / 1000), fc.amps,
                   fc.tripOnHaOffline ? "yes" : "no");
    }
}

void noteHeartbeat(const char* source) {
    s_lastHbMs = millis();
    s_everHb   = true;
    s_hbCount.fetch_add(1);
    (void)source;   // logged by loop() only when it clears a trip
}

void noteHaStatus(bool online) { s_haStatus = online ? 1 : 0; }

bool enabled()         { return s_enabled; }
bool tripOnHaOffline() { return g_machine.config().tripOnHaOffline; }  // fixed after begin()
bool tripped()         { return s_tripped; }

// A heartbeat that loop() hasn't consumed yet already ends the trip: a
// controller that sends a heartbeat and immediately sets a higher current
// must not be clamped by the up-to-one-second-old snapshot.
static bool heartbeatPending() { return s_hbCount.load() != s_hbConsumed.load(); }

const char* clampRequest(const char* met, const char* par, char* buf, size_t bufLen,
                         String& big) {
    if (!s_enabled || !s_tripped || heartbeatPending()) return par;
    const int limit = s_amps;
    if (isScheduleWrite(met)) {
        if (!par) return par;
        const size_t len = strlen(par);
        const size_t need = len + len / 4 + 16;   // each replaced value grows by <= 1 char
        char* tmp = (char*)malloc(need);
        const int n = tmp ? clampScheduleMcr(par, limit, tmp, need) : -1;
        if (n > 0) big = tmp;
        if (tmp) free(tmp);
        if (n < 0 || (n > 0 && big.length() == 0)) {
            Log.printf("[Failsafe] %s refused: no memory to clamp it (failsafe active)\n", met);
            return nullptr;
        }
        if (n == 0) return par;
        Log.printf("[Failsafe] %s: %d schedule max current(s) clamped to %d A (failsafe active)\n",
                   met, n, limit);
        return big.c_str();
    }
    if (!clampSetCurrentPar(met, par, limit, buf, bufLen)) return par;
    Log.printf("[Failsafe] %s %s clamped to %d A (failsafe active)\n",
               met, par ? par : "(null)", limit);
    return buf;
}

String stateJson() {
    const uint32_t now = millis();
    JsonDocument d;
    d["enabled"]            = (bool)s_enabled;
    // A heartbeat that loop() hasn't consumed yet already ends the trip, so
    // the /api/heartbeat reply right after a heartbeat reads not-active.
    const bool hbPending = heartbeatPending();
    d["active"]             = s_enabled && s_tripped && !hbPending;
    d["reason"]             = hbPending ? "none" : reasonStr((Reason)s_reason.load());
    d["amps"]               = (int)s_amps;
    d["timeout_s"]          = g_machine.config().timeoutMs / 1000;   // fixed after begin()
    d["trip_on_ha_offline"] = g_machine.config().tripOnHaOffline;
    if (s_everHb) d["hb_age_s"] = (now - s_lastHbMs) / 1000;
    else          d["hb_age_s"] = nullptr;
    String json;
    serializeJson(d, json);
    return json;
}

void loop() {
    if (!s_enabled) return;
    static uint32_t lastTick = 0, lastPub = 0, lastSeq = 0, hbSeen = 0;
    static int cur = -1;   // charger-reported max current (r.cur), -1 unknown
    const uint32_t now = millis();
    if (now - lastTick < 1000) return;
    lastTick = now;

    // Inputs posted by other tasks since the last tick.
    const uint32_t hb = s_hbCount.load();
    if (hb != hbSeen) {
        hbSeen = hb;
        const bool wasTripped = g_machine.tripped();
        g_machine.heartbeat(now);
        if (wasTripped) Log.println("[Failsafe] heartbeat back - failsafe cleared");
    }
    const int8_t ha = s_haStatus.exchange(-1);
    if (ha >= 0) {
        g_machine.haStatus(ha == 1);
        Log.printf("[Failsafe] Home Assistant reports %s\n", ha == 1 ? "online" : "offline");
    }

    // The charger's own max current, straight from the BLE status cache, so
    // this works without WiFi/MQTT.
    String resp; uint32_t seq = 0;
    wallboxBLE.copyCachedStatus(resp, seq);
    if (seq != 0 && seq != lastSeq && !resp.isEmpty()) {
        lastSeq = seq;
        JsonDocument d;
        if (deserializeJson(d, resp) == DeserializationError::Ok && d["r"]["cur"].is<int>())
            cur = d["r"]["cur"].as<int>();
    }

    const bool send = g_machine.tick(now, wallboxBLE.isConnected(), cur);
    s_tripped = g_machine.tripped();
    s_reason  = (uint8_t)g_machine.reason();
    s_hbConsumed = hbSeen;   // after s_tripped, so readers never see a stale trip
    if (send) {
        const int amps = g_machine.config().amps;
        char par[8];
        snprintf(par, sizeof(par), "%d", amps);
        Log.printf("[Failsafe] ACTIVE (%s): setting charger to %d A (charger reports %d A)\n",
                   reasonStr(g_machine.reason()), amps, cur);
        wallboxBLE.enqueueRequest(bapi::MET_SET_CURRENT, par);
    }
    if (g_machine.consumeChanged()) {
        Log.printf("[Failsafe] state -> %s (%s)\n",
                   g_machine.tripped() ? "ACTIVE" : "cleared",
                   reasonStr(g_machine.reason()));
        wallboxMQTT.publishFailsafe();
        lastPub = now;
    } else if (now - lastPub >= 60000) {
        wallboxMQTT.publishFailsafe();   // refresh hb_age_s; no-op when MQTT down
        lastPub = now;
    }
}

}  // namespace wb_failsafe
