#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_coexist.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <esp_ota_ops.h>
#include "wb_config.h"
#include "wb_tz.h"
#include "wb_ble.h"
#include "wb_mqtt.h"
#include "wb_web.h"
#include "wb_ws.h"
#include "wb_log.h"
#include "wb_heapwatch.h"
#include "wb_health.h"
#include "wb_diag.h"
#include "wb_charge_log.h"
#include "wb_net.h"
#include "wb_netprobe.h"
#include "wb_web_async.h"
#include "wb_version.h"
#include "wb_lse.h"
#include "bapi.h"
#include "wb_failsafe.h"
#include <ArduinoJson.h>

// ---- Polling timers ----
// Phase 2 (rc16): periodic BAPI polling moved into the BLE task. Only
// publishGatewayInfo() — pure WiFi/diag data, no BLE — stays here.
static uint32_t lastGatewayPublish = 0;

// ---- WiFi ----
// connectWiFi() and checkWiFi() moved to src/wb_net.cpp in 2.7.0.
// The sync 30 s checkWiFi() poll is replaced by an event-driven
// state machine in wb_net::tick() that only calls WiFi.reconnect()
// when the driver's own auto-reconnect has clearly given up.

// ---- Last-published-seq tracking ----
// Phase 2 (rc16): all periodic BAPI polling now runs on the BLE task
// (see wb_ble.cpp _pollStatus/_pollRealtime/_pollSettings/etc.). The
// main loop's job is to notice when the BLE task has updated a cache
// and publish the new value to MQTT/WS. These counters remember what
// seq we last published so we only publish on advances.
static String lastStatus, lastRealtime;  // kept around for webServer.updateCache contract
static uint32_t _lastSeqStatus = 0, _lastSeqRealtime = 0, _lastSeqMeter = 0;
static uint32_t _lastSeqSettings = 0, _lastSeqNotifications = 0, _lastSeqLse = 0;

static void publishGatewayInfo();  // forward decl — defined below

static void publishCachedStatusIfNew() {
    String resp; uint32_t seq = 0;
    wallboxBLE.copyCachedStatus(resp, seq);
    if (seq != 0 && seq != _lastSeqStatus && !resp.isEmpty()) {
        _lastSeqStatus = seq;
        lastStatus = resp;
        // Web cache + WS must update even with MQTT down — /api/charger (the
        // dashboard AND the HA integration read it) is fed from the web cache.
        // Only the MQTT publishes are gated. (#20: an MQTT-less / unreachable-
        // broker gateway was serving null status to every HTTP consumer.)
        webServer.updateCache(lastStatus, lastRealtime);
        wbws::broadcast("status", resp);
        if (wallboxMQTT.isConnected()) {
            wallboxMQTT.publishStatus(resp);
            wallboxMQTT.publishCarConnected(lastStatus, lastRealtime);
        }
    }
}
static void publishCachedRealtimeIfNew() {
    String resp; uint32_t seq = 0;
    wallboxBLE.copyCachedRealtime(resp, seq);
    if (seq != 0 && seq != _lastSeqRealtime && !resp.isEmpty()) {
        _lastSeqRealtime = seq;
        lastRealtime = resp;
        webServer.updateCache(lastStatus, lastRealtime);   // always (see status drain, #20)
        // Live-push r_sta so the dashboard's lock / OCPP fields update over the
        // WebSocket too — when the WS is open the dashboard skips the /api/charger
        // poll, so without this lock_status only refreshed on a full reload
        // (forum report: web UI lock state not updating).
        wbws::broadcast("realtime", resp);
        if (wallboxMQTT.isConnected()) {
            wallboxMQTT.publishRealtime(resp);
            wallboxMQTT.publishCarConnected(lastStatus, lastRealtime);
        }
    }
}
// Charge-interval capture — fed from the STATUS cache (BAPI r_dat, which
// carries cp/en/gen/usid; the "realtime" cache is r_sta = charger_status only,
// no power). Runs INDEPENDENTLY of MQTT so we never lose real charge windows
// when the broker is disconnected (the publishCached*IfNew drains only run
// inside `if (mqtt.isConnected())`).
static uint32_t _lastChargeLogSeq = 0;
static uint32_t _lastChargeLogLseSeq = 0;

