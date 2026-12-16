#pragma once
// Heartbeat failsafe: drop the charger to a safe current when the controller
// (Home Assistant, the integration, an add-on...) goes silent.
//
// Use case: the controller does the household load balancing and drives the
// charger's max current. If it stops (restart, crash, broker down, network
// cut), the last setpoint stays on the charger indefinitely, which can trip
// the household main breaker when other loads come on. With the failsafe
// enabled (/config, off by default) the controller sends a heartbeat at a
// fixed rate, over MQTT (<base>/cmd/heartbeat, any payload) or HTTP
// (/api/heartbeat). The gateway trips when:
//   - no heartbeat arrives for timeoutMs (also counted from boot, so a gateway
//     that boots while the controller is down still trips), or
//   - optionally, Home Assistant announces it is going away
//     (homeassistant/status = "offline"). Off by default: it also trips on
//     every clean HA restart.
// While tripped the gateway:
//   - sends the failsafe current (only ever lowers: a setpoint already at or
//     below the failsafe value is left alone) and re-sends it every reapplyMs
//     while the charger's own r.cur reports more, so a missed BLE write, a
//     BLE reconnect or a change made outside the gateway (Wallbox app) heals.
//     A charger that never reports r.cur (Copper SB) gets it once per trip;
//   - clamps every current write that goes through the gateway (web UI,
//     /api/command, MQTT cmd/current and cmd/schedule, raw BAPI over HTTP or
//     MQTT) to the failsafe value: w_mxI (clampSetCurrentPar) and the max
//     current of schedule writes (clampScheduleMcr), from their single caller
//     in WallboxBLE::_sendCommandDirect. A heartbeat that has arrived but not
//     been processed yet already lifts the clamp.
// It never starts, stops, pauses or resumes charging.
// The next heartbeat clears the trip; the controller then sets the current
// it wants. Nothing is restored automatically.
//
// This header is pure C++ (no Arduino types) so the state machine and the
// clamp can be unit-tested on the host: test/host/test_failsafe.cpp. The
// gateway glue (config, task-safe inputs, BLE/MQTT) is in the WB_FS_GLUE
// section below and src/wb_failsafe.cpp.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

