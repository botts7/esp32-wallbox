// Host unit test for wb_failsafe.h (heartbeat failsafe).
// Build and run:  g++ -std=c++17 -I include test/host/test_failsafe.cpp -o t && ./t
#include <cassert>
#include <cstdio>
#include <cstring>
#include "wb_failsafe.h"

using namespace wb_failsafe;

static Config cfg() {
    Config c;
    c.enabled = true; c.timeoutMs = 180000; c.amps = 8; c.reapplyMs = 30000;
    c.tripOnHaOffline = true;
    return c;
}

static bool clampStr(const char* met, const char* par, int limit, const char* expect) {
    char out[12] = {0};
    bool changed = clampSetCurrentPar(met, par, limit, out, sizeof(out));
    if (!expect) return !changed;
    return changed && std::strcmp(out, expect) == 0;
}

int main() {
    // Disabled: never trips, never clamps.
    {
        Config c = cfg(); c.enabled = false;
        Machine m(c); m.begin(0);
        assert(!m.tick(10000000, true, 25));
        assert(!m.tripped());
        assert(m.clamp(25) == 25);
    }
    // Boot with no heartbeat: trips at the timeout, reason boot_no_heartbeat.
    {
        Machine m(cfg()); m.begin(1000);
        assert(!m.tick(1000 + 179999, true, 25));
        assert(!m.tripped());
        assert(m.tick(1000 + 180000, true, 25));
        assert(m.tripped() && m.reason() == Reason::BOOT_NO_HEARTBEAT);
        assert(m.consumeChanged() && !m.consumeChanged());
    }
    // Heartbeats keep it healthy; stopping them trips with heartbeat_timeout.
    {
        Machine m(cfg()); m.begin(0);
        for (uint32_t t = 60000; t <= 600000; t += 60000) {
            m.heartbeat(t);
            assert(!m.tick(t + 1, true, 25));
        }
        assert(!m.tripped());
        assert(!m.tick(600000 + 179000, true, 25));
        assert(m.tick(600000 + 180000, true, 25));
        assert(m.reason() == Reason::HEARTBEAT_TIMEOUT);
    }
    // Re-send every reapplyMs until the charger reports a safe value.
    {
        Machine m(cfg()); m.begin(0);
        assert(m.tick(180000, true, 25));        // first send
        assert(!m.tick(190000, true, 25));       // within reapply window
        assert(m.tick(210000, true, 25));        // re-send
        assert(!m.tick(215000, true, 8));        // charger now at 8: stop
        assert(!m.tick(300000, true, 8));
        assert(!m.tick(400000, true, 6));        // already below: left alone
        assert(m.tick(500000, true, 16));        // someone raised it: re-send
    }
    // BLE down: wait, then send at once on reconnect.
    {
        Machine m(cfg()); m.begin(0);
        assert(!m.tick(200000, false, 25));
        assert(m.tripped());
        assert(m.tick(200500, true, 25));
    }
    // Unknown charger current (-1) still sends.
    {
        Machine m(cfg()); m.begin(0);
        assert(m.tick(180000, true, -1));
    }
    // homeassistant/status offline trips immediately; online alone does not
    // clear the trip; the next heartbeat does.
    {
        Machine m(cfg()); m.begin(0);
        m.heartbeat(10000);
        m.haStatus(false);
        assert(m.tick(10001, true, 25));
        assert(m.reason() == Reason::HA_OFFLINE);
        m.haStatus(true);
        assert(!m.tick(10002, true, 25));        // reapply window
        assert(m.tripped());
        m.consumeChanged();
        m.heartbeat(40000);
        assert(!m.tripped() && m.reason() == Reason::NONE);
        assert(m.consumeChanged());
        assert(!m.tick(40001, true, 25));        // healthy again, no send
    }
    // homeassistant/status offline is ignored unless tripOnHaOffline is set.
    {
        Config c = cfg(); c.tripOnHaOffline = false;
        Machine m(c); m.begin(0);
        m.heartbeat(10000);
        m.haStatus(false);
        assert(!m.tick(10001, true, 25));
        assert(!m.tripped());
        assert(m.tick(10000 + 180000, true, 25));   // the heartbeat timeout still applies
        assert(m.reason() == Reason::HEARTBEAT_TIMEOUT);
    }
    // configure() replaces the settings (used at boot from /config).
    {
        Machine m; m.begin(0);
        assert(!m.tick(10000000, true, 25));     // default: disabled
        m.configure(cfg());
        m.begin(0);
        assert(m.tick(180000, true, 25));
    }
    // Settings limits.
    {
        assert(clampTimeoutS(0) == kMinTimeoutS && clampTimeoutS(999999) == kMaxTimeoutS);
        assert(clampTimeoutS(300) == 300);
        assert(clampAmps(0) == kMinAmps && clampAmps(99) == kMaxAmps && clampAmps(10) == 10);
    }
    // The shared clamp for BAPI writes: only w_mxI, only above the limit,
    // and anything that isn't a plain integer is replaced (fail closed).
    {
        assert(clampStr("w_mxI", "25", 8, "8"));
        assert(clampStr("w_mxI", " 25 ", 8, "8"));
        assert(clampStr("w_mxI", "\"25\"", 8, "8"));
        assert(clampStr("w_mxI", "8", 8, nullptr));
        assert(clampStr("w_mxI", "6", 8, nullptr));
        assert(clampStr("w_mxI", "\"6\"", 8, nullptr));
        assert(clampStr("w_mxI", "null", 8, "8"));
        assert(clampStr("w_mxI", "", 8, "8"));
        assert(clampStr("w_mxI", nullptr, 8, "8"));
        assert(clampStr("w_mxI", "16.5", 8, "8"));
        assert(clampStr("w_mxI", "{\"v\":16}", 8, "8"));
        assert(clampStr("w_cha", "1", 8, nullptr));
        assert(clampStr("r_dat", "null", 8, nullptr));
        assert(clampStr(nullptr, "25", 8, nullptr));
        char tiny[2];
        assert(!clampSetCurrentPar("w_mxI", "25", 8, tiny, sizeof(tiny)));   // no room: caller keeps par
    }
    // Clamp only while tripped and only downwards.
    {
        Machine m(cfg()); m.begin(0);
        assert(m.clamp(25) == 25);
        m.tick(180000, true, 25);
        assert(m.clamp(25) == 8);
        assert(m.clamp(6) == 6);
        m.heartbeat(181000);
        assert(m.clamp(25) == 25);
    }
    // millis() wraparound.
    {
        Machine m(cfg()); m.begin(0xFFFFFFFFu - 1000);
        assert(!m.tick(100000, true, 25));        // 101 s after begin
        assert(m.tick(179000, true, 25));         // 180 s after begin
    }
    std::printf("test_failsafe: all passed\n");
    return 0;
}