// Boot-time WiFi association can fail transiently (router slow to come up after
// a power blip, AP congestion) and strand the gateway in AP mode until a manual
// power cycle (#182). When a *configured* WiFi fails at boot we fall back to AP
// but also arm a bounded retry-reboot so a transient failure self-heals. The
// attempt counter lives in RTC NOINIT so it survives the reboot; it resets to 0
// once WiFi connects, and after kApFailMaxRetries we stop rebooting and stay in
// AP so a genuinely-broken config doesn't reboot-loop.
static RTC_NOINIT_ATTR uint32_t _apFailRetries;
static RTC_NOINIT_ATTR uint32_t _apFailMagic;
static const uint32_t kApFailMagicVal   = 0xA9F1B007UL;
static const uint32_t kApFailMaxRetries = 3;
static const uint32_t kApFailRetryMs    = 5UL * 60UL * 1000UL;  // retry STA after 5 min in AP
static uint32_t g_apFailRebootAtMs = 0;                         // 0 = retry-reboot not armed
// True while we're in the AP fallback that a *configured* WiFi failure at boot
// produced (distinct from first-boot no-config AP). beginAP() leaves the STA
// iface up (WIFI_AP_STA), so the driver's background auto-reconnect can heal the
// link AFTER setup()'s success path already returned — in that case the loop
// must stay in the AP branch (STA services were never started) until we reboot
// cleanly. Cleared only by that reboot (RAM flag, false again on next boot).
static bool g_bootWifiFailedAP = false;
static void feedChargeLog() {
    // Feed authoritative per-session GREEN energy (r_lse) BEFORE the status
    // sample, so a burst opening on this tick baselines against fresh green.
    // r_dat.gen is the schedule/eco override flag, not green energy.
    String lse; uint32_t lseSeq = 0;
    wallboxBLE.copyCachedLse(lse, lseSeq);
    if (lseSeq != 0 && lseSeq != _lastChargeLogLseSeq && !lse.isEmpty()) {
        _lastChargeLogLseSeq = lseSeq;
        JsonDocument ld;
        if (deserializeJson(ld, lse) == DeserializationError::Ok) {
            JsonVariantConst g = ld["r"]["green_energy"];
            if (!g.isNull()) wb_charge_log::onLseGreen(g.as<double>());
        }
    }
    String st; uint32_t seq = 0;
    wallboxBLE.copyCachedStatus(st, seq);
    if (seq != 0 && seq != _lastChargeLogSeq && !st.isEmpty()) {
        _lastChargeLogSeq = seq;
        wb_charge_log::onRealtime(st);
    }
    // Housekeeping runs every loop (self-throttled) even when the seq is frozen
    // (r_dat feed stalled) — that's exactly when a stuck-open burst must be
    // closed so a mid-charge BLE stall / reboot can't silently drop the charge.
    wb_charge_log::tick((uint32_t)time(nullptr));
}
static void publishCachedMeterIfNew() {
    String resp; uint32_t seq = 0;
    wallboxBLE.copyCachedMeter(resp, seq);
    if (seq != 0 && seq != _lastSeqMeter && !resp.isEmpty()) {
        _lastSeqMeter = seq;
        if (wallboxMQTT.isConnected()) wallboxMQTT.publishResponse("meter", resp);
        wbws::broadcast("meter", resp);   // always (live WS dashboard, #20)
    }
}
static void publishCachedSettingsIfNew() {
    String resp; uint32_t seq = 0;
    wallboxBLE.copyCachedSettings(resp, seq);
    if (seq != 0 && seq != _lastSeqSettings && !resp.isEmpty()) {
        _lastSeqSettings = seq;
        if (wallboxMQTT.isConnected()) wallboxMQTT.publishSettings(resp);
        wbws::broadcast("settings", resp);   // always (live WS dashboard, #20)
    }
}
static void publishCachedNotificationsIfNew() {
    String resp; uint32_t seq = 0;
    wallboxBLE.copyCachedNotifications(resp, seq);
    if (seq != 0 && seq != _lastSeqNotifications && !resp.isEmpty()) {
        _lastSeqNotifications = seq;
        wallboxMQTT.publishResponse("notifications", resp);
    }
}
static void publishCachedLseIfNew() {
    String resp; uint32_t seq = 0;
    wallboxBLE.copyCachedLse(resp, seq);
    // The cached JSON already has user_id stripped at the BLE layer, so
    // this raw publish is PII-safe.
    if (seq != 0 && seq != _lastSeqLse && !resp.isEmpty()) {
        _lastSeqLse = seq;
        wallboxMQTT.publishResponse("r_lse", resp);
        wbws::broadcast("lse", resp);
    }
}

// Globals defined in wb_web.cpp — exposed for MQTT diagnostic publish.
// Keeping them as plain extern (no header) since this is the only other
// translation unit that needs them, and the rc21 reentry tripwire is
// already documented in handleApiCommand.
extern volatile int g_webMaxReentry;
extern volatile uint32_t g_loopLastMs;
extern volatile uint32_t g_loopMaxMs;
int wb_web_tokens_remaining();

