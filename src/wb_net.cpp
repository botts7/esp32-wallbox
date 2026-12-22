#include "wb_net.h"
#include "wb_config.h"
#include "wb_log.h"
#include "wb_diag.h"
#include "wb_version.h"
#include "wb_eth.h"   // W5500 Ethernet (no-op stubs on WiFi builds)

#include <WiFi.h>
#include <ESPmDNS.h>
#include "lwip/api.h"   // netconn_gethostbyname_addrtype (Ethernet DNS)

namespace wb_net {

// Start (or, on Ethernet, rebuild) the mDNS responder + service records.
//
// WiFi: started once, on the first GOT_IP. The IDF mDNS component follows
// the WiFi STA interface itself (it registers its own WIFI/IP event
// handlers, takes the interface down on disconnect, back up and announces
// on GOT_IP, and reads the current IP when it answers), so a reconnect
// needs nothing from us. Tearing it down with MDNS.end() on every reconnect
// raced the mDNS task: a packet being parsed while mdns_free() ran crashed
// in _mdns_remove_scheduled_answer (LoadProhibited, #107).
//
// Ethernet (W5500): our own esp_netif, which the mDNS component does not
// follow, so every new lease still rebinds it (#62).
//
// Safe to call from main task only — uses LWIP API.
static bool _mdnsStarted = false;

static void _setupMdns() {
    MDNS.end();
    bool ok = false;
    for (int i = 0; i < 3 && !ok; i++) {
        ok = MDNS.begin("wallbox-gw");
        if (!ok) delay(500);
    }
    if (!ok) {
        Log.println("[mDNS] failed to start — use IP address directly");
        return;
    }
    _mdnsStarted = true;
    MDNS.addService("http", "tcp", 80);
    MDNS.addServiceTxt("http", "tcp", "device", "wallbox-gateway");
    MDNS.addServiceTxt("http", "tcp", "version", WB_VERSION);
    MDNS.addServiceTxt("http", "tcp", "path", "/");
    MDNS.addService("telnet", "tcp", 23);
    // MDNS.end() above also dropped ArduinoOTA's _arduino._tcp record, so a
    // rebind after ArduinoOTA.begin() (every reconnect, and the first lease on
    // the Ethernet build, #62) would hide the device from espota / IDE OTA.
    // auth=true: main.cpp always sets an OTA password.
    MDNS.enableArduino(3232, true);
    Log.printf("[mDNS] http://wallbox-gw.local (IP: %s)\n",
               localIP().toString().c_str());
}

// ---- Cached state, written by WiFi event task, read by main task ----
//
// All single-word volatile types — atomic on Xtensa LX7. Event handlers
// only touch these; mDNS refresh and the actual WiFi.reconnect() call
// are deferred to tick() on main.
// Join the STRONGEST access point for the SSID, not the first one found. The
// framework default is WIFI_FAST_SCAN, which stops at the first match, so on a
// mesh network a gateway could sit on a far node (-92 dBm instead of -51 dBm
// one metre away, #68). WiFi.reconnect() reuses this config, so it covers
// reconnects too. Costs a full-channel scan (~1-2 s) per connect.
static void _beginSta(const WBConfig& cfg) {
    WiFi.mode(WIFI_STA);
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.begin(cfg.wifiSSID.c_str(), cfg.wifiPass.c_str());
}

static volatile bool     _connected            = false;
static volatile uint32_t _lastConnectedAt      = 0;
static volatile uint32_t _lastDisconnectedAt   = 0;
static volatile bool     _pendingMdnsRefresh   = false;  // GOT_IP fired → tick() rebinds mDNS
static volatile bool     _pendingReportRecon   = false;  // GOT_IP fired → tick() calls wb_diag::reportReconnect(WIFI)
static volatile bool     _pendingReportDiscon  = false;  // STA_DISCONNECTED → tick() calls wb_diag::reportDisconnect(WIFI)

// ---- Backoff state, written + read by main task only ----
//
// _backoffMs walks the 1/2/5/15/60 s ladder. _nextAttemptAtMs is the
// absolute millis() deadline; 0 = no pending explicit reconnect.
// Driver's own auto-reconnect runs continuously in the background —
// we only call WiFi.reconnect() explicitly if the driver has clearly
// given up (≥ 60 s since last GOT_IP).
static uint32_t _backoffMs           = 0;
static uint32_t _nextAttemptAtMs     = 0;
static const uint32_t kDriverGiveUpMs = 60000;

// Escalating WiFi watchdog (#13, peter-mcc): a soft WiFi.reconnect() can't
// recover a wedged WiFi stack. After 3 min continuously down we restart the
// whole WiFi stack, and REPEAT that every 3 min; after 10 min still down we
// reboot (what a manual power-cycle does). Reset on GOT_IP so a healthy link
// stays untouched.
//
// v3.2.2: was a ONE-SHOT stack restart + a 30 min reboot. A short AP blip
// (observed: ~1 min breaker test) could wedge the stack such that the single
// off/on didn't clear it, leaving the gateway dark for the full 30 min. Now the
// strong recovery repeats (a 2nd/3rd off/on often clears what the 1st didn't)
// and the reboot backstop is 10 min — worst case ~10 min offline, not 30.
static const uint32_t kWifiFullRestartMs = 180000;    // 3 min (also the repeat interval)
static const uint32_t kWifiRebootMs      = 600000;    // 10 min
static uint32_t _lastFullRestartMs       = 0;         // 0 = no stack-restart this outage yet

// Walk the backoff ladder: 1s → 2s → 5s → 15s → 60s → stays at 60s.
static uint32_t _nextBackoff(uint32_t cur) {
    if (cur < 1000)  return 1000;
    if (cur < 2000)  return 2000;
    if (cur < 5000)  return 5000;
    if (cur < 15000) return 15000;
    return 60000;
}

// ---- WiFi event handler — runs on driver's event task ----
//
// CRITICAL: only set flags / timestamps. No mDNS, no diag, no
// WiFi.reconnect(). The event-task stack is small and the framework
// reuses it across all events — heavy work here can stack-overflow or
// deadlock the driver. All real work runs in tick() on main.
//
// FORENSIC (task #97): also log STA_DISCONNECTED reason codes so the
// boot trace tells us whether a 20 s blocking begin() gave up because
// the SSID wasn't found, the password was wrong, the handshake timed
// out, or the AP actively dropped us.
static volatile uint8_t _lastDiscReason = 0;

static void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    uint32_t now = millis();
    switch (event) {
        case ARDUINO_EVENT_WIFI_STA_GOT_IP:
        case ARDUINO_EVENT_WIFI_STA_GOT_IP6:
            if (!_connected) {
                _connected           = true;
                _lastConnectedAt     = now;
                _pendingMdnsRefresh  = true;
                _pendingReportRecon  = true;
            }
            break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
            _lastDiscReason = info.wifi_sta_disconnected.reason;
            // fall through
        case ARDUINO_EVENT_WIFI_STA_LOST_IP:
            if (_connected) {
                _connected           = false;
                _lastDisconnectedAt  = now;
                // Only log to diag if we'd been connected long enough
                // for this to be a real outage. Transient disconnects
                // during the framework's initial association would
                // otherwise be reported as a "WiFi reconnect" once
                // GOT_IP eventually arrives.
                if (_lastConnectedAt != 0 &&
                    (uint32_t)(now - _lastConnectedAt) > 5000) {
                    _pendingReportDiscon = true;
                }
            }
            break;
        default:
            break;
    }
}