namespace wb_failsafe {

// Defaults and limits for the /config settings.
constexpr uint32_t kDefaultTimeoutS = 180;   // 3 missed 60 s heartbeats
constexpr uint32_t kMinTimeoutS     = 60;
constexpr uint32_t kMaxTimeoutS     = 3600;
constexpr int      kDefaultAmps     = 8;     // ~1.8 kW single phase
constexpr int      kMinAmps         = 6;     // charger floor
constexpr int      kMaxAmps         = 32;
constexpr uint32_t kReapplyMs       = 30000;

// The BAPI write that sets the charger's max current (bapi::MET_SET_CURRENT).
// Duplicated here so this header stays free of Arduino includes.
constexpr const char* kSetCurrentMet = "w_mxI";

enum class Reason : uint8_t {
    NONE = 0,
    BOOT_NO_HEARTBEAT,   // no heartbeat since boot within the timeout
    HEARTBEAT_TIMEOUT,   // heartbeats stopped
    HA_OFFLINE,          // homeassistant/status = offline (if enabled)
};

inline const char* reasonStr(Reason r) {
    switch (r) {
        case Reason::BOOT_NO_HEARTBEAT: return "boot_no_heartbeat";
        case Reason::HEARTBEAT_TIMEOUT: return "heartbeat_timeout";
        case Reason::HA_OFFLINE:        return "ha_offline";
        default:                        return "none";
    }
}

inline uint32_t clampTimeoutS(uint32_t s) {
    return s < kMinTimeoutS ? kMinTimeoutS : (s > kMaxTimeoutS ? kMaxTimeoutS : s);
}
inline int clampAmps(int a) {
    return a < kMinAmps ? kMinAmps : (a > kMaxAmps ? kMaxAmps : a);
}

struct Config {
    bool     enabled         = false;
    uint32_t timeoutMs       = kDefaultTimeoutS * 1000UL;
    int      amps            = kDefaultAmps;
    uint32_t reapplyMs       = kReapplyMs;
    bool     tripOnHaOffline = false;
};

// The clamp shared by every current write. `met`/`par` are a BAPI request.
// If it is a set-current (w_mxI) above `limit`, writes the limit into `out`
// and returns true; the caller then sends `out` instead of `par`. A par that
// isn't a plain integer is treated as unsafe and replaced too (fail closed).
// Returns false (send `par` unchanged) for every other method or a value
// already at or below the limit.
inline bool clampSetCurrentPar(const char* met, const char* par, int limit,
                               char* out, size_t outLen) {
    if (!met || strcmp(met, kSetCurrentMet) != 0 || !out || outLen < 4) return false;
    bool ok = false;
    long v = 0;
    if (par) {
        const char* p = par;
        while (*p && isspace((unsigned char)*p)) p++;
        bool quoted = (*p == '"');
        if (quoted) p++;
        char* end = nullptr;
        v = strtol(p, &end, 10);
        if (end && end != p) {
            if (quoted && *end == '"') end++;
            while (*end && isspace((unsigned char)*end)) end++;
            ok = (*end == '\0');
        }
    }
    if (ok && v <= limit) return false;
    snprintf(out, outLen, "%d", limit);
    return true;
}

// Schedule writes carry their own max current per entry ("mcr" in the s_sch
// JSON, and in a JSON w_sch payload). While tripped every mcr is lowered to
// `limit`: values above it, and 0/1, which the charger reads as "no limit"
// (its own maximum). A value that isn't a plain integer is replaced too (fail
// closed). The legacy packed w_sch string ("<sid><start><stop><days>") has no
// current field and passes unchanged. Note the clamped value is what the
// charger stores, so the schedule keeps it until it is saved again.
// Writes the result into `out` and returns how many values it replaced (0:
// send `par` unchanged), or -1 if `out` is too small (don't send `par`).
// Each replaced value grows by at most one character.
constexpr const char* kSetScheduleMet    = "w_sch";
constexpr const char* kSetAdvScheduleMet = "s_sch";

inline bool isScheduleWrite(const char* met) {
    return met && (strcmp(met, kSetScheduleMet) == 0 || strcmp(met, kSetAdvScheduleMet) == 0);
}

inline int clampScheduleMcr(const char* par, int limit, char* out, size_t outLen) {
    if (!par) return 0;
    if (!out || outLen == 0) return -1;
    size_t o = 0;
    int replaced = 0;
    const char* p = par;
    auto put = [&](const char* src, size_t len) -> bool {
        if (o + len >= outLen) return false;
        memcpy(out + o, src, len);
        o += len;
        return true;
    };
    while (*p) {
        const char* key = strstr(p, "\"mcr\"");
        if (!key) { if (!put(p, strlen(p))) return -1; break; }
        const char* q = key + 5;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != ':') {                       // "mcr" that isn't a key
            if (!put(p, (size_t)(q - p))) return -1;
            p = q;
            continue;
        }
        q++;
        while (*q && isspace((unsigned char)*q)) q++;
        const char* v = q;                     // the value starts here
        char* end = nullptr;
        long val = strtol(v, &end, 10);
        bool isInt = end && end != v &&
                     (*end == ',' || *end == '}' || *end == ']' || *end == '\0' ||
                      isspace((unsigned char)*end));
        const char* vend = isInt ? end : v;
        if (!isInt) {                          // skip a string or bare token
            if (*vend == '"') {
                vend++;
                while (*vend && *vend != '"') { if (*vend == '\\' && vend[1]) vend++; vend++; }
                if (*vend == '"') vend++;
            } else {
                while (*vend && *vend != ',' && *vend != '}' && *vend != ']' &&
                       !isspace((unsigned char)*vend)) vend++;
            }
        }
        if (!put(p, (size_t)(v - p))) return -1;
        if (isInt && val > 1 && val <= limit) {
            if (!put(v, (size_t)(vend - v))) return -1;
        } else {
            char num[12];
            int n = snprintf(num, sizeof(num), "%d", limit);
            if (!put(num, (size_t)n)) return -1;
            replaced++;
        }
        p = vend;
    }
    out[o] = '\0';
    return replaced;
}

class Machine {
public:
    explicit Machine(const Config& c = Config()) : _cfg(c) {}

    const Config& config() const { return _cfg; }
    void configure(const Config& c) { _cfg = c; }

    // Boot: the timeout window starts now.
    void begin(uint32_t now) { _lastHb = now; _everHb = false; }