static void publishGatewayInfo() {
    if (!wallboxMQTT.isConnected()) return;
    // Pre-reserve so the ~50 += appends below don't churn the heap
    // every 60 s on the main task. Observed size ~700-900 bytes;
    // 1024 covers comfortably with no realloc. Flagged by audit
    // (task #108) — same antipattern as wb_buildInfoPage etc.
    String json;
    json.reserve(1152);  // +reminder fields (#127) on top of the ~900 B base
    json = "{\"rssi\":";
    json += String(wallboxBLE.rssi());
    json += ",\"ble_state\":\"";
    json += wallboxBLE.stateStr();
    json += "\",\"tx\":";
    json += String(wallboxBLE.txCount());
    json += ",\"rx\":";
    json += String(wallboxBLE.rxCount());
    json += ",\"uptime\":";
    json += String(millis() / 1000);
    json += ",\"heap\":";
    json += String(ESP.getFreeHeap());
    // Min-ever heap is the fragmentation watermark. HA can graph this to
    // spot a slow leak before it hits the panic threshold.
    json += ",\"heap_min_ever\":";
    json += String((uint32_t)esp_get_minimum_free_heap_size());
    // Omitted on the Ethernet build (#62) — there's no radio link, and its
    // discovery entity (#56) isn't published there either.
    if (!wb_net::isWired()) {
        json += ",\"wifi_rssi\":";
        json += String(WiFi.RSSI());
    }
    // Die temperature — MUST match the /api/status field so the MQTT
    // "Gateway Temperature" discovery entity (reads value_json.chip_temp) isn't
    // stuck at 0. This gateway payload is a separate builder from
    // wb_buildStatusJson(), so the field has to be added in both. (#162)
    // wb_chipTempJson() emits null on hardware without a real sensor (classic
    // ESP32/WROOM) so HA shows the sensor unavailable, not a fake value.
    json += ",\"chip_temp\":";
    json += wb_chipTempJson();
    json += ",\"ip\":\"" + wb_net::localIP().toString() + "\"";
    // Gateway-side firmware version (gateway, not the BLE module) — so HA
    // can show which build is running and alert on unexpected downgrade.
    json += ",\"fw\":\"" WB_VERSION "\"";
    // rc21 reentry tripwire + token bucket — proof fields surfaced over
    // MQTT so HA can alarm if max_reentry ever rises above 1 (regression)
    // and graph tokens-remaining for rate-limit pressure.
    json += ",\"max_reentry\":";
    json += String((int)g_webMaxReentry);
    json += ",\"tokens\":";
    json += String(wb_web_tokens_remaining());
    // Longest main-loop iteration gap since boot — wedge tripwire.
    // Same shape as max_reentry. Healthy: < ~200 ms. Multi-second
    // values mean the main task was blocked (peter-mcc #4 wedge class).
    json += ",\"loop_max_ms\":";
    json += String((uint32_t)g_loopMaxMs);
    // Boot reason + per-firmware bad-boot count — same data /info badge
    // shows, now visible from HA. Useful for fleet monitoring.
    json += ",\"boot_reason\":\"";
    json += wb_health::currentBootReasonStr();
    json += "\"";
    // BLE pause state — when the user "Released BLE for App", HA users
    // need to know polling has stopped (sensors will stale) and roughly
    // how long until it resumes.
    json += ",\"ble_paused\":";
    json += (wallboxBLE.isPaused() ? "true" : "false");
    json += ",\"ble_pause_remaining_s\":";
    json += String(wallboxBLE.pauseRemainingMs() / 1000);
    json += ",\"chg_grounding\":\"" + wb_jsonEsc(wallboxBLE.chargerGrounding()) + "\"";
    // Charger application firmware (the version Wallbox app shows) +
    // canonical project name from fw_v_ BAPI. Distinct from dev_fw
    // (the BLE radio module's firmware) — peter-mcc #4 flagged the
    // confusion when our HA "BLE Firmware" label was being compared
    // to the Wallbox app's charger-firmware number.
    json += ",\"chg_app_fw\":\"" + wb_jsonEsc(wallboxBLE.chargerAppFirmware()) + "\"";
    json += ",\"chg_project\":\"" + wb_jsonEsc(wallboxBLE.chargerProject()) + "\"";
    {
        int32_t sc = wallboxBLE.chargerSessionCount();
        json += sc >= 0 ? (",\"chg_sessions\":" + String((int)sc))
                        : ",\"chg_sessions\":null";
    }
    json += ",\"chg_power_boost\":" + String((int)wallboxBLE.chargerPowerBoost());
    json += ",\"chg_lock_state\":" + String((int)wallboxBLE.chargerLockState());
    json += ",\"chg_net_ssid\":\"" + wb_jsonEsc(wallboxBLE.chargerNetworkSsid()) + "\"";
    json += ",\"chg_net_ip\":\"" + wb_jsonEsc(wallboxBLE.chargerNetworkIp()) + "\"";
    json += ",\"chg_net_signal\":" + String(wallboxBLE.chargerNetworkSignal());
    json += ",\"dev_mfg\":\"" + wb_jsonEsc(wallboxBLE.deviceManufacturer()) + "\"";
    json += ",\"dev_model\":\"" + wb_jsonEsc(wallboxBLE.deviceModel()) + "\"";
    json += ",\"dev_fw\":\"" + wb_jsonEsc(wallboxBLE.deviceFirmware()) + "\"";
    json += ",\"dev_name\":\"" + wb_jsonEsc(wallboxBLE.deviceName()) + "\"";
    json += ",\"chg_sn\":\"" + wb_jsonEsc(wallboxBLE.chargerSerial()) + "\"";
    json += ",\"chg_mac\":\"" + wb_jsonEsc(wallboxBLE.chargerMac()) + "\"";
    // Charge-reminder engine (#127) — gateway-computed, consumed by the
    // HA next_scheduled_charge + plug_reminder discovery entities.
    {
        uint32_t nsc = wallboxBLE.nextScheduledChargeEpoch();
        json += nsc ? (",\"next_scheduled_charge\":" + String(nsc))
                    : String(",\"next_scheduled_charge\":null");
        json += ",\"plug_reminder\":";
        json += wallboxBLE.plugReminderActive(configMgr.get().reminderLeadMin) ? "true" : "false";
        // Lead window (min) so hosts can recompute the reminder against a
        // timezone-correct next charge (firmware next_scheduled_charge is UTC).
        json += ",\"rem_lead\":" + String((unsigned)configMgr.get().reminderLeadMin);
        // Manual-override (schedules/Eco-Smart paused) — the model-aware signal
        // (r_lse.control_mode) so the MQTT Schedule Paused sensor stops reading
        // r_dat.gen (green energy on the MAX Pro), which false-tripped on solar.
        json += ",\"schedule_paused\":" + String(wallboxBLE.schedulePaused() ? "true" : "false");
    }
    // Charge-interval capture (#141) — gateway-computed; consumed by the HA
    // last_burst_energy + charge_log_count MQTT entities (parity with the
    // same fields on /api/status / the HACS integration).
    json += ",\"charging_now\":";
    json += wb_charge_log::chargingNow() ? "true" : "false";
    json += ",\"last_burst_wh\":" + String((unsigned)wb_charge_log::lastBurstWh());
    json += ",\"charge_log_count\":" + String((unsigned)wb_charge_log::count());
    json += "}";
    wallboxMQTT.publishResponse("gateway", json);
}