uint8_t lastDisconnectReason() { return _lastDiscReason; }

bool begin() {
#ifdef WB_ETH_W5500
    // Ethernet build: bring up the W5500 instead of WiFi. lwIP carries every
    // socket over the wired link, so MQTT / web / OTA work unchanged. No SSID
    // needed — DHCP. Link + IP arrive asynchronously (see isConnected()).
    Log.println("[NET] W5500 Ethernet build — starting wired networking (no WiFi)");
    return wb_eth::begin();
#else
    const WBConfig& cfg = configMgr.get();
    if (cfg.wifiSSID.length() == 0) {
        Log.println("[WiFi] begin() early-return: wifiSSID empty");
        return false;
    }

    // Register event handler BEFORE WiFi.begin() so we catch the
    // initial GOT_IP. The framework dispatches events to all
    // registered handlers, so coexisting with any later registrants
    // is safe.
    WiFi.onEvent(onWiFiEvent);

    // FORENSIC (task #97): log SSID + pass length right before the
    // begin call so a boot trace shows exactly what was attempted.
    // Earlier ConfigManager::load() log shows what came out of NVS;
    // this shows what WiFi.begin was actually invoked with.
    Log.printf("[WiFi] Connecting to '%s' (ssid_len=%u, pass_len=%u)",
        cfg.wifiSSID.c_str(),
        (unsigned)cfg.wifiSSID.length(),
        (unsigned)cfg.wifiPass.length());
    _beginSta(cfg);

    // Initial blocking connect — keeps the existing setup() contract.
    // tries × 500 ms = 20 s; matches the legacy connectWiFi() bound.
    int tries = 0;
    while (WiFi.status() != WL_CONNECTED && tries < 40) {
        delay(500);
        Log.print(".");
        tries++;
    }

    if (WiFi.status() == WL_CONNECTED) {
        Log.printf("\n[WiFi] Connected: %s\n",
                   WiFi.localIP().toString().c_str());
        // The event-task handler may or may not have fired before this
        // point depending on framework timing. Mirror state explicitly
        // so tick() sees a consistent picture.
        _connected          = true;
        _lastConnectedAt    = millis();
        _pendingMdnsRefresh = true;
        // Clear any previous-boot failure record now that we're back
        // online — the /setup banner shouldn't claim a failure that
        // we just recovered from.
        configMgr.clearWifiFail();
        return true;
    }

    // FORENSIC (task #97): expose final WiFi.status() AND the latest
    // disconnect-reason code from the WiFi event task. Combined they
    // pinpoint the failure mode:
    //   status=1 / reason=201 NO_AP_FOUND  → SSID typo or 5 GHz-only
    //   status=4 / reason=202 AUTH_FAIL    → password wrong
    //   status=6 / reason=204 HANDSHAKE_TIMEOUT → password right but
    //                                            AP rejected anyway
    //   status=6 / reason=15 4WAY_HANDSHAKE_TIMEOUT → password wrong
    //                                                 (newer ESP-IDF)
    //   status=6 / reason=2 AUTH_EXPIRE  → password wrong, AP dropped
    Log.printf("\n[WiFi] Failed to connect (status=%d reason=%u after %d tries)\n",
        (int)WiFi.status(), (unsigned)_lastDiscReason, tries);
    // Persist for the captive-portal banner on the next AP-mode boot.
    // Default to reason=1 (UNSPECIFIED) when the event never fired —
    // means we never got far enough to even attempt association,
    // typically a 5 GHz-only network or an SSID typo.
    uint8_t r = _lastDiscReason ? _lastDiscReason : 1;
    configMgr.recordWifiFail(r, cfg.wifiSSID);
    return false;
#endif  // WB_ETH_W5500
}

