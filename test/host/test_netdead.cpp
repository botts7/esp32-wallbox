// Host test for include/wb_netdead.h
#include <cassert>
#include <cstdio>
#include "wb_netdead.h"

using namespace wb_netdead;

int main() {
    const uint32_t S = 1000;

    // Nothing known yet (no ping reply, no MQTT ever): never acts.
    {
        Policy p;
        p.onLinkUp(1 * S);
        assert(p.tick(1000 * S, true) == Action::None);
    }

    // The #102 hang: ping worked, then stops while WiFi says connected.
    {
        Policy p;
        p.onLinkUp(1 * S);
        p.onOk(10 * S, true);
        assert(p.tick(100 * S, true) == Action::None);             // within grace + limit
        assert(p.tick(10 * S + kDeadPingMs - 1, true) == Action::None);
        assert(p.tick(10 * S + kDeadPingMs, true) == Action::RestartWifi);
        assert(p.episodes() == 1);
        // WiFi drops for the restart: no action while down.
        assert(p.tick(140 * S, false) == Action::None);
        // Back up at 140 s: grace, then the limit again from the new link.
        p.onLinkUp(140 * S);
        assert(p.tick(150 * S, true) == Action::None);
        assert(p.tick(140 * S + kDeadPingMs - 1, true) == Action::None);
        assert(p.tick(140 * S + kDeadPingMs, true) == Action::RestartWifi);  // 2nd restart
        // Still dead long after the first restart: reboot.
        p.onLinkUp(270 * S);
        assert(p.tick(130 * S + kRebootAfterMs + 30 * S + kDeadPingMs, true) == Action::Reboot);
    }

    // A ping reply after a restart ends the episode: no reboot later.
    {
        Policy p;
        p.onLinkUp(1 * S);
        p.onOk(10 * S, true);
        assert(p.tick(130 * S, true) == Action::RestartWifi);
        p.onLinkUp(140 * S);
        p.onOk(145 * S, true);
        assert(p.tick(250 * S, true) == Action::None);
        assert(p.tick(145 * S + kDeadPingMs, true) == Action::RestartWifi);   // new episode
        assert(p.episodes() == 2);
    }

    // Router never answers ping: only MQTT counts, with the longer limit.
    {
        Policy p;
        p.onLinkUp(1 * S);
        p.onOk(20 * S, false);
        assert(!p.pingKnown());
        assert(p.tick(20 * S + kDeadPingMs, true) == Action::None);     // broker restart is fine
        assert(p.tick(20 * S + kDeadMqttMs, true) == Action::RestartWifi);
    }

    // Steady evidence: never acts.
    {
        Policy p;
        p.onLinkUp(1 * S);
        for (uint32_t t = 30; t < 3600; t += 30) {
            p.onOk(t * S, true);
            assert(p.tick(t * S + 5 * S, true) == Action::None);
        }
    }

    // Grace after link up even if old evidence is ancient.
    {
        Policy p;
        p.onLinkUp(1 * S);
        p.onOk(5 * S, true);
        p.onLinkUp(5000 * S);
        assert(p.tick(5000 * S + kLinkGraceMs - 1, true) == Action::None);
        assert(p.tick(5000 * S + kDeadPingMs - 1, true) == Action::None);   // counted from link up
        assert(p.tick(5000 * S + kDeadPingMs, true) == Action::RestartWifi);
    }

    // millis() wrap.
    {
        Policy p;
        const uint32_t base = 0xFFFFFFFFu - 30 * S;
        p.onLinkUp(base);
        p.onOk(base + 5 * S, true);
        assert(p.tick(base + 5 * S + kDeadPingMs - 1, true) == Action::None);
        assert(p.tick(base + 5 * S + kDeadPingMs, true) == Action::RestartWifi);
    }

    // Wedged stack: WiFi keeps saying connected after a restart (no
    // disconnect, no new GOT_IP). Restarts are spaced, then a reboot.
    {
        Policy p;
        p.onLinkUp(1 * S);
        p.onOk(10 * S, true);
        assert(p.tick(130 * S, true) == Action::RestartWifi);
        for (uint32_t t = 131; t < 130 + kRestartGapMs / S; t++)
            assert(p.tick(t * S, true) == Action::None);
        assert(p.tick(130 * S + kRestartGapMs, true) == Action::RestartWifi);
        assert(p.tick(130 * S + kRestartGapMs + S, true) == Action::None);
        assert(p.tick(130 * S + kRebootAfterMs, true) == Action::Reboot);
    }

    // Evidence stamped after `now` was read (other core): not dead.
    {
        Policy p;
        p.onLinkUp(1 * S);
        p.onOk(500 * S, true);
        assert(p.tick(500 * S - 1, true) == Action::None);
    }

    // MQTT only (router ignores ping): WiFi restarts, spaced, never a reboot
    // (a long broker outage looks the same).
    {
        Policy p;
        p.onLinkUp(1 * S);
        p.onOk(20 * S, false);
        const uint32_t t0 = 20 * S + kDeadMqttMs;
        assert(p.tick(t0, true) == Action::RestartWifi);
        assert(p.tick(t0 + kRebootAfterMs, true) == Action::None);
        assert(p.tick(t0 + kDeadMqttMs, true) == Action::RestartWifi);
        for (uint32_t k = 2; k < 20; k++)
            assert(p.tick(t0 + k * kDeadMqttMs + S, true) != Action::Reboot);
    }

    printf("test_netdead: all passed\n");
    return 0;
}