// ---- Setup & Loop ----

void setup() {
    Serial.begin(115200);
    delay(500);

    // Smart rollback — don't validate until WiFi connects successfully
    // If firmware is broken and can't connect, bootloader reverts after 3 failed boots

    Log.println("\n============================");
    Log.printf("  Wallbox BLE Gateway %s\n", WB_VERSION);
    Log.println("============================\n");

    wb_tz::begin();  // charger timezone for schedule weekdays (#81)

    // Initialise the WiFi boot-fail retry counter on a cold boot (RTC NOINIT is
    // garbage until tagged); a warm reboot from the retry path preserves it (#182).
    if (_apFailMagic != kApFailMagicVal) {
        _apFailMagic   = kApFailMagicVal;
        _apFailRetries = 0;
    }

    // Log OTA partition info
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running) {
        Log.printf("[OTA] Running from: %s (0x%x)\n", running->label, running->address);
    }

    // Capture esp_reset_reason() — tells us whether the previous run
    // ended cleanly (software / power-on) or violently (panic / WDT /
    // brownout). Persisted to NVS so we can read it later even if the
    // log buffer wraps before the user gets to /logs.
    // Before recordBootReason(): snapshots the previous boot's heap evidence
    // so a crash-class boot entry can carry it.
    wb_heapwatch::begin();
    wb_health::recordBootReason();

    // Bump the boot counter BEFORE anything else might crash. If we've
    // tried to boot this firmware too many times without reaching a
    // healthy state, something's wrong — log a warning. (Forcing a
    // partition swap from here is unsafe at this point in startup; we
    // just surface the issue so the user/installer sees it.)
    uint8_t bootN = wb_health::bootCountBumpAndRead();
    Log.printf("[Health] Boot attempt #%u for this firmware\n", bootN);
    if (bootN >= wb_health::BOOT_FAIL_THRESHOLD) {
        Log.printf("[Health] WARNING: %u failed-to-be-healthy boots in a row — current firmware is suspect\n", bootN);
    }

    // Load config from NVS
    configMgr.begin();

    // Heartbeat failsafe (/config, off by default). The timeout window starts
    // here: a gateway that boots while the controller is down still trips.
    wb_failsafe::begin();

    // Init BLE
    NimBLEDevice::init("WallboxGW");
    NimBLEDevice::setMTU(247);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);  // +9dBm max range
    NimBLEDevice::setSecurityAuth(true, true, true);
    // IO capability — KeyboardOnly handles both eras of both models.
    // Newer Wallbox firmware (MAX 6.11.26+, Plus 6.7.x+) shows a "Bluetooth
    // Passcode" in the phone app; the user copies it into our PIN field
    // and we answer onPassKeyRequest() with it. Older firmware without a
    // passkey: the BLE spec auto-negotiates to Just Works when the
    // peripheral declares NoInputNoOutput, so KeyboardOnly is harmless there.
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_ONLY);
    Log.println("[BLE] TX power: +9 dBm, IO cap: KeyboardOnly");

    // Ethernet build: no SSID needed (DHCP) and WiFi is never started, so skip
    // the first-boot AP gate and the WiFi power-save/coex tuning.