bool isConnected() {
#ifdef WB_ETH_W5500
    return wb_eth::isUp();
#else
    return _connected;
#endif
}

IPAddress localIP() {
#ifdef WB_ETH_W5500
    return IPAddress(wb_eth::localIP());
#else
    return WiFi.localIP();
#endif
}

String macString() {
#ifdef WB_ETH_W5500
    uint8_t mac[6];
    wb_eth::macAddress(mac);
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(buf);
#else
    return WiFi.macAddress();
#endif
}

const char* transport() { return isWired() ? "eth" : "wifi"; }

bool isWired() {
#ifdef WB_ETH_W5500
    return true;
#else
    return false;
#endif
}

bool hostByName(const char* host, IPAddress& out) {
#ifdef WB_ETH_W5500
    // netconn API runs the lookup on the tcpip thread and blocks this task
    // on its own semaphore — no Arduino WiFi event group involved.
    ip_addr_t addr;
    if (netconn_gethostbyname_addrtype(host, &addr, NETCONN_DNS_IPV4) != ERR_OK) {
        return false;
    }
    out = IPAddress(ip4_addr_get_u32(ip_2_ip4(&addr)));
    return out != IPAddress();
#else
    return WiFi.hostByName(host, out) == 1 && out != IPAddress();
#endif
}

#ifndef WB_ETH_W5500
// Full off/on + begin: the strong recovery for a wedged WiFi/lwIP stack.
static void _restartStack() {
    const WBConfig& cfg = configMgr.get();
    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_OFF);
    delay(100);
    _beginSta(cfg);
}
#endif