    // Any heartbeat: the controller is alive. Clears HA_OFFLINE and any trip.
    void heartbeat(uint32_t now) {
        _lastHb = now;
        _everHb = true;
        _haOffline = false;
        if (_tripped) { _tripped = false; _reason = Reason::NONE; _changed = true; }
    }

    // homeassistant/status. Only acted on when tripOnHaOffline is set.
    // "offline" trips on the next tick; "online" only clears the offline flag:
    // the trip itself ends with the next heartbeat.
    void haStatus(bool online) { _haOffline = !online; }

    // Evaluate. chargerCur = the charger's reported max current (r.cur), -1 if
    // unknown. Returns true when the caller must send the failsafe current now.
    bool tick(uint32_t now, bool bleConnected, int chargerCur) {
        if (!_cfg.enabled) return false;
        if (!_tripped) {
            if (_cfg.tripOnHaOffline && _haOffline) trip(Reason::HA_OFFLINE);
            else if ((uint32_t)(now - _lastHb) >= _cfg.timeoutMs)
                trip(_everHb ? Reason::HEARTBEAT_TIMEOUT : Reason::BOOT_NO_HEARTBEAT);
        }
        if (!_tripped || !bleConnected) return false;
        if (chargerCur >= 0 && chargerCur <= _cfg.amps) return false;   // already safe
        // A charger that doesn't report r.cur (-1, Copper SB) gets one send per
        // trip: re-sending every reapplyMs can't tell whether it took.
        if (_applied && chargerCur < 0) return false;
        if (_applied && (uint32_t)(now - _lastApply) < _cfg.reapplyMs) return false;
        _applied = true;
        _lastApply = now;
        return true;
    }

    // Clamp a requested current while tripped (only lowers).
    int clamp(int amps) const {
        return (_cfg.enabled && _tripped && amps > _cfg.amps) ? _cfg.amps : amps;
    }

    bool   tripped() const { return _tripped; }
    Reason reason()  const { return _reason; }
    uint32_t heartbeatAgeMs(uint32_t now) const { return now - _lastHb; }
    bool   everHeartbeat() const { return _everHb; }

    // True once after each trip / clear, so the caller publishes the state.
    bool consumeChanged() { bool c = _changed; _changed = false; return c; }

private:
    void trip(Reason r) {
        _tripped = true; _reason = r; _changed = true;
        _applied = false;   // send immediately on the first eligible tick
    }

    Config   _cfg;
    uint32_t _lastHb = 0;
    uint32_t _lastApply = 0;
    bool     _everHb = false;
    bool     _haOffline = false;
    bool     _tripped = false;
    bool     _applied = false;
    bool     _changed = false;
    Reason   _reason = Reason::NONE;
};

}  // namespace wb_failsafe

#ifdef ARDUINO
// ---- WB_FS_GLUE: gateway side (src/wb_failsafe.cpp) ----
// The Machine above is owned by the main loop. Inputs that arrive on other
// tasks (MQTT callback, AsyncTCP, BLE task) only post to atomics through the
// note*() calls; loop() consumes them, so the Machine is never touched
// concurrently. clampRequest() reads a published snapshot and is safe from any
// task.
#include <Arduino.h>

namespace wb_failsafe {

// Setup, after configMgr.begin(): load the /config settings, start the
// timeout window.
void begin();
// Main loop, every iteration (before the AP/no-WiFi early return).
void loop();

// Any task. source is for the log only ("mqtt", "http").
void noteHeartbeat(const char* source);
void noteHaStatus(bool online);

bool enabled();
bool tripOnHaOffline();
bool tripped();

// The single clamp for every BAPI write (called from
// WallboxBLE::_sendCommandDirect). Returns `par`; or `buf` holding the
// failsafe current when a w_mxI above it must be lowered; or `big` holding a
// schedule write with its max currents lowered; or nullptr when a schedule
// write can't be clamped (no memory): the caller must not send it. A
// pending, not yet processed heartbeat already lifts the clamp. Any task.
const char* clampRequest(const char* met, const char* par, char* buf, size_t bufLen,
                         String& big);

// {"enabled":..,"active":..,"reason":..,"amps":..,"timeout_s":..,
//  "trip_on_ha_offline":..,"hb_age_s":..} for /api/status, /api/heartbeat
// and the retained <base>/failsafe topic.
String stateJson();

}  // namespace wb_failsafe
#endif