#ifndef WB_ETH_W5500
    // Check if WiFi is configured
    if (!configMgr.hasWiFi()) {
        // First boot — AP mode for setup
        Log.println("[Main] No WiFi configured — starting AP setup mode");
        webServer.beginAP();
        return;  // loop() will only run web server
    }

    // ---- Radio coexistence (WiFi + BLE share 2.4GHz) ----
    esp_wifi_set_ps(WIFI_PS_NONE);              // no WiFi power save — prevents BLE stalls
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);  // fair share between WiFi and BLE
    Log.println("[Radio] Coexistence: BALANCE, WiFi PS: OFF");
#endif  // !WB_ETH_W5500

    // Try connecting to WiFi via the wb_net module. wb_net::begin()
    // does the initial blocking connect (~20 s timeout, same as
    // pre-2.7.0) AND registers the event-driven reconnect machinery.
    if (!wb_net::begin()) {
        // WiFi failed — start AP mode so user can fix settings. Also arm a
        // bounded retry-reboot (#182): a *transient* boot-time association
        // failure (router slow after a power blip, AP congestion) should
        // self-heal instead of stranding the box in AP until a manual power
        // cycle. Give up after kApFailMaxRetries so a genuinely-broken config
        // parks in AP for reconfiguration rather than reboot-looping.
        // NOTE: this reboots before esp_ota_mark_app_valid_cancel_rollback()
        // (only the success path validates). Harmless today — this stock build
        // has CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE off — but if OTA rollback is
        // ever enabled, a transient WiFi outage on the first post-OTA boot could
        // roll the good image back; gate this retry on a non-PENDING_VERIFY boot.
        Log.println("[Main] WiFi failed — starting AP mode for reconfiguration");
        webServer.beginAP();
        g_bootWifiFailedAP = true;   // configured WiFi failed at boot (#182)
        if (_apFailRetries < kApFailMaxRetries) {
            _apFailRetries++;
            g_apFailRebootAtMs = millis() + kApFailRetryMs;
            Log.printf("[Main] Armed WiFi retry-reboot in %u s (attempt %u/%u)\n",
                       (unsigned)(kApFailRetryMs / 1000), (unsigned)_apFailRetries,
                       (unsigned)kApFailMaxRetries);
        } else {
            Log.println("[Main] WiFi retry budget exhausted — staying in AP for reconfiguration");
        }
        return;
    }

    // Network started — clear the boot-fail retry budget (#182) and mark the
    // OTA partition valid (smart rollback) if the link is already usable.
    // On WiFi begin() only returns true after GOT_IP, so this always fires.
    // On the Ethernet build begin() returns once the driver starts, before
    // link/DHCP (#62); validation is left to wb_health::markHealthy(), which
    // loop() calls once the lease is up and uptime > 30 s.
    _apFailRetries = 0;
    if (wb_net::isConnected()) {
        esp_ota_mark_app_valid_cancel_rollback();
        Log.println("[OTA] Firmware validated (network OK)");
    }

    // Kick off SNTP. Used by wb_health::updateBootTimeIfPossible() so
    // boot-history entries get a real wall-clock timestamp once sync
    // lands (typically ~1–3s after WiFi up). Pool.ntp.org is the
    // canonical anycast resolver — no further config needed for UTC.
    configTime(0, 0, "pool.ntp.org");
    wb_charge_log::begin();  // load persisted charge-interval ring

    // mDNS — wb_net handles it now: initial bind happens on the
    // first GOT_IP via wb_net::tick() pending-flag drain, and the
    // same path also rebinds after a reconnect so the responder +
    // service records stay current with the (possibly new) IP.
    // Drive one tick here so the initial bind fires before
    // webServer.beginSTA / OTA — both expect mDNS to be up.
    wb_net::tick();

    // Network started — start services
    webServer.beginSTA();
    wallboxMQTT.begin();
    wbws::begin();
    // 3.0 task #78 — async webserver coexistence layer. Compiles
    // to a no-op when WB_ASYNC_WEB is 0 (default). When 1, starts
    // an AsyncWebServer on port 8081 alongside the sync server on
    // port 80 so individual routes can be migrated and verified
    // one batch at a time without disrupting the live UI.
    wb_web_async::begin();
    Log.begin();

    // OTA updates — hostname identifies this device on the network
    ArduinoOTA.setHostname("wallbox-gw");
    // Use web auth password if set, otherwise generate per-device from MAC
    const WBConfig& cfg = configMgr.get();
    String otaPass;
    if (cfg.authPass.length() > 0) {
        otaPass = cfg.authPass;
    } else {
        uint8_t mac[6]; WiFi.macAddress(mac);
        char buf[13];
        snprintf(buf, sizeof(buf), "%02x%02x%02x%02x%02x%02x", mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
        otaPass = "wb-" + String(buf).substring(6);  // device-unique default
    }
    ArduinoOTA.setPassword(otaPass.c_str());
    // Never print the password itself: people paste boot logs into issues (#68).
    if (cfg.authPass.length() > 0)
        Log.println("[OTA] Password: same as the web login password (masked)");
    else
        Log.println("[OTA] Password: wb- followed by the last 6 hex digits of the WiFi MAC (masked)");
    ArduinoOTA.onStart([]() {
        Log.println("[OTA] Update starting...");
    });
    ArduinoOTA.onEnd([]() {
        Log.println("[OTA] Update complete!");
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        Log.printf("[OTA] %u%%\r", (progress * 100) / total);
    });
    ArduinoOTA.onError([](ota_error_t error) {
        Log.printf("[OTA] Error: %u\n", error);
    });
    ArduinoOTA.begin();
    Log.println("[OTA] Ready");

    if (configMgr.hasBLE()) {
        const WBConfig& cfg = configMgr.get();
        wallboxBLE.begin(cfg.bleAddr.c_str());

        // No BLE yield callback — deliberately. It used to pump
        // ArduinoOTA.handle() + wallboxMQTT.loop() during BLE response-waits,
        // from a time when sendCommand() ran on the web/main task. It now runs
        // on the dedicated wb_ble task (xTaskCreatePinnedToCore), so driving
        // MQTT/OTA from here fired them CONCURRENTLY with the main loop's own
        // ArduinoOTA.handle() (below) and wallboxMQTT.loop() (below). PubSubClient
        // / WiFiClient / lwip are NOT thread-safe: the concurrent MQTT read
        // corrupted an lwip pbuf and asserted in pbuf_free — a #168 crash in the
        // wb_ble task, confirmed by coredump (bt: WallboxMQTT::loop → PubSubClient
        // → WiFiClient::read → lwip_recv_tcp → pbuf_free assert).
        //
        // The original keepalive-starvation reason is moot now: BLE waits run on
        // their own task and no longer block the main loop, so the main loop
        // services MQTT (60 s keepalive) and OTA continuously on its own. Hence
        // no yield callback at all — the BLE wait just delay(1)-yields to the
        // scheduler, which is enough.
        if (cfg.bleService.length() > 0 && cfg.bleChar.length() > 0) {
            // Dual-char mode if bleTxChar is set (e.g. Pulsar Plus); otherwise single-char (MAX default)
            wallboxBLE.setUUIDs(cfg.bleService.c_str(), cfg.bleChar.c_str(),
                                cfg.bleTxChar.c_str());
        }
        wallboxBLE.setChargerModel(cfg.chargerModel.c_str());
        wallboxBLE.setMainsVoltage(cfg.mainsVoltage);
        wallboxBLE.setStatusPollMs(cfg.statusPollMs);
        wallboxBLE.setRealtimePollMs(cfg.realtimePollMs);
        if (cfg.blePin.length() > 0) {
            wallboxBLE.setPin(cfg.blePin.c_str());
        }
    } else {
        Log.println("[Main] No BLE address configured — set via web UI or MQTT");
    }

    Log.println("[Main] Setup complete\n");
}