void tick() {
#ifdef WB_ETH_W5500
    // Ethernet has no WiFi reconnect/backoff work to drive here; the esp_eth
    // driver + DHCP client handle link recovery on their own. Each new lease
    // (first boot and every re-plug) still needs the mDNS rebind, same as the
    // WiFi GOT_IP path below (#62).
    if (wb_eth::takeGotIp()) {
        Log.printf("[NET] http://%s/\n", localIP().toString().c_str());
        _setupMdns();
    }
    return;
#else
    uint32_t now = millis();

    // ---- Drain pending event-driven work ----
    if (_pendingReportDiscon) {
        _pendingReportDiscon = false;
        wb_diag::reportDisconnect(wb_diag::Kind::WIFI);
        Log.println("[WiFi] driver reports disconnected — driver auto-reconnect runs in the background");
    }
    if (_pendingReportRecon) {
        _pendingReportRecon = false;
        wb_diag::reportReconnect(wb_diag::Kind::WIFI);
        // GOT_IP means whatever path got us back — driver auto-reconnect
        // OR our explicit reconnect — succeeded. Reset backoff so the
        // next disconnect starts fresh from 1 s.
        _backoffMs            = 0;
        _nextAttemptAtMs      = 0;
        _lastFullRestartMs    = 0;   // re-arm the escalating watchdog for the next outage
    }
    if (_pendingMdnsRefresh) {
        _pendingMdnsRefresh = false;
        // First GOT_IP of the boot (or a start that failed): start mDNS.
        // After that the mDNS component handles reconnects itself; see
        // _setupMdns() for why we no longer tear it down here (#107).
        if (!_mdnsStarted) _setupMdns();
    }

    // ---- Explicit reconnect gate ----
    //
    // The Arduino-ESP32 driver has its own auto-reconnect — on a
    // STA_DISCONNECTED it keeps trying transparently. We only step
    // in when:
    //   (a) we ARE disconnected right now, AND
    //   (b) the driver has had ≥ 60 s since last GOT_IP (it has
    //       clearly given up), AND
    //   (c) the backoff deadline has elapsed
    if (_connected) return;
    if (_lastConnectedAt == 0) return;  // never connected this boot — let begin()/AP-mode handle it

    // ---- Escalating watchdog (#13): recover a wedged WiFi stack ----
    // A soft WiFi.reconnect() (below) only re-associates; it can't fix a stack
    // that has locked up after long uptime. Escalate by downtime.
    // Measure the outage from the DISCONNECT, not the last GOT_IP: after days
    // of uptime the last GOT_IP is days old, which would reboot on the first
    // blip (#95). Fall back to the GOT_IP time if no disconnect was recorded.
    // The event task can stamp the disconnect AFTER `now` was read at the top
    // of tick(); without the clamp that wraps to ~49 days and reboots at once.
    uint32_t downSince = _lastDisconnectedAt ? _lastDisconnectedAt : _lastConnectedAt;
    int32_t  downSigned = (int32_t)(now - downSince);
    uint32_t downMs = downSigned > 0 ? (uint32_t)downSigned : 0;
    if (downMs >= kWifiRebootMs) {
        Log.println("[WiFi] down >10 min and still no link — rebooting to recover");
        delay(50);
        ESP.restart();
    }
    // Full WiFi-stack restart — the strong recovery for a wedged stack that a
    // plain WiFi.reconnect() can't clear. REPEATS every kWifiFullRestartMs while
    // down (not one-shot): one off/on frequently fails to clear a wedge a second
    // clears, and one-shot used to leave the gateway dark until the reboot even
    // after a brief AP blip. Bounded by the reboot backstop above.
    if (downMs >= kWifiFullRestartMs &&
        (_lastFullRestartMs == 0 ||
         (uint32_t)(now - _lastFullRestartMs) >= kWifiFullRestartMs)) {
        _lastFullRestartMs = now;
        Log.printf("[WiFi] down %us — restarting the WiFi stack (off/on + begin)\n",
                   (unsigned)(downMs / 1000));
        _restartStack();
        _backoffMs       = _nextBackoff(_backoffMs);
        _nextAttemptAtMs = now + _backoffMs;
        return;
    }

    if (downMs < kDriverGiveUpMs) return;
    if (_nextAttemptAtMs != 0 && (int32_t)(now - _nextAttemptAtMs) < 0) return;

    // The driver has given up and our backoff window has elapsed.
    // Fire one explicit reconnect attempt. This CAN still block for
    // several seconds — but at most once per backoff window, not
    // every 30 s as in the pre-refactor checkWiFi().
    Log.printf("[WiFi] driver auto-reconnect appears stuck — calling WiFi.reconnect() (backoff was %u ms)\n",
               (unsigned)_backoffMs);
    WiFi.reconnect();
    _backoffMs       = _nextBackoff(_backoffMs);
    _nextAttemptAtMs = now + _backoffMs;
#endif  // WB_ETH_W5500
}

void restartStack(const char* why) {
#ifdef WB_ETH_W5500
    (void)why;   // wired link — nothing to restart
#else
    Log.printf("[WiFi] restarting the WiFi stack (off/on + begin): %s\n", why ? why : "");
    _restartStack();
#endif
}

uint32_t lastConnectedAtMs()    { return _lastConnectedAt; }
uint32_t lastDisconnectedAtMs() { return _lastDisconnectedAt; }

void forceReconnect() {
#ifdef WB_ETH_W5500
    return;   // wired link — nothing to force
#else
    // Skip the 60 s "driver gave up" gate; still respect backoff.
    if (_nextAttemptAtMs != 0 && (int32_t)(millis() - _nextAttemptAtMs) < 0) {
        Log.println("[WiFi] forceReconnect() throttled by backoff");
        return;
    }
    Log.println("[WiFi] forceReconnect() — explicit caller");
    WiFi.reconnect();
    _backoffMs       = _nextBackoff(_backoffMs);
    _nextAttemptAtMs = millis() + _backoffMs;
#endif
}

}  // namespace wb_net