void loop() {
    // Loop-iteration gap tracker — see g_loopMaxMs in wb_web.cpp.
    // First iteration's gap is meaningless (no prior timestamp), so
    // skip it via the !=0 check. Unsigned arithmetic handles millis()
    // wraparound at ~49 d correctly.
    //
    // Three things are excluded from the metric, in order:
    //
    // 1. The first 60 s of uptime — boot-phase MQTT discovery floods
    //    out ~30 sync publishes that block the main task for 3-5 s,
    //    which isn't the kind of *runtime* wedge this tripwire was
    //    built to detect (peter-mcc #4).
    // 2. A 30 s grace window after any tracked BLE or MQTT reconnect
    //    (wb_diag::loopMaxGateActive). Sync PubSubClient::connect()
    //    can block for ~15 s per attempt; a transient broker hiccup
    //    easily produces a 30-40 s gap that would otherwise saturate
    //    the metric. Surfaced by peter-mcc in 2.4.2 follow-up — his
    //    gateway showed 40 082 ms while two MQTT disconnects sat
    //    quietly in the reconnect counters.
    // 3. (Implicit) the first iteration with no prior timestamp.
    //
    // After all three filters, any gap that lands in the metric is a
    // genuine unprovoked wedge worth investigating.
    {
        uint32_t now = millis();
        // BOTH endpoints of the gap must be past the 60 s boot phase.
        // Earlier we only checked `now > 60000`, which meant a gap that
        // STRADDLED the boundary (boot-phase work still running at
        // 60 s + 1 ms) recorded the entire 4-5 s boot block as the
        // first steady-state measurement. peter-mcc 2.5.0 saw a
        // loop_max_ms=4156 right after boot from this bug.
        // Also gate on the post-reconnect grace window.
        if (g_loopLastMs > 60000 && !wb_diag::loopMaxGateActive(now)) {
            uint32_t gap = now - g_loopLastMs;
            if (gap > g_loopMaxMs) g_loopMaxMs = gap;
            // Smart tripwire (task #74): record significant gaps in
            // a ring so users see "is this one-off or recurring."
            // No-ops below the threshold; caller doesn't need a check.
            wb_diag::recordLoopEvent(gap);
        }
        g_loopLastMs = now;
    }

    // Crash-trace breadcrumb: bump the loop counter every iteration.
    // On a panic, the counter that survives in RTC NOINIT memory tells
    // us roughly when in the boot we crashed (high count = late, low
    // count = early). Negligible cost — single non-atomic increment.
    wb_health::bumpBreadcrumbLoop();
    wb_heapwatch::tick();

    // Always run web server + OTA + telnet
    ArduinoOTA.handle();
    webServer.loop();
    Log.loop();

    // Heartbeat failsafe — before the AP/no-WiFi early return below, so a
    // gateway that loses WiFi (and with it the controller) still acts over BLE.
    wb_failsafe::loop();

    // If in AP-only mode (no WiFi configured), just serve the portal.
    // Use wb_net's cached state here — cheaper than WiFi.status() and
    // tracks the GOT_IP/STA_DISCONNECTED events from the driver.
    // Stay in the AP-serving branch while a boot-time WiFi failure has us in AP
    // fallback (g_bootWifiFailedAP), even if the STA link heals — services below
    // (MQTT/WS/STA server) were never started in that boot, so we must not fall
    // through to them. A runtime STA drop (services WERE started) is handled by
    // wb_net's own watchdog and never sets g_bootWifiFailedAP, so it's excluded.
#ifdef WB_ETH_W5500
    // Ethernet build has no SSID to configure — gate only on link + DHCP lease.
    const bool netConfigured = true;
#else
    const bool netConfigured = configMgr.hasWiFi();
#endif
    // Drive the WiFi event-driven state machine: drains any pending
    // GOT_IP / STA_DISCONNECTED events, runs mDNS refresh, and runs the
    // escalating watchdog (reconnect, stack restart, reboot). MUST run before
    // the disconnected gate below: that gate returns early while the link is
    // down, which used to skip the watchdog entirely, so a runtime drop the
    // driver never recovered from left the gateway dark until a power cycle
    // (#95). Safe while never-connected (tick returns early). ~10 us idle.
    wb_net::tick();
    // Connected-but-dead watchdog (#102): WiFi says connected, nothing gets
    // through. Pings the router, restarts the WiFi stack, then reboots.
    wb_netprobe::tick();

    if (!netConfigured || !wb_net::isConnected() || g_bootWifiFailedAP) {
        // Boot-fail AP fallback (#182). Two exits, both bounded by the retry
        // budget so nothing loops forever:
        if (g_bootWifiFailedAP && _apFailRetries < kApFailMaxRetries) {
            if (wb_net::isConnected()) {
                // WiFi healed asynchronously (driver auto-reconnect on the
                // still-up STA iface). Reboot so setup() runs the full STA init
                // path cleanly instead of limping in half-initialised AP state.
                Log.println("[Main] WiFi healed in AP fallback — rebooting for clean STA init (#182)");
                delay(50);
                ESP.restart();
            }
            if (g_apFailRebootAtMs != 0) {
                // Still down: reboot after the grace to retry a fresh STA
                // connect, but defer while a client is on the AP (reconfiguring).
                if (WiFi.softAPgetStationNum() > 0) {
                    g_apFailRebootAtMs = millis() + kApFailRetryMs;
                } else if ((int32_t)(millis() - g_apFailRebootAtMs) >= 0) {
                    Log.println("[Main] AP fallback grace elapsed with no client — rebooting to retry WiFi (#182)");
                    delay(50);
                    ESP.restart();
                }
            }
        }
        // Budget exhausted (or first-boot no-config AP): just serve the portal.
        delay(10);
        return;
    }

    // Run MQTT loop
    wallboxMQTT.loop();
    // Tell the BLE task whether to queue responses for MQTT publish. When MQTT is
    // disabled / no broker (HACS-integration-only), this stays false so the BLE
    // task never fills the pending-pub ring with drops on every poll (#25).
    wallboxBLE.setMqttPubEnabled(wallboxMQTT.isConnected());

    // Run WS loop (handle client connects/disconnects + frames)
    wbws::loop();

    // Mark healthy once the network is connected AND we've been up > 30s.
    // Healthy = clears the boot counter and tells ESP OTA layer the
    // partition is good (no rollback on next boot). Only fires once.
    if (!wb_health::isHealthy() && wb_net::isConnected() && millis() > 30000) {
        wb_health::markHealthy();
    }

    // Patch the current boot record's wall-clock timestamp once NTP
    // has actually synced. Slow cadence — once a minute is plenty,
    // since updateBootTimeIfPossible() is a no-op after the first
    // successful patch.
    static uint32_t lastBootTimePatch = 0;
    if (millis() - lastBootTimePatch >= 60000) {
        lastBootTimePatch = millis();
        wb_health::updateBootTimeIfPossible();
    }

    // Broadcast BLE health every 5s to any connected WS clients
    static uint32_t lastHealth = 0;
    if (millis() - lastHealth >= 5000 && wbws::clientCount() > 0) {
        lastHealth = millis();
        wbws::broadcastBleHealth(wallboxBLE.stateStr(), wallboxBLE.rssi(),
                                 wallboxBLE.lastActivityAge() / 1000);
    }

    // BLE state machine runs on its own FreeRTOS task (wb_ble.cpp _taskFn,
    // spawned by wallboxBLE.begin()). Main loop no longer drives it — so
    // BLE scans and connects can't freeze the web UI / MQTT / WS handling.
    // We still pause the task during OTA via wallboxBLE.pause() which the
    // OTA upload handler already calls at FILE_START.

    // Track BLE state for availability + immediate poll on reconnect
    static bool wasConnected = false;
    static uint32_t bleDisconnectedAt = 0;
    bool nowConnected = wallboxBLE.isConnected();

    if (nowConnected && !wasConnected) {
        // Just reconnected — the BLE task's own poll timers will fire
        // on their natural cadence; no main-side poll-timer reset needed
        // in rc16 since main no longer drives the polls.
        bleDisconnectedAt = 0;
        wallboxMQTT.publishAvailability(true);
        wb_diag::reportReconnect(wb_diag::Kind::BLE);
    } else if (!nowConnected && wasConnected) {
        // Just disconnected — start grace timer
        bleDisconnectedAt = millis();
        wb_diag::reportDisconnect(wb_diag::Kind::BLE);
    }
    wasConnected = nowConnected;

    // Availability: online when BLE connected, offline after 60s disconnected
    static uint32_t lastAvailPublish = 0;
    if (wallboxMQTT.isConnected() && millis() - lastAvailPublish >= 30000) {
        lastAvailPublish = millis();
        bool avail = nowConnected || (bleDisconnectedAt > 0 && millis() - bleDisconnectedAt < 60000);
        wallboxMQTT.publishAvailability(avail);
    }

    // Charge-interval capture — ungated (must run even with MQTT down).
    feedChargeLog();

    // Bridge the BLE caches -> web cache + WebSocket ALWAYS (never gated on
    // MQTT) so /api/charger (the dashboard AND the HA integration read it) and
    // the live WS keep working when MQTT is disconnected or unused. Each drain
    // gates only its own MQTT publish internally. (#20 — an MQTT-less /
    // unreachable-broker gateway was serving null status to every HTTP consumer.)
    publishCachedStatusIfNew();
    publishCachedRealtimeIfNew();
    publishCachedMeterIfNew();
    publishCachedSettingsIfNew();

    // Phase 2 (rc16): periodic BAPI polling runs on the BLE FreeRTOS task
    // (see wb_ble.cpp _pollStatus/_pollRealtime/_pollSettings/_pollNotifications).
    // Main loop's job is to publish to MQTT/WS when the BLE task has fresh
    // data. Each check is a mutex-protected copy-out + seq compare; ~5 µs
    // each when the cache hasn't advanced. Never blocks on BLE.
    if (wallboxMQTT.isConnected()) {
        // Re-publish HA discovery when BLE init finishes reading fw_v_,
        // so the HA Device page's sw_version flips from the WB_VERSION
        // fallback to the real charger app firmware. One-shot — the
        // flag is cleared immediately so we don't republish every loop.
        // peter-mcc 2.4.1 follow-up.
        if (wallboxBLE.discoveryStale()) {
            wallboxBLE.clearDiscoveryStale();
            wallboxMQTT.sendDiscovery();
        }
        // Drain at most one MQTT discovery entity per loop iteration.
        // sendDiscovery() above arms the state machine; tickDiscovery()
        // publishes one entity per call until the burst is done. This
        // bounds the per-loop cost to ONE publish during a wedged-broker
        // event instead of compounding ~60 timeouts in series (peter-mcc
        // 2.5.1 observed 80,000 ms loop_max_ms overnight from a single
        // sendDiscovery against an MQTT broker that briefly stalled).
        wallboxMQTT.tickDiscovery();
        // 2.7.0 step 5: drain any pending MQTT-publish responses that
        // the BLE task queued. We can publish from here because the
        // main task owns PubSubClient. Drain to empty per iteration —
        // the ring caps at kPendingPubSize entries, and on a stalled
        // broker the first stalled write closes the socket
        // (WbMqttNetClient), so the rest fail at once.
        {
            String pubMet, pubJson;
            while (wallboxBLE.drainPendingResponsePub(pubMet, pubJson)) {
                // A passthrough r_lse lands on the same response/r_lse topic
                // as the cleaned cache: give it the same clean-up (strip
                // user_id, add the solar/grid split), or the topic alternates
                // between the two and leaks the account id (#10).
                if (pubMet == "r_lse" && !wb_lse::cleanJson(pubJson)) continue;
                wallboxMQTT.publishResponse(pubMet.c_str(), pubJson);
            }
        }
        // Status/realtime/meter/settings drains moved out of this MQTT gate
        // (above) so the web cache + WS update regardless of MQTT (#20).
        publishCachedNotificationsIfNew();
        publishCachedLseIfNew();

        uint32_t now = millis();
        if (now - lastGatewayPublish >= 60000) {
            lastGatewayPublish = now;
            publishGatewayInfo();
        }
    }

    delay(10);
}
