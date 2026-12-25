#include "wb_ble.h"
#include "wb_failsafe.h"
#include "wb_log.h"
#include "wb_config.h"
#include "wb_lse.h"
#include "wb_health.h"
#include "wb_zentri_normalize.h"
#include "wb_time_sync.h"
#include "wb_poll_guard.h"
#include "wb_copper_normalize.h"
#include "wb_ble_err.h"   // bleErrName() — decode NimBLE codes to names (#161)
#include "wb_start_stop.h"  // quick redundant start/stop check
#include "wb_stop_guard.h"  // never send a stop to a non-charging session
#include "wb_bapi_caps.h"  // skip periodic reads this charger doesn't support
#include "wb_ceiling.h"    // the current ceiling, kept across reboots
#include "wb_lock_verify.h" // check w_lck took; unlock fallback via auto-lock (#47)
#include "wb_lock_hold.h"   // a lock held with auto-lock on (#47)
#include "wb_tz.h"         // charger-local weekday for schedules (#81)
#include <ArduinoJson.h>
#include <esp_coexist.h>
#include <utility>  // std::move
#include <time.h>   // time()/gmtime_r — charge-reminder engine (#127)

WallboxBLE wallboxBLE;
WallboxBLE* WallboxBLE::_instance = nullptr;

static const char* DEF_SVC = "2456e1b9-26e2-8f83-e744-f34f01e9d701";
static const char* DEF_CHR = "2456e1b9-26e2-8f83-e744-f34f01e9d703";

// Known service UUIDs for the two BLE protocol families. Used by the
// auto-detect path below to recover gracefully when the user's
// configured charger model doesn't match what the charger actually
// speaks — typical case: Pulsar MAX on firmware ≥ 6.11.26, which
// Wallbox migrated to the dual-char protocol that previously only
// shipped on Plus / Copper / Quasar. mvanlijden issue #11.
static const char* MAX_SVC_UUID  = "2456e1b9-26e2-8f83-e744-f34f01e9d701";
static const char* MAX_CHR_UUID  = "2456e1b9-26e2-8f83-e744-f34f01e9d703";
static const char* PLUS_SVC_UUID = "331a36f5-2459-45ea-9d95-6142f0c4b307";
static const char* PLUS_CHR_UUID = "a9da6040-0823-4995-94ec-9ce41ca28833";
static const char* PLUS_TXC_UUID = "a73e9a10-628f-4494-a099-12efaf72258f";
// Zentri TruConnect (AMS002) radio: original Pulsar AND some Pulsar Plus
// units (#68, #74). Commands go to the RX char, replies arrive on the TX char.
static const char* ZENTRI_SVC_UUID = "175f8f23-a570-49bd-9627-815a6a27de2a";
static const char* ZENTRI_CHR_UUID = "1cce1ea8-bd34-4813-a00a-c76e028fadcb";
static const char* ZENTRI_TXC_UUID = "cacc07ff-ffff-4c48-8fae-a9ef71b75e26";

// bleErrName() moved to wb_ble_err.h (#161) — now also decodes HCI disconnect
// reasons and GATT reply codes, not just host errors.

class WBClientCallbacks : public NimBLEClientCallbacks {
    uint32_t onPassKeyRequest() override {
        uint32_t pk = wallboxBLE.blePasskey();
        if (pk == 0) {
            // Charger asked for a passkey but none is configured — pairing
            // will fail and any encrypted-link-gated write (e.g. the BGX
            // stream-mode switch on FW 6.11.26+) will be rejected, leaving
            // every BAPI command silently timing out. Point the user at the
            // fix rather than the generic message. (mvanlijden #11)
            Log.println("[BLE] SMP passkey requested but none configured — "
                        "set the Bluetooth Passcode in /config -> Charger BLE "
                        "(it's the 6-digit code shown in the Wallbox app).");
        } else {
            Log.println("[BLE] SMP passkey request — sending configured PIN");
        }
        return pk;
    }
    bool onConfirmPIN(uint32_t pin) override {
        Log.println("[BLE] SMP PIN confirmed");
        return true;
    }
    void onAuthenticationComplete(ble_gap_conn_desc* desc) override {
        Log.printf("[BLE] SMP auth complete: encrypted=%d bonded=%d\n",
            desc->sec_state.encrypted, desc->sec_state.bonded);
    }
    // NimBLE 1.4.x's single-arg onDisconnect doesn't receive the HCI reason
    // (the library discards event->disconnect.reason and never stores it in
    // m_lastErr), so getLastError() here is the last GATT error — often the rc
    // of the write that preceded the drop. Logged as context.
    void onDisconnect(NimBLEClient* pClient) override {
        int de = pClient->getLastError();
        Log.printf("[BLE] Disconnected — last GATT err=%d %s\n", de, bleErrName(de));
    }
};
static WBClientCallbacks _secCallbacks;

void WallboxBLE::begin(const char* addr) {
    _instance = this;
    _addr = addr;
    // The charger's current ceiling from the last session, so current
    // commands and the pages don't fall back to 32 A until the first poll.
    _maxAvailCurrent = wb_ceiling::load();
    _pin = "";
    _svcUUID = DEF_SVC;
    _chrUUID = DEF_CHR;
    _state = State::DISCONNECTED;
    Log.printf("[BLE] Target: %s\n", addr);

    // Phase 1 refactor: spin up a dedicated FreeRTOS task that owns the
    // BLE state machine. The Arduino main loop no longer calls loop()
    // directly — so BLE scans / connects / waits never freeze the web UI.
    // The mutex serialises _sendCommandDirect() callers (notably: the BLE task's
    // own keepalive, and the main task's poll cycles).
    if (!_cmdMutex) _cmdMutex = xSemaphoreCreateMutex();
    if (!_parserMutex) _parserMutex = xSemaphoreCreateMutex();
    if (!_cacheMutex) _cacheMutex = xSemaphoreCreateMutex();
    // 2.7.0 step 1: BLE request queue infrastructure. Allocated here
    // alongside the existing mutexes; no callers yet — this is the
    // null-op scaffolding step. See docs/plans/2.7.0-api-command-async.md.
    if (!_reqQueue) _reqQueue = xQueueCreate(kBleReqQueueDepth, sizeof(BleReq));
    if (!_responseMapMutex) _responseMapMutex = xSemaphoreCreateMutex();
    if (!_pendingPubMutex)  _pendingPubMutex  = xSemaphoreCreateMutex();
    if (!_taskHandle) {
        xTaskCreatePinnedToCore(
            _taskFn, "wb_ble",
            8192,           // stack size
            this,
            1,              // priority — lower than NimBLE host (which is 5)
            &_taskHandle,
            1               // Core 1 (same as Arduino loop — Core 0 is NimBLE's)
        );
        Log.println("[BLE] State-machine task started on core 1");
    }
}

void WallboxBLE::_taskFn(void* arg) {
    WallboxBLE* self = (WallboxBLE*)arg;
    for (;;) {
        self->loop();
        vTaskDelay(pdMS_TO_TICKS(20));  // ~50 Hz tick — plenty for our pace
    }
}

void WallboxBLE::pause(uint32_t ms) {
    // CRITICAL: caller may be on the web/main task (e.g. OTA upload start);
    // _disconnect() tears down NimBLE objects that the BLE task on Core 1
    // owns and may be reading mid-frame. Calling it from here is a
    // use-after-free race that reliably panics the gateway under OTA
    // upload load (root cause of peter-mcc's "OTA still reboots" report
    // and reproduced locally on rc20 via curl multipart upload).
    //
    // Fix: only set the pause flag here. The BLE task's loop() observes
    // it on its next iteration and disconnects cleanly from its own
    // task context. Callers that need the BLE to be idle before
    // proceeding can poll isPaused()/stateStr() — though for OTA the
    // ~100ms it takes the BLE task to notice is well within the upload
    // window.
    _pausedUntil = millis() + ms;
    Log.printf("[BLE] pause requested for %u ms (BLE task will disconnect on next tick)\n", ms);
}

void WallboxBLE::loop() {
    if (isPaused()) {
        // Tear down BLE from THIS task's context (not the caller's) so we
        // never race a sendCommand / notification callback. Idempotent —
        // if we're already disconnected, _disconnect() is a no-op.
        if (_state == State::CONNECTED) {
            Log.println("[BLE] pause active — disconnecting from BLE task");
            _disconnect();
            _state = State::DISCONNECTED;
        }
        return;  // skip all further BLE activity during user-requested pause
    }
    switch (_state) {
    case State::DISCONNECTED:
    case State::ERROR:
        if (millis() - _lastConnectAttempt >= _connectBackoff) {
            _connect();
        }
        break;

    case State::CONNECTED:
        // Check connection is still alive
        if (!_client || !_client->isConnected()) {
            Log.println("[BLE] Connection lost");
            _state = State::DISCONNECTED;
            _chr = nullptr;
            break;
        }

        // Sample link RSSI on a fixed cadence and smooth with an EMA.
        // Single source of truth — every consumer reads the same value.
        if (millis() - _rssiLastSample >= RSSI_SAMPLE_MS) {
            _rssiLastSample = millis();
            int raw = _client->getRssi();
            if (raw > -110 && raw < 0) {
                if (_rssiSmoothed == -127) {
                    _rssiSmoothed = raw;
                } else {
                    // α≈0.15 — slow enough to absorb the wild per-packet
                    // swings NimBLE returns, fast enough to track real movement.
                    _rssiSmoothed = (3 * raw + 17 * _rssiSmoothed) / 20;
                }
            }
        }

        // Keepalive if idle (no commands sent recently)
        // Plus doesn't implement `ping` — use r_dat (status) which is universal.
        // Zentri/original Pulsar also lacks `ping`; it's detected only at runtime
        // (_isZentri), which does NOT feed isPlus(), so gate on it explicitly or a
        // Zentri keepalives with `ping` and reconnect-loops every PING_INTERVAL_MS.
        if (millis() - _lastActivityTime >= PING_INTERVAL_MS) {
            const char* keepalive = (isPlus() || _isZentri) ? bapi::MET_GET_STATUS
                                                            : bapi::MET_PING;
            String resp = _sendCommandDirect(keepalive, "null", 2000);
            if (resp.isEmpty()) {
                Log.printf("[BLE] Keepalive %s timeout — reconnecting\n", keepalive);
                _disconnect();
                break;
            }
        }

        // Periodic charger clock sync. The charger has no NTP of its
        // own; if its WiFi is down it drifts. Push wall-clock from the
        // gateway's SNTP every hour (and once on first keepalive after
        // auth). Wtime accepts a 14-char ASCII string:
        //   ss mm hh dd ww MM yy   (ww: weekday Sun=0..Sat=6, yy=year%100)
        // Skips if NTP hasn't synced the gateway yet (year would be 1970).
        if (wb_time_sync::due(millis(), _lastTimeSyncMs, _lastTimeSyncAnyMs,
                              _timeSyncMisses)) {
            time_t now = time(nullptr);
            struct tm tmu;
            gmtime_r(&now, &tmu);
            if (tmu.tm_year >= 120) {  // 2020+; skip pre-NTP boot window
                char buf[16];
                // tm_wday: Sun=0..Sat=6 — matches charger format directly
                snprintf(buf, sizeof(buf),
                         "\"%02d%02d%02d%02d%02d%02d%02d\"",
                         tmu.tm_sec, tmu.tm_min, tmu.tm_hour,
                         tmu.tm_mday, tmu.tm_wday,
                         tmu.tm_mon + 1, tmu.tm_year % 100);
                // Mark BEFORE the call so a slow / empty response
                // doesn't make us spam-retry every loop. Wtime returns
                // {r:null} on success which the response parser may
                // collapse to an empty string.
                _lastTimeSyncMs = millis();
                _lastTimeSyncAnyMs = _lastTimeSyncMs ? _lastTimeSyncMs : 1;
                _sendCommandDirect("Wtime", buf, 4000);   // success may be {"r":null}
                _timeSyncMisses = wb_time_sync::afterTry(_timeSyncMisses, _lastDirectReplied);
                if (_timeSyncMisses == wb_time_sync::kMissesBeforeBackoff)
                    Log.printf("[BLE] Wtime unanswered %u times in a row, syncing once a day\n",
                               (unsigned)_timeSyncMisses);
                Log.printf("[BLE] Wtime sync %02d:%02d:%02d %02d-%02d-%02d UTC (%s)\n",
                           tmu.tm_hour, tmu.tm_min, tmu.tm_sec,
                           tmu.tm_year + 1900, tmu.tm_mon + 1, tmu.tm_mday,
                           _lastDirectReplied ? "ack" : "no-reply");
            }
        }

        // Process pending command
        if (_hasPending) {
            _hasPending = false;
            String framed = bapi::frame(_pendingCmd);
            if (_chr) {
                _parser.reset();
                _responseReady = false;
                _chr->writeValue((const uint8_t*)framed.c_str(), framed.length(), false);
                _txCount++;
                _lastActivityTime = millis();
            }
        }

        // ---- Phase 3 (2.7.0 steps 2+3): drain async request queue ----
        // Each enqueued BleReq is dispatched through sendCommand here
        // (safe — the BLE task already calls sendCommand for its own
        // keepalive, so re-entering doesn't deadlock _cmdMutex). At
        // most ONE request per loop iteration so periodic polling
        // doesn't get starved. Step 3: response stored in RAM map
        // keyed by req.reqId for tryFetchResponse() to pick up.
        // xTaskNotify wake-waiter path lands in step 4; MQTT-publish
        // back-channel in step 5.
        if (_reqQueue) {
            BleReq req;
            if (xQueueReceive(_reqQueue, &req, 0) == pdTRUE) {
                // Step 9d: honour per-request BAPI timeout if set.
                // Web handler passes ?wait through so the BAPI roundtrip
                // matches the HTTP wait — otherwise slow methods like
                // gupdc (10 s cloud check) gave up at the 5 s default
                // and the waiter saw a 202 even though the user asked
                // to wait 12 s. 0 = use the function's own default.
                // 5s default. Tried 15s to capture slow s_sch responses
                // but it caused panics — holding the BLE _cmdMutex for
                // 15s starved enough other paths to trigger a watchdog
                // panic. If a method genuinely needs a longer wait it
                // can override via bapiTimeoutMs from the caller.
                uint32_t to = req.bapiTimeoutMs ? req.bapiTimeoutMs : 5000;
                String resp;
                const wb_stop_guard::Kind kind = wb_stop_guard::kindOf(req.met, req.par);
                if (kind != wb_stop_guard::Kind::None) {
                    // Every w_cha is checked against a FRESH r_dat (the cache can
                    // be 10 s old): on a MAX both start and stop toggle an existing
                    // session (see wb_stop_guard.h).
                    const uint32_t last = (kind == wb_stop_guard::Kind::Stop) ? _lastStopSentMs
                                                                              : _lastStartSentMs;
                    const uint32_t win  = (kind == wb_stop_guard::Kind::Stop) ? wb_stop_guard::kRecentMs
                                                                              : wb_stop_guard::kRecentStartMs;
                    const bool recent = last != 0 && (millis() - last) < win;
                    // Original Pulsar (Zentri radio, no fw_v_ project): its st
                    // enum differs, so only the time windows apply there.
                    const bool legacy = isLegacyPulsar();
                    String fresh;
                    // A current read, never a kept late r_dat: one from before an
                    // app or schedule pause would make a paused session look
                    // started, and w_cha would toggle it back on (#109).
                    if (!recent && !legacy) fresh = _readStatusFresh(3000);
                    // Pause-aware start (#105): right after a pause-clearing
                    // s_cmode, give the charger time to act on it. If it resumes
                    // on its own (MAX, Eco-Smart off) the guard then sees a started
                    // session and skips the w_cha 1 that would toggle it back to
                    // paused; if Eco-Smart re-queues it, w_cha 1 still goes out.
                    if (kind == wb_stop_guard::Kind::Start && !recent && !legacy
                            && _lastCmodeSentMs != 0
                            && (millis() - _lastCmodeSentMs) < wb_stop_guard::kCmodeSettleMs) {
                        while (wb_stop_guard::stillPaused(fresh)
                                && (millis() - _lastCmodeSentMs) < wb_stop_guard::kCmodeSettleMs) {
                            if (_lag.active()) {
                                // Lag mode (#109): each current read costs K+1
                                // requests, so don't poll every second. Wait out
                                // the settle time once, then read again.
                                const uint32_t gone = millis() - _lastCmodeSentMs;
                                if (gone < wb_stop_guard::kCmodeSettleMs)
                                    vTaskDelay(pdMS_TO_TICKS(wb_stop_guard::kCmodeSettleMs - gone));
                                fresh = _readStatusFresh(3000);
                                break;
                            }
                            vTaskDelay(pdMS_TO_TICKS(wb_stop_guard::kCmodePollMs));
                            fresh = _readStatusFresh(3000);
                        }
                        _lastCmodeSentMs = 0;   // one settle per s_cmode
                    }
                    const wb_stop_guard::Verdict v = wb_stop_guard::decide(kind, recent, fresh, legacy);
                    if (v == wb_stop_guard::Verdict::Send) {
                        resp = _sendCommandDirect(req.met, req.par, to);
                        if (kind == wb_stop_guard::Kind::Stop) {
                            _lastStopSentMs = millis();
                            _lastStartSentMs = 0;   // a start after this stop is a new one
                        } else {
                            _lastStartSentMs = millis();
                            _lastStopSentMs = 0;    // a stop after this start is a new one
                        }
                    } else {
                        Log.printf("[BLE] %s %s %s: %s\n", req.met, req.par,
                                   v == wb_stop_guard::Verdict::Skip ? "skipped" : "not sent",
                                   wb_stop_guard::reason(kind, recent, v));
                        resp = (v == wb_stop_guard::Verdict::Skip) ? wb_stop_guard::skippedReply(kind)
                                                                   : wb_stop_guard::unreadableReply();
                    }
                } else if (strcmp(req.met, bapi::MET_LOCK) == 0) {
                    // Lock / unlock from any path (HTTP, MQTT, raw BAPI): check it
                    // took, and unlock through an auto-lock toggle if the charger
                    // ignored it (wb_lock_verify.h).
                    resp = _sendLockVerified(req.par, to);
                } else if (wb_bapi_caps::isRead(req.met, req.par) && wb_bapi_caps::shouldSkip(req.met)) {
                    // A read this charger has proven it doesn't support, asked
                    // for by a client (HA integration, dashboard, MQTT bapi):
                    // answer from the tracker instead of the radio (#68).
                    resp = wb_bapi_caps::unsupportedReply();
                } else {
                    // s_cmode is rejected while the session is still in st 2, so
                    // right after a stop we actually sent, let it settle first.
                    if (strcmp(req.met, "s_cmode") == 0 && _lastStopSentMs != 0) {
                        const uint32_t since = millis() - _lastStopSentMs;
                        if (since < wb_stop_guard::kSettleBeforeCmodeMs)
                            vTaskDelay(pdMS_TO_TICKS(wb_stop_guard::kSettleBeforeCmodeMs - since));
                    }
                    resp = _sendCommandDirect(req.met, req.par, to);
                    if (strcmp(req.met, "s_cmode") == 0 && strstr(req.par, "\"mode\":0"))
                        _lastCmodeSentMs = millis();   // a start right after it settles first (#105)
                    if (wb_bapi_caps::isRead(req.met, req.par)) wb_bapi_caps::record(req.met, resp);
                }
                // Phase 3: hoist the response body into a shared_ptr so
                // the response map and the MQTT pending-pub ring share
                // ONE heap allocation instead of two copies. make_shared
                // additionally co-locates the control block + String in
                // a single block, saving a second heap alloc per drain.
                std::shared_ptr<String> sharedResp;
                if (resp.length() > 0) {
                    sharedResp = std::make_shared<String>(std::move(resp));
                }
                bool doWake = (req.replyMode == ReplyMode::WAKE_WAITER
                            || req.replyMode == ReplyMode::WAKE_AND_MQTT);
                // Only a waiting caller ever reads a stored reply. Keeping the
                // others (MQTT commands) just pushed useful ones out and logged
                // a "response map evicting" line per command (#112).
                if (doWake) _storeResponse(req.reqId, sharedResp);
                bool doMqtt = (req.replyMode == ReplyMode::MQTT_PUBLISH
                            || req.replyMode == ReplyMode::WAKE_AND_MQTT);
                if (doWake && req.waiter) {
                    xTaskNotify(req.waiter, req.reqId, eSetValueWithOverwrite);
                }
                // Only queue for MQTT publish when MQTT is actually connected.
                // Without this, on-demand /api/command passthroughs pile into a
                // ring nobody drains when MQTT is disabled / no broker configured
                // (HACS-integration-only setups) → "ring full, dropping" forever
                // + sustained pressure. The response is still returned via the
                // wake path (doWake) and cached, so nothing is lost. (#25)
                if (doMqtt && _mqttPubEnabled && sharedResp && sharedResp->length()) {
                    _enqueueMqttPub(String(req.met), sharedResp);
                }
            }
        }

        // ---- Phase 2 (rc16): periodic polling, driven from this task ----
        // These were on the Arduino main loop before — moving them here
        // means the main loop never blocks waiting for BAPI responses.
        // Main task reads cached results via copyCachedXxx() and publishes.
        {
            uint32_t now = millis();
            if (now - _lastStatusPoll >= _statusPollMs) {
                _lastStatusPoll = now;
                _pollStatus();
            }
            if (now - _lastRealtimePoll >= _realtimePollMs) {
                _lastRealtimePoll = now;
                _pollRealtime();
                _pollSettings();   // 5-BAPI chain — but on BLE task, invisible to main
            }
            if (now - _lastNotifPoll >= NOTIF_POLL_MS) {
                _lastNotifPoll = now;
                _pollNotifications();
            }
            // Charge-reminder engine (#127): refresh the schedule cache.
            // Fast retry (15 s) until the first successful fetch so
            // next-charge appears soon after a cold boot and a failed
            // first read self-heals; slow 5-min cadence once populated.
            uint32_t schedInterval = _schedFetched ? SCHED_POLL_MS : SCHED_POLL_MS_INIT;
            if (now - _lastSchedPoll >= schedInterval) {
                _lastSchedPoll = now;
                _pollSchedules();
            }
        }
        break;

    case State::CONNECTING:
    case State::AUTHENTICATING:
        break;
    }
}

void WallboxBLE::_connect() {
    // Don't burn radio cycles scanning if no charger address is configured
    // (e.g., between web-UI save and reboot — config changed but begin() not re-called)
    if (_addr.length() == 0) {
        _state = State::DISCONNECTED;
        _connectBackoff = 5000;
        _lastConnectAttempt = millis();
        return;
    }

    _lastConnectAttempt = millis();
    _state = State::CONNECTING;
    // #109: every connection starts with full waits (the PIN check must never
    // get the short lag-mode wait), and a lag is detected afresh.
    _resetReplyLag();

    String addrLower = _addr;
    addrLower.toLowerCase();

    // Check scan cache — skip scan if charger was seen recently
    bool skipScan = (_lastSeenTime > 0) && (millis() - _lastSeenTime < SCAN_CACHE_MS);

    esp_coex_preference_set(ESP_COEX_PREFER_BT);

    if (!skipScan) {
        // Full scan
        Log.printf("[BLE] Scanning for %s...\n", addrLower.c_str());
        NimBLEScan* scan = NimBLEDevice::getScan();
        scan->setActiveScan(true);
        scan->setInterval(100);
        scan->setWindow(99);
        NimBLEScanResults results = scan->start(5, false);

        bool found = false;
        _scanRSSI = -127;
        _foundAddr = NimBLEAddress();
        for (int i = 0; i < results.getCount(); i++) {
            NimBLEAdvertisedDevice dev = results.getDevice(i);
            String devAddr = dev.getAddress().toString().c_str();
            devAddr.toLowerCase();
            if (devAddr == addrLower) {
                found = true;
                _scanRSSI = dev.getRSSI();
                _foundAddr = dev.getAddress();  // preserves correct address type
                _lastSeenTime = millis();
                String name = dev.getName().c_str();
                Log.printf("[BLE] Found! RSSI: %d dBm  Name: %s  Type: %d\n",
                    _scanRSSI, name.c_str(), dev.getAddress().getType());
                break;
            }
        }

        if (!found) {
            Log.printf("[BLE] Not found in scan (%d devices seen)\n", results.getCount());
            for (int i = 0; i < results.getCount() && i < 5; i++) {
                NimBLEAdvertisedDevice dev = results.getDevice(i);
                String name = dev.getName().c_str();
                if (name.length() > 0) {
                    Log.printf("[BLE]   %s %s RSSI:%d\n",
                        dev.getAddress().toString().c_str(), name.c_str(), dev.getRSSI());
                }
            }
            _state = State::ERROR;
            _connectBackoff = min(_connectBackoff * 2, (uint32_t)30000);
            esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
            return;
        }
    } else {
        Log.printf("[BLE] Seen %lus ago, connecting directly...\n",
            (millis() - _lastSeenTime) / 1000);
    }

    // Connect
    Log.printf("[BLE] Connecting (RSSI: %d)...\n", _scanRSSI);

    if (!_client) {
        _client = NimBLEDevice::createClient();
        _client->setConnectTimeout(10);
        _client->setClientCallbacks(&_secCallbacks, false);
    }

    // Use the address from scan (preserves correct type) or try both
    bool connected = false;
    if (_foundAddr.toString().length() > 0) {
        Log.printf("[BLE] Using scan address (type %d)...\n", _foundAddr.getType());
        connected = _client->connect(_foundAddr);
    }
    if (!connected) {
        Log.println("[BLE] Trying public address...");
        connected = _client->connect(NimBLEAddress(addrLower.c_str(), BLE_ADDR_PUBLIC));
    }
    if (!connected) {
        Log.println("[BLE] Trying random address...");
        connected = _client->connect(NimBLEAddress(addrLower.c_str(), BLE_ADDR_RANDOM));
    }

    if (!connected) {
        int ce = _client->getLastError();
        Log.printf("[BLE] Connection failed (RSSI %d, err %d %s)\n",
                   _scanRSSI, ce, bleErrName(ce));
        _state = State::ERROR;
        _connectBackoff = min(_connectBackoff * 2, (uint32_t)30000);
        esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
        return;
    }

    Log.println("[BLE] Connected, stabilizing...");
    delay(300);  // Let connection stabilize before anything

    // WiFi coexistence: widen BLE intervals so WiFi gets airtime
    _client->updateConnParams(30, 50, 2, 300);
    delay(200);

    // Enumerate the entire GATT tree once per connect — helps diagnose
    // future UUID rotations or new firmware exposing new endpoints.
    // Cheap (one-shot at connect, output is short).
    {
        std::vector<NimBLERemoteService*>* svcs = _client->getServices(true);
        if (svcs) {
            Log.printf("[BLE] GATT topology: %u service(s)\n", (unsigned)svcs->size());
            // Also accumulate into _gattTopology so the Compatibility
            // Report can show it long after this connect log scrolls off.
            String topo;
            topo.reserve(512);
            for (auto* s : *svcs) {
                Log.printf("[BLE]   svc %s\n", s->getUUID().toString().c_str());
                topo += "svc " + String(s->getUUID().toString().c_str()) + "\n";
                std::vector<NimBLERemoteCharacteristic*>* chars = s->getCharacteristics(true);
                if (!chars) continue;
                for (auto* c : *chars) {
                    String props;
                    if (c->canRead())     props += "R";
                    if (c->canWrite())    props += "W";
                    if (c->canWriteNoResponse()) props += "w";
                    if (c->canNotify())   props += "N";
                    if (c->canIndicate()) props += "I";
                    Log.printf("[BLE]     chr %s  [%s]\n",
                        c->getUUID().toString().c_str(),
                        props.length() ? props.c_str() : "-");
                    topo += "  chr " + String(c->getUUID().toString().c_str())
                          + " [" + (props.length() ? props : String("-")) + "]\n";
                }
            }
            if (_cacheMutex && xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                _gattTopology = topo;
                xSemaphoreGive(_cacheMutex);
            } else {
                _gattTopology = topo;  // best-effort if mutex unavailable
            }
        }
    }

    // Discover services
    NimBLERemoteService* svc = _client->getService(_svcUUID.c_str());
    if (!svc) {
        // Auto-detect protocol-family mismatch. Typical trigger:
        // user configured Pulsar MAX, but their charger is on FW
        // ≥ 6.11.26 where Wallbox migrated MAX to the dual-char
        // protocol that previously only shipped on Plus/Copper/Quasar
        // (mvanlijden #11). Detect by probing for the *other*
        // family's service UUID — if present, switch in memory AND
        // persist to NVS so subsequent boots come up clean without
        // the user having to manually fix /config.
        // The Zentri TruConnect radio (#74: Pulsar Plus 6.7.x; #68: original
        // Pulsar) is probed too, so those chargers no longer need the UUIDs
        // typed into Custom mode by hand. It's adopted as model "custom": the
        // product behaviour then follows the charger's own fw_v_ report (see
        // isLegacyPulsar / isPlusCommandFamily), and "plus" would wrongly
        // trigger the BGX13P mode switch.
        struct Family { const char* svc; const char* chr; const char* txc;
                        const char* model; const char* label; };
        static const Family kFamilies[] = {
            { MAX_SVC_UUID,    MAX_CHR_UUID,    "",              "max",    "MAX (single-char)" },
            { PLUS_SVC_UUID,   PLUS_CHR_UUID,   PLUS_TXC_UUID,   "plus",   "Plus (dual-char, BGX13P)" },
            { ZENTRI_SVC_UUID, ZENTRI_CHR_UUID, ZENTRI_TXC_UUID, "custom", "Zentri TruConnect (dual-char)" },
        };
        const Family* found = nullptr;
        NimBLERemoteService* otherSvc = nullptr;
        for (const Family& f : kFamilies) {
            if (_svcUUID.equalsIgnoreCase(f.svc)) continue;   // the one that just failed
            otherSvc = _client->getService(f.svc);
            if (otherSvc) { found = &f; break; }
        }
        if (found) {
            Log.println("[BLE] ===========================================================");
            Log.printf( "[BLE] Configured service %s not on this charger;\n", _svcUUID.c_str());
            Log.printf( "[BLE] it speaks %s. Adopting it and saving config.\n", found->label);
            Log.println("[BLE] ===========================================================");
            WBConfig& cfg = configMgr.mut();
            cfg.chargerModel = found->model;
            cfg.bleService   = found->svc;
            cfg.bleChar      = found->chr;
            cfg.bleTxChar    = found->txc;
            _svcUUID   = found->svc;
            _chrUUID   = found->chr;
            _txChrUUID = found->txc;
            _chargerModel = found->model;
            configMgr.save();
            // Resolve the now-correct service and fall through to the
            // characteristic lookup. The connection is still up, no
            // disconnect needed.
            svc = otherSvc;
        } else {
            _enterConfigMismatch("Service UUID");
            return;
        }
    }

    _chr = svc->getCharacteristic(_chrUUID.c_str());
    if (!_chr) {
        _enterConfigMismatch("Write characteristic UUID");
        return;
    }

    // Resolve notify-target characteristic:
    //   single-char mode (MAX): same characteristic as write (_chr)
    //   dual-char mode (Plus):  separate notify characteristic (_txChrUUID)
    NimBLERemoteCharacteristic* notifyChr = _chr;
    if (_txChrUUID.length() > 0) {
        notifyChr = svc->getCharacteristic(_txChrUUID.c_str());
        if (!notifyChr) {
            _enterConfigMismatch("Notify characteristic UUID");
            return;
        }
        Log.println("[BLE] Using dual-char mode (separate notify characteristic)");
    }

    // Zentri TruConnect detection — the original (pre-BGX, no-WiFi) Pulsar
    // uses a Zentri AMS module running the TruConnect serial-over-BLE profile
    // (service 175f8f23), not u-blox (MAX) or BGX13P (Plus). TruConnect has a
    // MODE characteristic (20b9794f) that selects STREAM_MODE (1, transparent
    // passthrough) vs command modes — the same idea as the Plus's BGX
    // mode-switch. Commands go to the RX char (the configured write char,
    // 1cce1ea8); responses arrive on the TX char (the configured notify char,
    // cacc07ff). Detected by the MODE char's presence, which neither MAX
    // (u-blox) nor Plus/Copper/Quasar (BGX) expose — so this path is inert on
    // every charger we've shipped support for.
    static const char* ZENTRI_MODE_UUID = "20b9794f-da1a-4d14-8014-a0fb9cefb2f7";
    NimBLERemoteCharacteristic* zentriMode = svc->getCharacteristic(ZENTRI_MODE_UUID);
    const bool zentri = (zentriMode != nullptr);
    _isZentri = zentri;  // surfaced via /api/status so the UI reads schedules per-sid (#12)
    // New link, maybe a different charger or firmware: relearn which periodic
    // reads it supports.
    wb_bapi_caps::reset();
    if (zentri) {
        Log.println("[BLE] Zentri TruConnect peripheral detected (20b9794f mode char present)");
        // Relax connection params for this module. The default (latency 2,
        // 3 s supervision timeout, set above for MAX/Plus) is aggressive; on
        // the older Zentri the link drops ~15-17 s in regardless of signal
        // (#12). Drop slave latency to 0 (no skipped events) and widen the
        // supervision timeout to 6 s so a brief stall doesn't tear the link
        // down before BAPI gets through. Zentri-only — MAX/Plus keep the
        // default above. (Confirm against the HCI disconnect reason: this
        // targets 0x08 supervision-timeout drops.)
        _client->updateConnParams(24, 40, 0, 600);  // 30-50ms, latency 0, 6s timeout
        Log.println("[BLE] Zentri: relaxed conn params (latency 0, 6s supervision)");
    }

    // 3.0 schedule-write fix attempt: proactively pair/encrypt
    // before subscribing for notifies. jagheterfredrik's HACS
    // reference always pairs on connect, and the live Pulsar MAX
    // (fw 6.11.16) silently accepts reads from unpaired clients
    // but appears to reject settings writes (w_sch/s_sch/s_alo
    // all return "Unexpected Error" without it). Most chargers
    // without a BAPI PIN use "Just Works" pairing — no user
    // prompt. We do this BEFORE CCCD subscription rather than as
    // a fallback so the first-write authorisation is in place
    // from the start of the session.
    //
    // Skip it entirely for Zentri: the original Pulsar (FW 375, no PIN) runs
    // unauthenticated TruConnect — its own app never bonds. Forcing SMP there
    // returns ENOTCONN (err 0x07) and, worse, corrupts the ATT link: with the
    // pairing attempt present, gambys's Device Info read came back empty and
    // BAPI went silent, whereas the build without it read the module info
    // cleanly (#12). So for Zentri we skip pairing and go straight to the
    // TruConnect stream-mode switch below.
    if (!zentri) {
        Log.println("[BLE] Initiating SMP encryption (proactive pair)...");
        bool secureOk = _client->secureConnection();
        if (secureOk) {
            Log.println("[BLE] Encryption established");
            // NimBLE 1.4.1 can return before bond info fully lands —
            // small delay matches the fallback path's behaviour.
            delay(200);
        } else {
            int se = _client->getLastError();
            Log.printf("[BLE] secureConnection() failed (err 0x%02x %s) — "
                       "continuing unpaired; writes may be rejected\n",
                       se, bleErrName(se));
        }
    } else {
        Log.println("[BLE] Zentri: skipping SMP pair (unauthenticated handshake protocol)");
    }

    bool notifyOk;
    if (zentri) {
        // TruConnect TX (the notify char, cacc07ff) streams responses via
        // notifications. Subscribe it (notify; indicate fallback). No
        // SMP-retry path — Zentri is unauthenticated and pairing corrupts it.
        notifyOk = notifyChr->canNotify() && notifyChr->registerForNotify(_notifyCb, true);
        if (!notifyOk && notifyChr->canIndicate())
            notifyOk = notifyChr->registerForNotify(_notifyCb, false);
        if (notifyOk) Log.println("[BLE] Zentri TX subscribed (notifications)");
    } else {
        // Subscribe to notifications — if CCCD write is rejected, encrypt and retry
        notifyOk = notifyChr->canNotify() && notifyChr->registerForNotify(_notifyCb);
        if (!notifyOk && notifyChr->canNotify()) {
            Log.println("[BLE] CCCD rejected, trying SMP encryption...");
            delay(200);
            if (_client->secureConnection()) {
                Log.println("[BLE] Encrypted, retrying notifications...");
                // NimBLE 1.4.1 can return from secureConnection() before bond
                // info fully lands — give it a moment before the CCCD retry
                delay(200);
                notifyOk = notifyChr->registerForNotify(_notifyCb);
            } else {
                int ee = _client->getLastError();
                Log.printf("[BLE] Encryption failed (err 0x%02x %s)\n", ee, bleErrName(ee));
            }
        }
    }
    if (!notifyOk) {
        Log.println("[BLE] Failed to register for notifications");
        _client->disconnect();
        _state = State::ERROR;
        esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
        return;
    }

    Log.println("[BLE] Notifications enabled");

    // Zentri TruConnect stream-mode switch — the pre-BGX equivalent of the
    // BGX block below. Write STREAM_MODE (1) to the MODE characteristic so
    // the module passes our BAPI bytes transparently to the Wallbox MCU
    // (writes on the RX char -> MCU, MCU -> notifications on the TX char).
    // Without this the module sits in command mode and BAPI writes are
    // swallowed (gambys #12: every write failed, nothing streamed back).
    if (zentri) {
        uint8_t streamMode = 0x01;  // 1 = STREAM_MODE per Zentri TruConnect
        if (zentriMode->writeValue(&streamMode, 1, true) ||
            zentriMode->writeValue(&streamMode, 1, false)) {
            Log.println("[BLE] Zentri switched to STREAM_MODE — BAPI passthrough enabled");
            delay(200);  // let the module honour the mode change before first write
        } else {
            Log.println("[BLE] Zentri STREAM_MODE write failed — BAPI may not pass through");
        }

        // The Zentri AMS caps the ATT MTU at the 23-byte default and never
        // negotiates up (confirmed #12 — it stayed 23 after a 2s wait), so
        // BAPI frames (~41 B) can't go out in one write. We don't wait or work
        // around it here: the write path (_sendCommandDirect) reads the live
        // MTU and fragments each frame into (mtu-3) chunks to fit. Just note it.
        Log.printf("[BLE] Zentri MTU: %u (writes fragment to fit)\n", _client->getMTU());
    }

    // BGX13P / BGXSS stream-mode switch.
    // Pulsar Plus (and Copper SB / Quasar) use a Silicon Labs BGX13P module
    // as a Bluetooth-to-UART bridge to the Wallbox firmware. The BGX has a
    // "Mode" characteristic (UUID 75a9f022-af03-4e41-b4bc-9de90a47d50b) that
    // selects between STREAM_MODE (1, data passthrough) and REMOTE_COMMAND_
    // MODE (3, our writes interpreted as BGX commands and dropped before
    // reaching Wallbox). Default depends on BGX firmware config — some
    // boards boot STREAM, others REMOTE_COMMAND. Force STREAM_MODE so our
    // BAPI bytes always reach the charger MCU.
    //
    // Plus-family only — MAX uses u-blox single-char and doesn't have this.
    if (isPlus()) {
        static const char* BGX_MODE_UUID = "75a9f022-af03-4e41-b4bc-9de90a47d50b";
        NimBLERemoteCharacteristic* modeChr = svc->getCharacteristic(BGX_MODE_UUID);
        if (modeChr) {
            std::string current = modeChr->readValue();
            uint8_t curMode = current.length() > 0 ? (uint8_t)current[0] : 0xff;
            Log.printf("[BLE] BGX mode char found, current value: 0x%02x\n", curMode);
            if (curMode != 0x01) {  // 1 = STREAM_MODE per Silicon Labs BGXpress
                uint8_t streamMode = 0x01;
                if (modeChr->writeValue(&streamMode, 1, true)) {
                    Log.println("[BLE] BGX switched to STREAM_MODE — BAPI passthrough enabled");
                    delay(200);  // give the BGX a beat to honour the mode change
                } else {
                    Log.println("[BLE] BGX mode write failed — BAPI may not pass through");
                }
            } else {
                Log.println("[BLE] BGX already in STREAM_MODE");
            }
        } else {
            Log.println("[BLE] BGX mode char not found — assuming non-BGX peripheral");
        }
    }

    // Read GATT Device Info service (0x180A) if present
    NimBLERemoteService* devInfo = _client->getService("180a");
    if (devInfo) {
        NimBLERemoteCharacteristic* c;
        if ((c = devInfo->getCharacteristic("2a29")) != nullptr) _devMfg = c->readValue().c_str();
        if ((c = devInfo->getCharacteristic("2a24")) != nullptr) _devModel = c->readValue().c_str();
        if ((c = devInfo->getCharacteristic("2a26")) != nullptr) _devFw = c->readValue().c_str();
        Log.printf("[BLE] Device: %s / %s / FW %s\n",
            _devMfg.c_str(), _devModel.c_str(), _devFw.c_str());

        // Detect Wallbox auto-OTAs by comparing against the persisted baseline.
        // First boot (saved == "") seeds silently — no banner for the initial sighting.
        if (_devFw.length() > 0) {
            const String& saved = configMgr.get().lastSeenFw;
            if (saved.length() > 0 && saved != _devFw) {
                Log.printf("[BLE] Charger FW CHANGED: %s -> %s\n", saved.c_str(), _devFw.c_str());
                _prevFw = saved;
                _fwChanged = true;
            }
            if (saved != _devFw) {
                configMgr.mut().lastSeenFw = _devFw;
                configMgr.save();
            }
        }
    }
    // Also read generic Device Name (0x1800 / 0x2a00)
    NimBLERemoteService* ga = _client->getService("1800");
    if (ga) {
        NimBLERemoteCharacteristic* nc = ga->getCharacteristic("2a00");
        if (nc) _devName = nc->readValue().c_str();
    }

    _connectBackoff = 2000;  // Fast reconnect after success
    _lastSeenTime = millis();  // Refresh scan cache
    _lastActivityTime = millis();

    // Restore balanced coexistence
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);

    // Authenticate if needed (Plus skips read_pin; MAX does the PIN dance)
    if (_authenticate()) {
        _state = State::CONNECTED;

        // Read charger identity once per connect — works on MAX + Plus.
        // r_sn_ returns the serial; g_mac returns the charger's MAC addresses.
        // Best-effort: failures just leave the fields empty.
        String snResp = _sendCommandDirect(bapi::MET_GET_SERIAL, "null", 2000);
        if (!snResp.isEmpty()) {
            JsonDocument d;
            if (deserializeJson(d, snResp) == DeserializationError::Ok) {
                if (d["r"].is<const char*>()) _chgSerial = d["r"].as<const char*>();
                else if (d["r"]["sn"].is<const char*>()) _chgSerial = d["r"]["sn"].as<const char*>();
            }
        }
        String macResp = _sendCommandDirect(bapi::MET_GET_MAC, "null", 2000);
        if (!macResp.isEmpty()) {
            JsonDocument d;
            if (deserializeJson(d, macResp) == DeserializationError::Ok) {
                // Spec varies across firmware. MAX returns a FLAT object:
                //   {"eth_mac":"...","wlan_mac":"...","id":N}
                // Plus/Copper likely wrap under "r". Try both shapes;
                // prefer wlan_mac (BLE radio shares the WiFi chip).
                auto pickMac = [](JsonVariantConst obj) -> const char* {
                    if (obj["wlan_mac"].is<const char*>()) return obj["wlan_mac"].as<const char*>();
                    if (obj["wifi"].is<const char*>())     return obj["wifi"].as<const char*>();
                    if (obj["mac"].is<const char*>())      return obj["mac"].as<const char*>();
                    if (obj["eth_mac"].is<const char*>())  return obj["eth_mac"].as<const char*>();
                    return nullptr;
                };
                const char* m = pickMac(d["r"]);
                if (!m || strlen(m) == 0 || strcmp(m, "0") == 0) m = pickMac(d.as<JsonVariantConst>());
                if (m && strlen(m) > 0 && strcmp(m, "0") != 0) _chgMac = m;
            }
        }
        if (_chgSerial.length() || _chgMac.length()) {
            Log.printf("[BLE] Charger SN: %s  MAC: %s\n",
                _chgSerial.length() ? _chgSerial.c_str() : "(none)",
                _chgMac.length() ? _chgMac.c_str() : "(none)");
        }

        // Grounding status (r_wel) — universal safety diagnostic. The
        // response format varies (some firmware returns plain "ok"/"fault",
        // others return a JSON object {"r":{...}}) — store whatever we get
        // so the UI can do best-effort display.
        String welResp = _sendCommandDirect(bapi::MET_GET_GROUNDING, "null", 2000);
        if (!welResp.isEmpty()) {
            JsonDocument d;
            if (deserializeJson(d, welResp) == DeserializationError::Ok) {
                if (d["r"].is<const char*>()) {
                    _chgGrounding = d["r"].as<const char*>();
                } else if (d["r"]["status"].is<const char*>()) {
                    _chgGrounding = d["r"]["status"].as<const char*>();
                } else if (d["r"]["grounding"].is<const char*>()) {
                    _chgGrounding = d["r"]["grounding"].as<const char*>();
                } else if (d["r"].is<int>()) {
                    // Integer status — render as "Code N" rather than
                    // guessing OK/Fault. Different charger families use
                    // different "healthy" codes: MAX returns 0 when
                    // healthy, Plus returns 1 when healthy (verified on
                    // peter-mcc's BGX13P unit in issue #4 — charger
                    // operating normally, Wallbox app shows no
                    // problems, so 1 must be Plus's nominal value, not
                    // a fault). The earlier "non-zero = Fault" mapping
                    // was MAX-specific and false-alarmed Plus users.
                    //
                    // 0 is the one value we've observed AND know to be
                    // healthy (on MAX) — display as "OK" for that one.
                    // Everything else: raw code. If anyone ever reports
                    // an actual contactor-weld fault with a specific
                    // integer we'll map that explicitly. Until then,
                    // neutral framing avoids both false alarms and
                    // hidden real ones.
                    int code = d["r"].as<int>();
                    _chgGrounding = (code == 0) ? String("OK") : String("Code ") + code;
                }
            }
            if (_chgGrounding.length()) {
                Log.printf("[BLE] Grounding: %s\n", _chgGrounding.c_str());
            }
        }

        // Charger application firmware + project (fw_v_) — the version
        // Wallbox app shows the user, plus the project name we use as
        // canonical model identification. Both are stable across the
        // session — read once at init. Method name documented by
        // jagheterfredrik/wallbox-ble (GET_CHARGER_VERSIONS = "fw_v_").
        // Response shape (confirmed on MAX, expected to match on Plus):
        //   { id, c, db, fw, p, r, s }
        // where s = human-readable version, p = project ("prj15-pulsar-max").
        String fwvResp = _sendCommandDirect(bapi::MET_GET_CHARGER_VER, "null", 2000);
        if (!fwvResp.isEmpty()) {
            JsonDocument d;
            if (deserializeJson(d, fwvResp) == DeserializationError::Ok) {
                if (d["s"].is<const char*>()) _chgAppFw = d["s"].as<const char*>();
                if (d["p"].is<const char*>()) _chgProject = d["p"].as<const char*>();
            }
            if (_chgAppFw.length() || _chgProject.length()) {
                Log.printf("[BLE] Charger FW: %s  project: %s\n",
                    _chgAppFw.length() ? _chgAppFw.c_str() : "(none)",
                    _chgProject.length() ? _chgProject.c_str() : "(none)");
            }
            // Tell the main loop to re-publish HA discovery so the
            // device sw_version updates from WB_VERSION fallback to
            // the real charger app FW. Only useful if we actually got
            // something — no point re-publishing the fallback as the
            // fallback.
            if (_chgAppFw.length()) _discoveryStale = true;
        }

        // Original Pulsar: no max_available_current anywhere, so every current
        // setter fell back to 32 A. The Wallbox app reads the charger's limit
        // with r_fsI on connect (16 on a 16 A unit, #68 snoop); use it as the
        // ceiling so the firmware clamps, HA discovery and the integration /
        // add-on (via the realtime record, see _pollLockFallback) all follow it.
        if (isLegacyPulsar()) {
            String fs = _sendCommandDirect("r_fsI", "null", 2000);
            JsonDocument fd;
            if (!fs.isEmpty() && deserializeJson(fd, fs) == DeserializationError::Ok &&
                fd["r"].is<int>()) {
                JsonDocument cap;
                cap["max_available_current"] = fd["r"].as<int>();
                _captureMaxAvail(cap.as<JsonVariantConst>());
                Log.printf("[BLE] Current limit (r_fsI): %d A\n", fd["r"].as<int>());
            }
        }

        // Total session count from r_ses. peter-mcc 2.4.1 follow-up:
        // 2.4.1 used `size` which is actually the log buffer CAPACITY
        // sentinel (99999 on MAX, missing on Plus) — not lifetime count.
        // The real count is in `last`, confirmed via raw BAPI probe on
        // MAX: {"last":233,"size":99999} — 233 is plausible, 99999 is
        // the storage-cap marker.
        //
        // Defensive parse: prefer `last`. Fall back to `size` only if
        // it's in a plausible range (< 50000) — anything in the 99999
        // ballpark is the sentinel and worse than no data at all. If
        // neither yields a real number, leave _chgSessionCount at -1
        // and the publish path emits null so HA marks the sensor
        // unavailable instead of showing -1.
        String sesResp = _sendCommandDirect(bapi::MET_GET_SESSIONS, "null", 2000);
        if (!sesResp.isEmpty()) {
            JsonDocument d;
            if (deserializeJson(d, sesResp) == DeserializationError::Ok) {
                if (d["r"]["last"].is<int>()) {
                    _chgSessionCount = d["r"]["last"].as<int32_t>();
                } else if (d["r"]["size"].is<int>()) {
                    int s = d["r"]["size"].as<int>();
                    if (s >= 0 && s < 50000) _chgSessionCount = s;
                }
                if (_chgSessionCount >= 0) {
                    Log.printf("[BLE] Total sessions: %d\n", (int)_chgSessionCount);
                } else {
                    Log.println("[BLE] Total sessions: not exposed by this charger");
                }
            }
        }

        // Power Boost limit (r_hsh) — household-meter-tied current cap.
        // Per jagheterfredrik/wallbox-ble: GET_POWER_BOOST = "r_hsh".
        // Observed return on MAX: plain integer (e.g. 63). Refreshed
        // each (re)connect — config changes are rare.
        String hshResp = _sendCommandDirect(bapi::MET_GET_POWER_BOOST, "null", 2000);
        if (!hshResp.isEmpty()) {
            JsonDocument d;
            if (deserializeJson(d, hshResp) == DeserializationError::Ok && d["r"].is<int>()) {
                _chgPowerBoost = d["r"].as<int32_t>();
                Log.printf("[BLE] Power Boost: %d\n", (int)_chgPowerBoost);
            }
        }

        // Discrete lock state (r_lck). Same fact as r_sta.lock_status
        // but as its own field, which lets HA wire a dedicated lock
        // entity rather than parsing the realtime blob.
        String lckResp = _sendCommandDirect(bapi::MET_GET_LOCK_STATE, "null", 2000);
        if (!lckResp.isEmpty()) {
            JsonDocument d;
            if (deserializeJson(d, lckResp) == DeserializationError::Ok && d["r"].is<int>()) {
                _chgLockState = d["r"].as<int32_t>();
                Log.printf("[BLE] Lock state: %d\n", (int)_chgLockState);
            }
        }

        // Charger-side network status (gnsta). Returns an array of
        // active network configurations — we pull the first one for
        // SSID/IP/RSSI. The charger has its OWN WiFi link (separate
        // from our gateway's link to the user's WiFi), so this is
        // distinct diagnostic information.
        String nstaResp = _sendCommandDirect(bapi::MET_GET_NETWORKS, "null", 2000);
        if (!nstaResp.isEmpty()) {
            JsonDocument d;
            if (deserializeJson(d, nstaResp) == DeserializationError::Ok) {
                JsonVariant first;
                if (d["r"].is<JsonArray>() && d["r"].size() > 0) first = d["r"][0];
                else if (d["r"].is<JsonObject>()) first = d["r"];
                if (!first.isNull()) {
                    if (first["ssid"].is<const char*>())   _chgNetSsid = first["ssid"].as<const char*>();
                    if (first["ip"].is<const char*>())     _chgNetIp   = first["ip"].as<const char*>();
                    // Pulsar MAX returns a `signal` quality percent (0-100).
                    // No `rssi` field observed in the live BAPI probe. We
                    // accept either with `signal` winning if both appear.
                    if (first["signal"].is<int>()) _chgNetSignal = first["signal"].as<int>();
                    else if (first["rssi"].is<int>()) {
                        int r = first["rssi"].as<int>();
                        // Convert RSSI in dBm to a rough quality % so HA's
                        // single sensor renders consistently across firmware
                        // variants. -50 dBm -> ~100 %, -100 dBm -> ~0 %.
                        if (r < 0) {
                            int q = 2 * (r + 100);
                            if (q < 0) q = 0; if (q > 100) q = 100;
                            _chgNetSignal = q;
                        } else _chgNetSignal = r;
                    }
                }
            }
            if (_chgNetIp.length()) {
                Log.printf("[BLE] Charger network: ssid=%s ip=%s rssi=%d\n",
                    _chgNetSsid.length() ? _chgNetSsid.c_str() : "(none)",
                    _chgNetIp.c_str(), _chgNetSignal);
            }
        }

        Log.println("[BLE] Ready");
    }
}

void WallboxBLE::_disconnect() {
    if (_client && _client->isConnected()) {
        _client->disconnect();
    }
    _chr = nullptr;
    _state = State::DISCONNECTED;
    _rssiSmoothed = -127;  // reset EMA so the next connect starts fresh
    _rssiLastSample = 0;
    _seenBapiThisConnection = false;  // re-enable raw-RX logging for next connect
    _lastTimeSyncMs = 0;   // force a Wtime push on the next reconnect
    _badStatusPolls = 0;   // fresh connection starts with a clean poll streak
    _resetReplyLag();      // #109: a new connection starts in step, full waits
}

void WallboxBLE::_enterConfigMismatch(const char* what) {
    Log.printf("[BLE] %s not found in the charger's GATT — this is a "
               "config mismatch, not a dropout.\n", what);
    Log.printf("[BLE] Check Charger BLE UUIDs at /config. Backing off %us "
               "so the dashboard stays responsive.\n",
               (unsigned)(CONFIG_MISMATCH_BACKOFF_MS / 1000));
    if (_client) _client->disconnect();
    _chr = nullptr;
    _state = State::ERROR;
    _connectBackoff = CONFIG_MISMATCH_BACKOFF_MS;
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
}

bool WallboxBLE::_authenticate() {
    _state = State::AUTHENTICATING;

    // Probe BAPI PIN status. read_pin is the original MAX auth method;
    // historically Plus had no equivalent (jagheterfredrik/wallbox-ble) but
    // Wallbox added a Bluetooth PIN system-wide at firmware 6.11+, so newer
    // Plus firmware may also implement it. Use a short timeout on Plus since
    // older firmware just silently drops the request.
    Log.println("[BLE] Checking PIN status...");
    uint32_t pinTimeout = isPlus() ? 2000 : 5000;
    String pinResp = _sendCommandDirect(bapi::MET_READ_PIN, "null", pinTimeout);

    if (pinResp.isEmpty()) {
        // No read_pin support on this firmware. Confirm the BAPI channel
        // actually works (via r_dat) before declaring "no PIN needed" —
        // otherwise a dead link looks identical to an unauthed-but-open one.
        Log.println("[BLE] No read_pin response — probing r_dat to confirm channel...");
        String probe = _sendCommandDirect(bapi::MET_GET_STATUS, "null", 5000);
        if (probe.isEmpty()) {
            Log.println("[BLE] r_dat also silent — channel may be broken or auth-gated");
        } else {
            Log.printf("[BLE] r_dat OK (%d bytes) — no BAPI PIN on this firmware\n", probe.length());
        }
        _pinRequired = false;
        return true;
    }

    JsonDocument doc;
    if (deserializeJson(doc, pinResp) != DeserializationError::Ok) {
        _pinRequired = false;
        return true;
    }

    const char* pin = doc["r"]["pin"] | (const char*)nullptr;
    int version = doc["r"]["version"] | 0;

    if (!pin || strlen(pin) == 0) {
        Log.println("[BLE] No PIN set — open access");
        _pinRequired = false;
        return true;
    }

    Log.printf("[BLE] PIN is set (version=%d)\n", version);
    _pinRequired = true;

    if (_pin.isEmpty()) {
        // The charger just handed us its own PIN via read_pin. Adopt it
        // instead of skipping auth: without authenticating, the charger
        // silently no-ops every authenticated write (w_lck, schedules,
        // current, ...) — it returns {"r":null} with no state change, which
        // looked like "MQTT/HTTP writes ignored" (#47). Only reached when no
        // PIN was configured, so this strictly adds auth where there was
        // none. Persist it so the next boot authenticates immediately and the
        // web UI's stored-PIN state reflects reality. (The value is never
        // logged.)
        Log.println("[BLE] No PIN configured — adopting charger-reported PIN (#47)");
        _pin = pin;
        configMgr.mut().blePin = _pin;
        configMgr.save();
    }

    Log.println("[BLE] Authenticating with PIN...");
    String par = "{\"pin\":\"" + _pin + "\",\"version\":" + String(version) + "}";

    String authResp = _sendCommandDirect(bapi::MET_SET_PIN, par.c_str(), 5000);
    if (!authResp.isEmpty()) {
        JsonDocument authDoc;
        if (deserializeJson(authDoc, authResp) == DeserializationError::Ok) {
            if (authDoc["error"].is<JsonObject>()) {
                Log.printf("[BLE] PIN auth failed: %s\n",
                    authDoc["error"]["message"].as<const char*>());
            } else {
                Log.println("[BLE] PIN authenticated");
            }
        }
    }
    return true;
}

// Static notification callback
void WallboxBLE::_notifyCb(NimBLERemoteCharacteristic* chr, uint8_t* data, size_t len, bool isNotify) {
    if (!_instance) return;
    _instance->_rxCount++;

    // Diagnostic — log raw bytes when the frame doesn't start with the BAPI
    // magic ("EaE") AND we haven't already seen valid BAPI traffic on this
    // connection. The point of this log is catching BGX command-mode error
    // replies ("ERR\r\n", "ready\r\n" etc.) at connect time on Plus. Once
    // we've seen even one valid BAPI response, subsequent non-EaE packets
    // are just continuations of multi-packet frames — logging them all
    // floods the in-RAM log buffer (it wrapped in ~2 minutes on MAX,
    // making post-incident diagnosis useless). After the first valid
    // BAPI response, stay quiet.
    if (!_instance->_seenBapiThisConnection
        && len > 0
        && !(len >= 3 && data[0] == 'E' && data[1] == 'a' && data[2] == 'E')) {
        String hex, ascii;
        size_t show = len < 32 ? len : 32;
        for (size_t i = 0; i < show; i++) {
            char buf[4];
            snprintf(buf, sizeof(buf), "%02x ", data[i]);
            hex += buf;
            ascii += (data[i] >= 0x20 && data[i] < 0x7f) ? (char)data[i] : '.';
        }
        Log.printf("[BLE] RX raw (%u): %s|%s\n", (unsigned)len, hex.c_str(), ascii.c_str());
    }

    // Feed the parser under _parserMutex so this host-task callback can't race
    // _sendCommandDirect's reset()/move() on the BLE task. Without the lock a
    // late/duplicate notification (marginal link) mutates the parser's String
    // buffer while the next command resets it → heap corruption → panic. If the
    // lock can't be taken (only ever held briefly by reset/move), drop this
    // frame rather than race — the command times out and retries.
    SemaphoreHandle_t pm = _instance->_parserMutex;
    if (pm && xSemaphoreTake(pm, pdMS_TO_TICKS(100)) != pdTRUE) return;
    bool complete = _instance->_parser.feed(data, len);
    if (complete) {
        // Usually a right-sized copy, so the parser keeps its reserved block;
        // the buffer moves out instead when the copy can't be allocated or
        // the reply is bigger than the block (wb_reply_buf.h).
        _instance->_lastResponse = _instance->_parser.takeBuffer();
        _instance->_responseReady = true;
        _instance->_seenBapiThisConnection = true;
    }
    if (pm) xSemaphoreGive(pm);
    // Legacy response callback runs OUTSIDE the lock (it may be slow and must not
    // stall a BAPI round-trip). By here _lastResponse is set and _cmdMutex keeps
    // the owning caller from resetting until it consumes the response.
    if (complete && _instance->_responseCb) {
        _instance->_responseCb(_instance->_lastResponse);
    }
}

// 2.7.0 step 5 — defer an MQTT publish to the main task. Called
// from the BLE-task drain when a request's replyMode is MQTT_PUBLISH.
// Cap at kPendingPubSize entries; drops oldest with a log line if the
// ring fills (which only happens if main task drain is wedged —
// shouldn't happen in normal flow).
void WallboxBLE::_enqueueMqttPub(const String& met, std::shared_ptr<String> json) {
    if (met.length() == 0 || !json || json->length() == 0) return;
    if (!_pendingPubMutex) return;
    if (xSemaphoreTake(_pendingPubMutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
    uint8_t next = (_pendingPubHead + 1) % kPendingPubSize;
    if (next == _pendingPubTail) {
        // Ring full — drop oldest. Tail advance frees a slot.
        Log.printf("[BLE] pending MQTT pub ring full, dropping met=%s\n",
                   _pendingPub[_pendingPubTail].met.c_str());
        _pendingPubTail = (_pendingPubTail + 1) % kPendingPubSize;
    }
    _pendingPub[_pendingPubHead].met  = met;
    _pendingPub[_pendingPubHead].json = std::move(json);  // ref bump
    _pendingPubHead = next;
    xSemaphoreGive(_pendingPubMutex);
}

// 2.7.0 step 5 — drain one pending MQTT publish. Called from main
// task loop. Returns false when the ring is empty so the caller can
// break out of the drain loop. The main task should call this in a
// loop until false to flush all pending pubs each iteration.
bool WallboxBLE::drainPendingResponsePub(String& out_met, String& out_json) {
    if (!_pendingPubMutex) return false;
    if (xSemaphoreTake(_pendingPubMutex, pdMS_TO_TICKS(50)) != pdTRUE) return false;
    bool got = false;
    if (_pendingPubTail != _pendingPubHead) {
        out_met  = _pendingPub[_pendingPubTail].met;
        // Dereference shared_ptr to copy body out to caller. One copy
        // here — unavoidable since the caller (MQTT publish) needs
        // ownership of the bytes to feed PubSubClient. The other
        // potential consumer (_responseMap) holds its own ref to the
        // same underlying String; if it already drained, this is the
        // last ref and the String frees when we reset() below.
        if (_pendingPub[_pendingPubTail].json) {
            out_json = *_pendingPub[_pendingPubTail].json;
        }
        // Release refs so the underlying buffer frees when both
        // consumers have drained.
        _pendingPub[_pendingPubTail].met  = String();
        _pendingPub[_pendingPubTail].json.reset();
        _pendingPubTail = (_pendingPubTail + 1) % kPendingPubSize;
        got = true;
    }
    xSemaphoreGive(_pendingPubMutex);
    return got;
}

// 2.7.0 step 3 — store a completed response in the RAM map. Called
// from the BLE task's drain loop after sendCommand returns. Mutex-
// protected; safe to read from any task via tryFetchResponse.
void WallboxBLE::_storeResponse(uint32_t reqId, std::shared_ptr<String> json) {
    if (reqId == 0 || !json || json->length() == 0) return;
    if (!_responseMapMutex) return;
    if (xSemaphoreTake(_responseMapMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        Log.printf("[BLE] _storeResponse %u — mutex timeout\n", (unsigned)reqId);
        return;
    }
    ResponseSlot& slot = _responseMap[_responseMapHead];
    if (slot.reqId != 0) {
        // Evicting an unread response. Log once so a chronic poll-
        // never-called bug shows up in /api/logs.
        Log.printf("[BLE] response map evicting reqId=%u (unread)\n",
                   (unsigned)slot.reqId);
    }
    slot.reqId       = reqId;
    slot.completedAt = millis();
    slot.json        = std::move(json);  // ref bump if shared, else move
    _responseMapHead = (_responseMapHead + 1) % kResponseMapSize;
    xSemaphoreGive(_responseMapMutex);
}

// 2.7.0 step 3 — fetch a completed response by request id. Returns
// true and fills `out` if found; false if not yet completed or
// already evicted.
bool WallboxBLE::tryFetchResponse(uint32_t reqId, String& out) {
    if (reqId == 0 || !_responseMapMutex) return false;
    if (xSemaphoreTake(_responseMapMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    bool found = false;
    for (uint8_t i = 0; i < kResponseMapSize; i++) {
        if (_responseMap[i].reqId == reqId) {
            // Dereference the shared_ptr to copy the JSON body out
            // to the caller. This is the ONE copy that's unavoidable
            // — the caller wants ownership for its HTTP response.
            if (_responseMap[i].json) {
                out = *_responseMap[i].json;
            }
            // Consume — release shared ref. If MQTT publish path also
            // holds a ref, that one stays valid; underlying String is
            // freed when last ref drops.
            _responseMap[i].reqId = 0;
            _responseMap[i].json.reset();
            found = true;
            break;
        }
    }
    xSemaphoreGive(_responseMapMutex);
    return found;
}

// 2.7.0 step 2 — non-blocking enqueue of a BAPI request onto the BLE
// task's internal queue. Returns the assigned request id; 0 on failure
// (queue full or not initialised). The BLE task drains and dispatches
// via sendCommand internally; response goes to the RAM map (step 3)
// keyed by request id; waiter wake-up lands in step 4.
uint32_t WallboxBLE::enqueueRequest(const char* met, const char* par,
                                    ReplyMode replyMode, TaskHandle_t waiter,
                                    uint32_t bapiTimeoutMs) {
    if (!_reqQueue || !met) return 0;
    BleReq req = {};
    // Step 9 hardening: __atomic_fetch_add is lock-free and safe under
    // the documented concurrent callers (main task via web handler,
    // BLE task via MQTT callback during sendCommand yield). Loop to
    // skip the 0 sentinel — under wrap, two racing increments could
    // both land on 0, so we retry until we get nonzero.
    uint32_t id;
    do {
        id = __atomic_fetch_add(&_nextReqId, 1, __ATOMIC_RELAXED);
    } while (id == 0);
    req.reqId      = id;
    strncpy(req.met, met, sizeof(req.met) - 1);
    req.met[sizeof(req.met) - 1] = '\0';
    if (par) {
        strncpy(req.par, par, sizeof(req.par) - 1);
        req.par[sizeof(req.par) - 1] = '\0';
    }
    req.replyMode      = replyMode;
    req.waiter         = waiter;
    req.enqueuedAt     = millis();
    req.bapiTimeoutMs  = bapiTimeoutMs;
    if (xQueueSend(_reqQueue, &req, 0) != pdTRUE) {
        Log.printf("[BLE] enqueueRequest %s — queue full, dropped\n", met);
        return 0;
    }
    return req.reqId;
}

String WallboxBLE::_sendCommandDirect(const char* met, const char* par, uint32_t timeoutMs,
                                      int minLateId) {
    // Crash-trace breadcrumb: record the BAPI method we're about to
    // write so a panic in BLE-write land tells us which command was
    // in flight. RTC NOINIT survives the reset.
    wb_health::setBreadcrumbBapi(met);

    // Heartbeat failsafe: every BAPI write ends up here (web UI and
    // /api/command via the queue, MQTT cmd/current, cmd/schedule and the raw
    // /bapi topic, the failsafe itself), so this is the one place that lowers
    // a w_mxI, or a schedule's max current, above the failsafe current while
    // it is active. No-op otherwise. nullptr: a schedule write that couldn't
    // be clamped (no memory) is not sent.
    char fsPar[12];
    String fsBig;
    par = wb_failsafe::clampRequest(met, par, fsPar, sizeof(fsPar), fsBig);
    _lastDirectReplied = false;   // set once a reply arrives (an empty one counts)
    if (!par) return String();

    // Serialise BAPI commands across tasks. The BLE task's own keepalive
    // and the Arduino main task's polls can both end up here — without
    // this mutex, two writeValue() calls on _chr could race and corrupt
    // _parser/_responseReady state. Wait at most timeoutMs + 1s for the
    // mutex; if we can't get it, treat as a timeout (and don't bash _chr).
    if (_cmdMutex && xSemaphoreTake(_cmdMutex, pdMS_TO_TICKS(timeoutMs + 1000)) != pdTRUE) {
        Log.printf("[BLE] sendCommand %s — mutex busy, skipping\n", met);
        return "";
    }

    // Connection health check before sending
    if (!_chr || !_client || !_client->isConnected()) {
        if (_state == State::CONNECTED) {
            Log.printf("[BLE] Connection lost (detected before %s)\n", met);
            _state = State::DISCONNECTED;
            _chr = nullptr;
        }
        if (_cmdMutex) xSemaphoreGive(_cmdMutex);
        return "";
    }

    _lastActivityTime = millis();

    int id = _nextId++;
    // #109: remember what this id asked for, so a late reply can be matched
    // to its request; a write makes earlier read replies stale.
    const uint32_t parH = wb_reply_lag::parHash(par);
    _sentRing.add(id, met, parH);
    if (!wb_reply_lag::isReadMethod(met)) _lateStore.wrote(id);
    String cmd = bapi::buildCmd(met, par, id);
    String framed = bapi::frame(cmd);

    // Reset the parser under _parserMutex — a late notification from the PREVIOUS
    // command could still be feeding the parser on the host task; resetting it
    // concurrently would corrupt the buffer.
    if (_parserMutex) xSemaphoreTake(_parserMutex, portMAX_DELAY);
    // #109: a complete reply that came in AFTER the previous wait gave up and
    // before this write. The previous request's own reply means the charger is
    // slow, not stuck (leave lag mode); one further behind is still lag. Keep
    // it either way.
    String between;
    if (_responseReady) between = std::move(_lastResponse);
    _parser.reset();
    _responseReady = false;
    if (_parserMutex) xSemaphoreGive(_parserMutex);
    if (between.length()) {
        JsonDocument bDoc;
        int bId = -1;
        if (deserializeJson(bDoc, between) == DeserializationError::Ok && bDoc["id"].is<int>())
            bId = bDoc["id"].as<int>();
        if (bId >= 0) {
            const bool was = _lag.active();
            _lag.onBetween(id - 1, bId);   // slow-in-step, or a slow stuck reply
            _keepLate(bId, between);
            _syncLagStats(was);
        }
    }

    Log.printf("[BLE] TX %s\n", met);

    // Write the framed BAPI command. On a small-MTU link the frame can exceed
    // the single-write payload (mtu-3); NimBLE would then fall back to a long/
    // prepared write, which a serial-over-BLE stream char rejects — and which,
    // on an auth error, internally calls secureConnection() and corrupts the
    // unauthenticated Zentri link. So fragment large frames into (mtu-3) chunks
    // with write-no-response, exactly as a serial stream expects (the module
    // reassembles the byte stream). Frames that fit take the normal path, so
    // MAX/Plus (MTU 247) are unchanged. #12: gambys's log confirmed the Zentri
    // TruConnect module caps MTU at the 23-byte default while frames are ~41 B.
    const uint8_t* wp = (const uint8_t*)framed.c_str();
    size_t wlen = framed.length();
    uint16_t curMtu = _client ? _client->getMTU() : 23;
    size_t maxChunk = (curMtu > 3) ? (size_t)(curMtu - 3) : 20;
    bool writeOk = true;

    // #168: time the ATT write, and mark the crash breadcrumb "w:<met>" so a
    // watchdog reset mid-writeValue is identifiable after reboot — the coredump
    // backtrace of the running BLE task is often unwind-corrupt, and the in-RAM
    // log ring is wiped on reboot, but the RTC-NOINIT breadcrumb survives.
    uint32_t wStart = millis();
    { char ph[16]; snprintf(ph, sizeof(ph), "w:%s", met); wb_health::setBreadcrumbBapi(ph); }

    if (wlen <= maxChunk) {
        // Fits in one ATT write — original behaviour (no-response, then with).
        if (!_chr->writeValue(wp, wlen, false))
            writeOk = _chr->writeValue(wp, wlen, true);
    } else {
        // Fragment: write-no-response in mtu-sized chunks, paced so the
        // controller TX buffer can't overrun (no per-chunk ACK on a stream).
        size_t off = 0;
        while (off < wlen && writeOk) {
            size_t n = (wlen - off < maxChunk) ? (wlen - off) : maxChunk;
            writeOk = _chr->writeValue(wp + off, n, false);
            off += n;
            if (off < wlen) delay(8);
        }
        if (writeOk)
            Log.printf("[BLE] TX %s fragmented: %u bytes in %u-byte chunks (mtu=%u)\n",
                       met, (unsigned)wlen, (unsigned)maxChunk, curMtu);
    }

    // #168: record the write duration. A slow write (normal is < 50 ms) is the
    // prime suspect for the core-0 watchdog — the BT controller can stall on a
    // marginal link while our task holds a BLE-stack resource.
    uint32_t writeMs = millis() - wStart;
    _lastWriteMs = writeMs;
    if (writeMs > _maxWriteMs) _maxWriteMs = writeMs;
    // #168: mirror the worst write into the RTC-NOINIT breadcrumb so it
    // survives an INT_WDT reset (the coredump doesn't). A max near/over the
    // 300 ms interrupt-watchdog window is the prime suspect for the reboot.
    wb_health::setBreadcrumbWriteMs(_maxWriteMs);
    if (writeMs > 300)
        Log.printf("[BLE] SLOW TX %s: write %ums (link/controller stall?)\n",
                   met, (unsigned)writeMs);

    if (!writeOk) {
        int we = _client ? _client->getLastError() : 0;
        Log.printf("[BLE] Write failed for %s — err=%d %s mtu=%d framelen=%u connected=%d char=%s\n",
                   met, we, bleErrName(we),
                   _client ? (int)_client->getMTU() : -1,
                   (unsigned)framed.length(),
                   (_client && _client->isConnected()) ? 1 : 0,
                   _chr ? _chr->getUUID().toString().c_str() : "?");
        _state = State::DISCONNECTED;
        _chr = nullptr;
        if (_cmdMutex) xSemaphoreGive(_cmdMutex);
        return "";
    }
    _txCount++;

    // Wait for a matching response, yielding to other tasks (web server, OTA).
    // If a late reply to an earlier timed-out command arrives first (mismatched
    // JSON "id"), discard it and keep waiting within timeoutMs so the stream
    // cannot shift permanently off by one (#89).
    { char ph[16]; snprintf(ph, sizeof(ph), "q:%s", met); wb_health::setBreadcrumbBapi(ph); }  // #168 phase = waiting
    uint32_t start = millis();
    String resp;
    bool matched = false;
    // #109: when the charger's replies run K requests late, our own reply won't
    // come until K more requests go in, so don't sit out the full timeout (that
    // is what filled the request queue). Wait briefly, then use a late reply.
    const bool lagWasActive = _lag.active();
    const uint32_t waitMs = lagWasActive
        ? (timeoutMs < wb_reply_lag::kLagWaitMs ? timeoutMs : wb_reply_lag::kLagWaitMs)
        : timeoutMs;
    bool anyReply = false;
    while ((millis() - start) < waitMs) {
        while (!_responseReady && (millis() - start) < waitMs) {
            delay(1);
            if (_yieldCb) _yieldCb();  // let web server + OTA run
        }
        if (!_responseReady) break;

        // Move ownership of the response buffer out under _parserMutex so a late/
        // duplicate notification's takeBuffer()->_lastResponse write can't race this
        // read+move (that race corrupts the String -> panic). Clear _responseReady
        // under the same lock so another frame can arrive if this one is stale.
        if (_parserMutex) xSemaphoreTake(_parserMutex, portMAX_DELAY);
        resp = std::move(_lastResponse);
        _responseReady = false;
        if (_parserMutex) xSemaphoreGive(_parserMutex);
        anyReply = true;

        int gotId = -1;
        {
            JsonDocument idDoc;
            if (deserializeJson(idDoc, resp) == DeserializationError::Ok &&
                idDoc["id"].is<int>()) {
                gotId = idDoc["id"].as<int>();
            }
        }
        if (wb_poll_guard::isReplyIdMatch(id, gotId)) {
            matched = true;
            if (gotId >= 0) _lag.onMatch();
            // A fresh reply beats any kept late one, and anything older.
            if (wb_reply_lag::isReadMethod(met)) _lateStore.fresh(met, parH, id);
            break;
        }
        _lag.onStale(id, gotId);
        if (!_lag.active())   // in lag mode every reply is late: logged as a summary
            Log.printf("[BLE] Discarding stale reply for %s (%u bytes, got id=%d, want %d)\n",
                       met, (unsigned)resp.length(), gotId, id);
        _keepLate(gotId, resp);   // a read's late reply serves its next request
        resp = String();
        // One reply comes out per request written: ours won't follow now.
        if (_lag.active()) break;
    }

    // A lag-mode wait with no reply at all: a stuck charger always lets one
    // out per request, so this one may have recovered (falls back to full waits).
    if (!anyReply && lagWasActive) _lag.onSilent();

    // A late reply to an earlier request for the same read stands in (#109).
    bool lateUsed = false;
    if (!matched && wb_reply_lag::isReadMethod(met)
            && _lateStore.take(met, parH, resp, millis(), minLateId)) {
        matched = true;
        lateUsed = true;
        _replyLateUsed = _replyLateUsed + 1;
    }
    _syncLagStats(lagWasActive);

    _lastDirectReplied = matched;
    if (lateUsed) {
        if (_cmdMutex) xSemaphoreGive(_cmdMutex);
        return resp;
    }
    if (!matched) {
        if (!_lag.active())   // lag mode: summarised by _syncLagStats
            Log.printf("[BLE] Timeout %s (%dms)\n", met, (int)(millis() - start));
        // Check if connection died during wait
        if (_client && !_client->isConnected()) {
            Log.println("[BLE] Connection lost during command");
            _state = State::DISCONNECTED;
            _chr = nullptr;
        }
        if (_cmdMutex) xSemaphoreGive(_cmdMutex);
        return "";
    }

    Log.printf("[BLE] RX %s (%d bytes)\n", met, resp.length());
    // #168: total write+response round-trip; track the worst case for /diag.
    uint32_t rtMs = millis() - wStart;
    if (rtMs > _maxRoundTripMs) _maxRoundTripMs = rtMs;
    if (rtMs > 2000)
        Log.printf("[BLE] SLOW round-trip %s: %ums\n", met, (unsigned)rtMs);
    if (_cmdMutex) xSemaphoreGive(_cmdMutex);
    return resp;  // RVO + move = zero additional copies on the return
}

// r_dat sent now, never an older kept reply (#109). In lag mode a read's own
// reply only comes out K requests later, so keep reading r_dat (at most K+1
// times) until the reply to the first of these reads comes out.
String WallboxBLE::_readStatusFresh(uint32_t timeoutMs) {
    const int since = _nextId;   // replies to requests from here on are current
    String r = _sendCommandDirect(bapi::MET_GET_STATUS, "null", timeoutMs, since);
    for (int n = 0; r.isEmpty() && _lag.active() && _state == State::CONNECTED
                    && n <= _lag.offset(); n++)
        r = _sendCommandDirect(bapi::MET_GET_STATUS, "null", timeoutMs, since);
    return r;
}

// #109 late replies. These run inside _sendCommandDirect, under _cmdMutex
// (or on the BLE task at connect/disconnect, under it too).

// Keep a late reply if it answers a recent READ request, so the next call of
// that read (same method and parameter) can use it. Late replies to writes,
// or to ids we don't know (a previous session's leftovers), are dropped.
void WallboxBLE::_keepLate(int gotId, String& json) {
    if (gotId < 0 || json.length() == 0) return;
    uint32_t ph = 0;
    const char* m = _sentRing.methodFor(gotId, &ph);
    if (!m || !wb_reply_lag::isReadMethod(m)) return;
    _lateStore.keep(m, ph, gotId, std::move(json), millis());
}

// Back to a clean slate: full waits, nothing kept, lag detected afresh.
void WallboxBLE::_resetReplyLag() {
    const bool locked = _cmdMutex && xSemaphoreTake(_cmdMutex, pdMS_TO_TICKS(1000)) == pdTRUE;
    const bool was = _lag.active();
    _lag.reset();
    _sentRing.clear();
    _lateStore.clear();
    _syncLagStats(was);
    if (locked) xSemaphoreGive(_cmdMutex);
}

// Publish the lag numbers for /api/status and /diag, and log the start, the
// end and (while it lasts) a summary once a minute instead of every request.
void WallboxBLE::_syncLagStats(bool wasActive) {
    _replyLagOffset = _lag.offset();
    _replyStaleTotal = _lag.staleTotal();
    _replyLagEpisodes = _lag.episodes();
    const bool now = _lag.active();
    if (now && !wasActive) {
        Log.printf("[BLE] Charger replies are running %d requests late (#109); "
                   "readings now come from the late replies. A charger power cycle clears it.\n",
                   _lag.offset());
        _lagLogAt = millis();
    } else if (!now && wasActive) {
        Log.println("[BLE] Charger replies are back in step");
    } else if (now && millis() - _lagLogAt >= 60000) {
        Log.printf("[BLE] Charger replies still %d late (%u stale, %u late readings used)\n",
                   _lag.offset(), (unsigned)_replyStaleTotal, (unsigned)_replyLateUsed);
        _lagLogAt = millis();
    }
}

// 2.7.0 step 4 — public sendCommand is now a thin wrapper around
// enqueueRequest + xTaskNotifyWait. External callers (web handlers,
// MQTT subscribe callbacks, anything off the BLE task) end up here
// — they enqueue and wait on a per-task notification. The BLE task
// itself never calls this (would deadlock its own queue); it uses
// _sendCommandDirect.
//
// Behavior matches the old sync sendCommand from the caller's POV:
// blocking, returns the response JSON or empty string on timeout.
// What's different under the hood: the actual BAPI roundtrip happens
// on the BLE task's drain loop (which calls _sendCommandDirect for
// the wire work). This means concurrent /api/command requests get
// serialised via the queue + drain rather than the older
// "_cmdMutex contention with the periodic poll".
String WallboxBLE::sendCommand(const char* met, const char* par, uint32_t timeoutMs) {
    if (!_reqQueue) {
        // Queue not initialised yet (called from setup before begin?).
        // Fall back to direct so we don't lose the call.
        return _sendCommandDirect(met, par, timeoutMs);
    }
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    // Defensive: if somehow we're called from the BLE task itself,
    // skip the queue and call direct. Same self-deadlock guard the
    // existing keepalive relied on by calling _sendCommandDirect
    // explicitly; this guard handles future callers that miss the
    // convention.
    if (self == _taskHandle) {
        return _sendCommandDirect(met, par, timeoutMs);
    }
    // Clear any stale notification value before enqueueing.
    xTaskNotifyStateClear(self);
    uint32_t reqId = enqueueRequest(met, par, ReplyMode::WAKE_WAITER, self);
    if (reqId == 0) {
        Log.printf("[BLE] sendCommand %s — queue full, returning empty\n", met);
        return "";
    }
    // Wait for the drain loop to notify us. Add ~250 ms headroom so
    // the notification window covers BLE write + response + storeResponse
    // overhead beyond the bare timeoutMs the request itself uses.
    uint32_t waitTicks = pdMS_TO_TICKS(timeoutMs + 250);
    uint32_t notified = 0;
    if (xTaskNotifyWait(0, ULONG_MAX, &notified, waitTicks) != pdTRUE) {
        Log.printf("[BLE] sendCommand %s — wait timeout (reqId=%u)\n",
                   met, (unsigned)reqId);
        return "";
    }
    if (notified != reqId) {
        // Stale notification from a previous request. Try the map
        // anyway in case our response is sitting there.
        Log.printf("[BLE] sendCommand %s — stale notify=%u, expected=%u\n",
                   met, (unsigned)notified, (unsigned)reqId);
    }
    String out;
    if (!tryFetchResponse(reqId, out)) {
        Log.printf("[BLE] sendCommand %s — notify received but map empty (evicted?)\n", met);
        return "";
    }
    return out;
}

void WallboxBLE::queueCommand(const char* met, const char* par) {
    // Legacy single-slot path (no callers today) — same failsafe clamp as
    // _sendCommandDirect so no write path can bypass it.
    char fsPar[12];
    String fsBig;
    par = wb_failsafe::clampRequest(met, par, fsPar, sizeof(fsPar), fsBig);
    if (!par) return;
    int id = _nextId++;
    _pendingCmd = bapi::buildCmd(met, par, id);
    _hasPending = true;
}

const char* WallboxBLE::stateStr() const {
    switch (_state) {
    case State::DISCONNECTED:   return "disconnected";
    case State::CONNECTING:     return "connecting";
    case State::AUTHENTICATING: return "authenticating";
    case State::CONNECTED:      return "connected";
    case State::ERROR:          return "error";
    }
    return "unknown";
}

int WallboxBLE::rssi() const {
    // Pure getter — no HCI call. The smoothed value is updated only inside
    // loop() so all consumers (WS broadcast, /api/status, MQTT gateway-info)
    // see exactly the same number at any given moment.
    if (!_client || !_client->isConnected()) return _scanRSSI;
    return _rssiSmoothed == -127 ? _scanRSSI : _rssiSmoothed;
}

// ---------- Phase 2: periodic polling on the BLE task ----------

void WallboxBLE::_storeCache(String& dst, uint32_t& seq, const String& value) {
    if (!_cacheMutex) return;
    if (xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        dst = value;
        seq++;
        xSemaphoreGive(_cacheMutex);
    }
}

// Extract r_dat.st (charger status enum) from a status JSON, or -1 if absent.
static int _statusStOf(const String& js) {
    if (js.isEmpty()) return -1;
    JsonDocument d;
    if (deserializeJson(d, js) != DeserializationError::Ok) return -1;
    JsonVariantConst st = d["r"]["st"];
    return st.is<int>() ? st.as<int>() : -1;
}

void WallboxBLE::_pollStatus() {
    if (_state != State::CONNECTED) return;
    String resp = _sendCommandDirect(bapi::MET_GET_STATUS);
    if (resp.isEmpty() && _state == State::CONNECTED) {
        // One retry — on a marginal BLE link (e.g. an antenna-less S3 through a
        // charger enclosure, #20) the periodic r_dat can drop while an occasional
        // read still gets through, leaving the status cache empty for the whole
        // session. Cheap insurance; on a healthy link the first read succeeds.
        delay(50);
        resp = _sendCommandDirect(bapi::MET_GET_STATUS);
    }
    if (!resp.isEmpty()) {
        // Charging-blip debounce (ollitaipale #47). Plus chargers occasionally
        // return a single transient "Waiting for Car"/"Paused" status mid-charge
        // (a pilot/CP blip or the car's negotiation dropping for a moment). Since
        // the status poll is every 10 s, that one anomalous read flapped the
        // charging switch / status entity off for a full 10 s. When the status
        // flips Charging -> not-charging, re-read ONCE immediately: if the
        // confirm says Charging, the blip was transient -> keep the last-good
        // charging status (skip this store). A failed/empty confirm also keeps
        // last-good (never treat a dropped read as a stop). A confirmed
        // not-charging is real -> store the fresh confirm. User-issued stops go
        // through the command path, not this poll, so they are unaffected.
        bool storeStatus = true;
        int newSt  = _statusStOf(resp);
        int prevSt = _statusStOf(_cachedStatusJson);
        if (!wb_poll_guard::statusFieldValid(newSt)) {
            // Never overwrite _cachedStatusJson with a non-status reply (such as
            // a shifted 21-byte {"r":null}), which makes HA render "Code", drops
            // car_connected off, and makes startStopRedundant skip stops (#89).
            storeStatus = false;
            delay(20);
            if (_parserMutex) xSemaphoreTake(_parserMutex, portMAX_DELAY);
            _parser.reset();
            _responseReady = false;
            if (_parserMutex) xSemaphoreGive(_parserMutex);
            _badStatusPolls = wb_poll_guard::afterStatusPoll(_badStatusPolls, false);
            Log.printf("[BLE] Ignoring invalid r_dat reply (%u bytes, missing r.st; streak %u/%u)\n",
                       (unsigned)resp.length(), (unsigned)_badStatusPolls,
                       (unsigned)wb_poll_guard::kMaxBadStatusPolls);
            if (wb_poll_guard::shouldReconnect(_badStatusPolls)) {
                Log.printf("[BLE] %u invalid r_dat replies in a row, reconnecting to resync stream\n",
                           (unsigned)_badStatusPolls);
                _disconnect();
                return;
            }
        } else if (prevSt == 1 && newSt != 1 && _state == State::CONNECTED) {
            delay(50);
            // A second, current reading: a kept late reply is not one (#109).
            String confirm = _readStatusFresh(5000);
            int confSt = _statusStOf(confirm);
            if (confSt == 1 || confirm.isEmpty() || !wb_poll_guard::statusFieldValid(confSt)) {
                storeStatus = false;   // transient blip / dropped or invalid confirm -> hold last-good
                Log.printf("[BLE] status blip suppressed (st %d->%d, confirm=%d) — kept Charging\n",
                           prevSt, newSt, confSt);
            } else {
                resp = confirm;        // confirmed real transition — use freshest read
            }
        }
        if (storeStatus) {
            _badStatusPolls = wb_poll_guard::afterStatusPoll(_badStatusPolls, true);
            // Zentri/original Pulsar omits `cp` — synthesise charge power from the
            // phase currents so every downstream consumer (dashboard, MQTT,
            // charge-interval log) works unchanged (#12). Uses the previous
            // cycle's cached meter for measured voltage, else the nominal setting.
            if (_isZentri)
                wb_zentri::normaliseStatus(resp, (float)_mainsVoltage, _cachedMeterJson);
            // Copper SB / Business firmware names its status fields differently (#20).
            // Self-detecting no-op until the Copper mapping is implemented.
            wb_copper::normaliseStatus(resp, (float)_mainsVoltage, _cachedMeterJson);
            _storeCache(_cachedStatusJson, _seqStatus, resp);
            // r_dat may be where this charger reports its current ceiling (#39);
            // capture it here too so the dashboard (which reads the status object)
            // and the setpoint clamps agree regardless of which response carries it.
            JsonDocument sd;
            if (deserializeJson(sd, resp) == DeserializationError::Ok) {
                _captureMaxAvail(sd["r"]);
                // The charger's user id, which the original Pulsar needs in
                // w_lck (#68). Cheap to keep for every model.
                const uint32_t u = sd["r"]["usid"] | 0u;
                if (u) _lastUsid = u;
            }
        }
    }
    // Energy meter on same cycle — lightweight & useful
    if (_state != State::CONNECTED) return;
    String meter = _pollRead(bapi::MET_GET_METER);
    if (!meter.isEmpty()) {
        // Copper SB reports meter fields under different keys (#20). Self-
        // detecting no-op until the Copper meter mapping is implemented.
        wb_copper::normaliseMeter(meter);
        _storeCache(_cachedMeterJson, _seqMeter, meter);
        // Meter capability (#129): error code 4 = "feature not supported"
        // (no Power Boost / Power Meter accessory). A valid r object means
        // the meter is fitted. Anything else (timeout, transient) leaves
        // the latched value untouched.
        JsonDocument md;
        if (deserializeJson(md, meter) == DeserializationError::Ok) {
            if ((md["error"]["code"] | -1) == 4)      _meterPresent = false;
            else if (md["r"].is<JsonObject>())        _meterPresent = true;
        }
    }
    // Live-session energy feed (solar/grid split, surplus, control mode).
    if (_state != State::CONNECTED) return;
    // #168 experiment: r_lse is the LARGEST periodic BLE payload, and it is the
    // last-in-flight op on every interrupt-watchdog reboot we've captured
    // (breadcrumb q:r_lse, with max_write_ms normal — so it's the multi-fragment
    // RECEIVE, not our write, that correlates). Throttle this read to ~30s (it
    // rode the ~10s status poll). r_lse is only the solar/grid split + control
    // mode — it doesn't need per-status-poll freshness. If the INT_WDT rate
    // drops after this, r_lse receive was the trigger; if not, r_lse is ruled out.
    static const uint32_t LSE_POLL_MS = 30000;
    uint32_t nowMs = millis();
    if (nowMs - _lastLsePoll < LSE_POLL_MS) return;
    _lastLsePoll = nowMs;
    String lse = _pollRead(bapi::MET_GET_LSE);
    if (!lse.isEmpty()) {
        // r_lse carries the Wallbox account user_id — strip it before
        // caching so it can never reach an MQTT topic, the WS feed, or an
        // HTTP consumer. The cache is the single source for all of them.
        JsonDocument d;
        DeserializationError err = deserializeJson(d, lse);
        // Free the raw response now: deserializeJson copies into the document's
        // own pool, so `d` no longer references `lse`. r_lse is the largest
        // periodic BAPI payload; releasing the raw copy before we build the
        // serialized `clean` string means the handler holds at most two copies
        // (parsed doc + one string) instead of three at its peak — easing
        // heap-fragmentation pressure at long uptime (#13 crash was in this
        // read path). Cheap insurance; not a confirmed root cause.
        lse = String();
        if (err == DeserializationError::Ok) {
            wb_lse::cleanDoc(d);   // strip user_id + add the solar/grid split (#10)
            String clean;
            serializeJson(d, clean);
            _storeCache(_cachedLseJson, _seqLse, clean);
        }
    }
}

void WallboxBLE::_pollRealtime() {
    if (_state != State::CONNECTED) return;
    String resp = _pollRead(bapi::MET_GET_REALTIME);
    if (resp.isEmpty() && _state == State::CONNECTED &&
        !wb_bapi_caps::unsupported(bapi::MET_GET_REALTIME)) {
        // One retry on a marginal link, same rationale as _pollStatus (#20).
        delay(50);
        resp = _pollRead(bapi::MET_GET_REALTIME);
    }
    if (wb_bapi_caps::unsupported(bapi::MET_GET_REALTIME)) {
        // No r_sta on this charger (the original Pulsar, #68), so nothing
        // refreshes the lock state after connect. Read r_lck instead, the same
        // read the Wallbox app uses, and keep a minimal realtime record holding
        // just lock_status, so the dashboard, the MQTT lock sensor/switch and
        // chg_lock_state all stay live without each needing a special case.
        _pollLockFallback();
        return;
    }
    if (!resp.isEmpty()) {
        // Validate r_sta shape before updating cache so a shifted/wrong-method
        // reply cannot clobber realtime sensors (#89).
        JsonDocument d;
        if (deserializeJson(d, resp) == DeserializationError::Ok &&
            wb_poll_guard::realtimeFieldsValid(d["r"]["charger_status"].is<int>(),
                                               d["r"]["lock_status"].is<int>())) {
            _storeCache(_cachedRealtimeJson, _seqRealtime, resp);
            // Keep the discrete lock state fresh. r_lck is only read once (in
            // _connect), so the HA "Lock state" entity would freeze at its
            // connect-time value if the user locks/unlocks later — it read 0 at
            // connect and never moved (forum report: lock_status stuck at 0
            // after locking). r_sta.lock_status carries the same 0=unlocked /
            // 1=locked fact and updates every poll, so mirror it here.
            if (d["r"]["lock_status"].is<int>()) {
                _chgLockState = d["r"]["lock_status"].as<int32_t>();
                _noteLockState((int)_chgLockState);  // a held lock unlocked elsewhere (#47)
            }
            _captureMaxAvail(d["r"]);
        } else {
            Log.printf("[BLE] Ignoring invalid r_sta reply (%u bytes, missing charger_status/lock_status)\n",
                       (unsigned)resp.length());
        }
    }
}

// Cache the charger's reported current ceiling (#39) from whichever poll
// response carries it. `max_available_current` (the charger's read-only
// hardware/installation limit) has been seen in both r_dat (status) and r_sta
// (realtime) depending on firmware, so both _pollStatus and _pollRealtime feed
// this. A fixed 32 A envelope capped 40 A USA Pulsar Plus units. Accept the
// cloud-API camelCase spelling as a fallback; -1 stays until first observed, so
// callers (maxCurrentCeiling) fall back to the legacy 32 A.
void WallboxBLE::_captureMaxAvail(JsonVariantConst r) {
    JsonVariantConst mac = r["max_available_current"];
    if (mac.isNull()) mac = r["maxAvailableCurrent"];
    if (!mac.is<int>()) return;
    int v = mac.as<int>();
    if (v >= 6 && v <= 80 && v != _maxAvailCurrent) {
        _maxAvailCurrent = v;
        wb_ceiling::save(v);
        // Re-arm HA discovery so the Max Charging Current number republishes
        // with the real ceiling as its max. Same one-shot as the fw_v_ refresh.
        _discoveryStale = true;
    }
}

void WallboxBLE::_pollSettings() {
    // Six sequential BAPI reads, merged into one JSON. Each one uses a
    // 2-second timeout (vs the default 5s) so the mutex doesn't get held
    // for ~12s in the worst case — user-initiated BAPI commands (web,
    // MQTT) need to be able to slip in between these settings reads
    // without the user perceiving a hang. Settings reads on a healthy
    // link complete in well under 1s.
    static const uint32_t SETTINGS_TIMEOUT_MS = 2000;
    if (_state != State::CONNECTED) return;
    JsonDocument merged;

    String r1 = _pollRead(bapi::MET_GET_AUTOLOCK, "null", SETTINGS_TIMEOUT_MS);
    if (!r1.isEmpty()) {
        JsonDocument d; if (deserializeJson(d, r1) == DeserializationError::Ok) {
            // g_alo returns the lock timeout in seconds as a bare scalar:
            //   {"r": 0}   = auto-lock off
            //   {"r": 60}  = on, lock 60 s after disconnect
            // Older or hypothetical object form {r:{enabled, time}} is kept
            // as a defensive fallback. Confirmed bare-scalar on Pulsar MAX
            // (per benvanmierloo PR #9 + live probe). The HA timeout shows
            // minutes to match the Wallbox app — converted at the BAPI
            // boundary.
            int t = 0;
            if (d["r"].is<JsonObject>()) {
                t = d["r"]["time"] | 0;
                bool en = d["r"]["enabled"].as<bool>() || t > 0;
                merged["autolock"] = en ? 1 : 0;
            } else {
                t = d["r"].as<int>();
                merged["autolock"] = t > 0 ? 1 : 0;
            }
            if (t > 0) {
                int mins = (t + 30) / 60;  // round-to-nearest, clamp >=1
                if (mins < 1) mins = 1;
                _lastAutolockMin = mins;
            }
            merged["autolock_time"] = _lastAutolockMin;
        }
    }
    if (_state != State::CONNECTED) return;

    String r2 = _pollRead("g_ecos", "null", SETTINGS_TIMEOUT_MS);
    if (!r2.isEmpty()) {
        JsonDocument d; if (deserializeJson(d, r2) == DeserializationError::Ok) {
            // Eco-Smart capability latch (#175), same shape as the meter
            // latch above: a valid `r` object means the charger supports
            // Eco-Smart; an error object (e.g. code 4 "not supported") or a
            // non-object `r` means it doesn't. A transient empty read (outer
            // guard) leaves the latched value untouched.
            if (d["r"].is<JsonObject>()) {
                _ecoSmartPresent = true;
                // Map the charger's {ese, esm} to the HA select numbering
                // (0=Off, 1=Full Green, 2=Solar+Grid). The documented Wallbox
                // enum is esm 0 = Eco (grid+solar), 1 = Full Green (#38), so:
                //   ese=0            -> 0 (Off)   — master off, ignore esm
                //   ese=1 & esm==1   -> 1 (Full Green / solar only)
                //   ese=1 & esm==0   -> 2 (Solar + Grid / Eco)
                // Gating on `ese` also fixes the phantom-mode bounce: when off,
                // the charger leaves `esm` pegged at its last value (#29).
                int esE = d["r"]["ese"] | 0;
                int esM = d["r"]["esm"] | 0;
                merged["eco_mode"] = (esE == 0) ? 0 : (esM == 1 ? 1 : 2);
                merged["eco_power"] = d["r"]["esp"] | 100;
                // Stash the raw pair so an MQTT write can rebuild the whole
                // s_ecos object (see lastEcoMode/lastEcoPct in wb_ble.h). Note
                // `esm` is kept raw here, ungated by `ese`: it is the mode to
                // restore when the percentage changes while Eco-Smart is on.
                _lastEcoMode    = esM;
                _lastEcoPct     = d["r"]["esp"] | 100;
                _lastEcoEnabled = esE;
            } else if (d["error"].is<JsonObject>()) {
                _ecoSmartPresent = false;
            }
        }
    }
    if (_state != State::CONNECTED) return;

    String r3 = _pollRead("g_psh", "null", SETTINGS_TIMEOUT_MS);
    if (!r3.isEmpty()) {
        JsonDocument d; if (deserializeJson(d, r3) == DeserializationError::Ok) {
            // dyps may arrive as bool true/false instead of 1/0 on some
            // firmwares (benvanmierloo PR #9). The default-coalesce `| 0`
            // returns 0 on a bool true since ArduinoJson treats them as
            // different types — cast through bool then int to be safe.
            merged["power_sharing"] = d["r"]["dyps"].as<bool>() ? 1 : 0;
            // Stash the companion fields so an MQTT dyps toggle can rebuild the
            // whole s_psh record instead of zeroing them (#181). Only overwrite
            // when the key is present, so a sparse reply can't clobber the cache.
            if (d["r"]["mcpp"].is<int>()) _lastPshMcpp = d["r"]["mcpp"].as<int>();
            if (d["r"]["minI"].is<int>()) _lastPshMinI = d["r"]["minI"].as<int>();
            if (d["r"]["nchg"].is<int>()) _lastPshNchg = d["r"]["nchg"].as<int>();
        }
    }
    if (_state != State::CONNECTED) return;

    String r4 = _pollRead("g_phsw", "null", SETTINGS_TIMEOUT_MS);
    if (!r4.isEmpty()) {
        JsonDocument d; if (deserializeJson(d, r4) == DeserializationError::Ok) {
            merged["phase_switch"] = d["r"]["enabled"].as<bool>() ? 1 : 0;
        }
    }
    if (_state != State::CONNECTED) return;

    String r5 = _pollRead(bapi::MET_GET_TIMEZONE, "null", SETTINGS_TIMEOUT_MS);
    if (!r5.isEmpty()) {
        JsonDocument d; if (deserializeJson(d, r5) == DeserializationError::Ok) {
            const char* tz = d["r"]["timezone"] | "UTC";
            merged["timezone"] = tz;
            wb_tz::setZone(tz);  // schedule days are in this zone (#81)
        }
    }
    if (_state != State::CONNECTED) return;

    // #158: Halo LED — real state via g_halocfg (the getter mate of the
    // s_halocfg we already send on writes; the web UI reads the same
    // command). Payload is {"r":{"bright":0-100,"mode":0|1,"time_s":N}}
    // where `bright` is the ring brightness percentage. The HA "Halo LED"
    // select only exposes four coarse levels (Off/Low/Medium/High, mapped
    // from an int 0-3 in wb_mqtt.cpp), so we bucket the reported brightness
    // into those four buckets so the published state matches the command
    // options. mode/time_s aren't surfaced by the select — the web UI
    // covers the full standby-dim config. Falls back to Medium (2) only if
    // the getter is unsupported/unreadable, preserving the old default.
    bool haloRead = false;
    String r6 = _pollRead(bapi::MET_GET_HALO, "null", SETTINGS_TIMEOUT_MS);
    if (!r6.isEmpty()) {
        JsonDocument d; if (deserializeJson(d, r6) == DeserializationError::Ok) {
            int bright = d["r"]["bright"] | -1;
            if (bright >= 0) {
                int level;
                if (bright == 0)       level = 0;  // Off
                else if (bright <= 33) level = 1;  // Low
                else if (bright <= 66) level = 2;  // Medium
                else                   level = 3;  // High
                merged["halo"] = level;
                haloRead = true;
                // Stash mode/time_s so the MQTT select-write (#174) can replay
                // them; the select only carries brightness. Defaults match the
                // web UI when the charger omits a field.
                _lastHaloMode  = d["r"]["mode"]   | 1;
                _lastHaloTimeS = d["r"]["time_s"] | 10;
            }
        }
    }
    if (!haloRead) merged["halo"] = 2;  // unreadable getter -> keep prior default

    String out;
    serializeJson(merged, out);
    _storeCache(_cachedSettingsJson, _seqSettings, out);
}

void WallboxBLE::_pollNotifications() {
    if (_state != State::CONNECTED) return;
    String resp = _pollRead(bapi::MET_GET_NOTIFS, "null", 3000);
    if (resp.isEmpty()) return;
    JsonDocument d;
    if (deserializeJson(d, resp) != DeserializationError::Ok) return;

    JsonVariantConst arr = d["r"];
    size_t count = arr.is<JsonArrayConst>() ? arr.size() : 0;
    String firstMsg;
    if (count > 0) {
        JsonVariantConst n = arr[0];
        const char* msg = n["message"] | n["msg"] | n["text"] | (const char*)nullptr;
        if (msg) firstMsg = msg;
    }
    JsonDocument out;
    out["count"]  = count;
    out["latest"] = firstMsg;
    out["items"]  = arr;
    String payload;
    serializeJson(out, payload);
    _storeCache(_cachedNotificationsJson, _seqNotifications, payload);
}

// ---- Charge-reminder engine (#127) ----

// "HHMM" (UTC) -> minutes past midnight. Defensive: any malformed input
// folds to 0 (midnight) rather than producing garbage.
static uint16_t _hhmmToMin(const char* hhmm) {
    if (!hhmm || strlen(hhmm) < 4) return 0;
    int h = (hhmm[0] - '0') * 10 + (hhmm[1] - '0');
    int m = (hhmm[2] - '0') * 10 + (hhmm[3] - '0');
    if (h < 0 || h > 23 || m < 0 || m > 59) return 0;
    return (uint16_t)(h * 60 + m);
}

void WallboxBLE::_pollSchedules() {
    if (_state != State::CONNECTED) return;
    SchedSlot tmp[kMaxSchedSlots];
    uint8_t n = 0;

    // Per-slot reads (Path B) are the original Pulsar's only option. A Pulsar
    // Plus on the same Zentri radio (#74) is an array model, so it tries r_schs
    // first and only falls back to per-slot reads if that read times out (its
    // 23-byte MTU makes the long r_schs reply the likeliest thing to fail).
    bool perSlot = isLegacyPulsar();
    if (!perSlot) {
        // Path A — array models (MAX/Plus/Copper/Quasar): one r_schs read
        // returns the whole set. A transient miss (empty/parse-fail) keeps
        // the previous cache rather than clobbering it to "no schedules".
        String resp = _sendCommandDirect(bapi::MET_GET_SCHEDULES, "null", 8000);
        if (resp.isEmpty()) {
            if (!_isZentri) return;
            perSlot = true;              // Zentri-radio Plus: try per-slot reads
        } else {
            JsonDocument d;
            if (deserializeJson(d, resp) != DeserializationError::Ok) return;
            JsonArray arr = d["r"]["schedules"].is<JsonArray>()
                              ? d["r"]["schedules"].as<JsonArray>()
                              : d["r"].as<JsonArray>();
            for (JsonObject s : arr) {
                if (n >= kMaxSchedSlots) break;
                tmp[n].startMin = _hhmmToMin(s["start"] | "0000");
                tmp[n].days     = s["days"] | 0;
                // r_schs reports enabled as integer 1/0, not a JSON bool, so use
                // .as<bool>() (numeric->bool) — `| false` would strict-type a
                // number to the default and read every schedule as disabled.
                tmp[n].enabled  = s["enabled"].as<bool>();
                n++;
            }
        }
    }
    if (perSlot) {
        // Path B — legacy Pulsar (Zentri AMS): r_schs times out on this
        // module, so read fixed slots sequentially (r_sch + bare-int sid)
        // until the charger stops returning a sid. days==0 marks an
        // empty/disabled slot — skipped, but we keep scanning past it.
        // Mirrors loadSchedulesZentri() in the dashboard JS. The days
        // bitmask is already Sunday-first (bit0=Sun), as the engine wants.
        // The original Pulsar has exactly four slots (0-3, #68 snoop); asking
        // for a fifth only earns an error reply every refresh.
        const uint8_t slots = isLegacyPulsar() ? 4 : kMaxSchedSlots;
        for (uint8_t i = 0; i < slots; i++) {
            if (_state != State::CONNECTED) break;
            String resp = _sendCommandDirect(bapi::MET_GET_SCHEDULE, String(i).c_str(), 3000);
            if (resp.isEmpty()) break;
            JsonDocument d;
            if (deserializeJson(d, resp) != DeserializationError::Ok) break;
            if (d["r"]["sid"].isNull()) break;  // past the last slot
            uint8_t days = d["r"]["days"] | 0;
            if (days == 0) continue;            // empty slot
            if (n < kMaxSchedSlots) {
                tmp[n].startMin = _hhmmToMin(d["r"]["start"] | "0000");
                tmp[n].days     = days;
                tmp[n].enabled  = true;         // days!=0 == enabled on Zentri
                n++;
            }
        }
    }

    // Reached only on a successful fetch+parse (both paths early-return on
    // a transient empty/parse failure above, leaving _schedFetched false so
    // the fast retry keeps trying). A valid response with zero schedules is
    // still "fetched" — it switches to the slow cadence.
    _schedFetched = true;
    // Commit under the cache mutex (read by nextScheduledChargeEpoch on
    // the main + AsyncTCP tasks).
    if (_cacheMutex && xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        _schedCount = n;
        for (uint8_t i = 0; i < n; i++) _schedSlots[i] = tmp[i];
        xSemaphoreGive(_cacheMutex);
    }
}

uint32_t WallboxBLE::nextScheduledChargeEpoch() {
    time_t now = time(nullptr);
    if (now < 1700000000) return 0;  // NTP not synced yet — can't compute
    // Snapshot the slot cache, then compute lock-free.
    SchedSlot slots[kMaxSchedSlots];
    uint8_t n = 0;
    if (_cacheMutex && xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        n = _schedCount;
        for (uint8_t i = 0; i < n; i++) slots[i] = _schedSlots[i];
        xSemaphoreGive(_cacheMutex);
    } else {
        return 0;
    }
    if (n == 0) return 0;

    // A slot fires at its `start` (UTC time of day) on every instant whose
    // charger-LOCAL weekday is set in `days` (bit0=Sun) — e.g. "Wed 00:01"
    // in CET is stored as start 23:01 UTC with the Wednesday bit, and fires
    // on Tuesday 23:01 UTC (#81). So walk the UTC days ahead, place `start`
    // on each, and test the local weekday of that instant. wb_tz falls back
    // to UTC when the charger's zone is unknown (the pre-#81 behaviour).
    // Look two weeks ahead, not one: when the UTC offset grows (spring DST),
    // `start` can miss one local weekday for a week, so a single-day slot's
    // next occurrence can be up to 13 days away.
    const time_t minuteNow = now - (now % 60);  // a slot this minute counts
    const time_t utcDay = now - (now % 86400);
    time_t best = 0;
    for (uint8_t i = 0; i < n; i++) {
        if (!slots[i].enabled || !slots[i].days) continue;
        for (int k = 0; k < 14; k++) {
            time_t t = utcDay + (time_t)k * 86400 + (time_t)slots[i].startMin * 60;
            if (t < minuteNow) continue;
            if (best && t >= best) break;  // later days can't beat it
            struct tm lt;
            wb_tz::localTime(t, &lt);
            if (slots[i].days & (1 << lt.tm_wday)) { best = t; break; }
        }
    }
    return (uint32_t)best;
}

bool WallboxBLE::carConnected() {
    return carConnectedState() == wb_car_state::Plug::Plugged;
}

wb_car_state::Plug WallboxBLE::carConnectedState() {
    String s; uint32_t seq;
    copyCachedStatus(s, seq);
    if (s.isEmpty()) return wb_car_state::Plug::Unknown;
    JsonDocument d;
    if (deserializeJson(d, s) != DeserializationError::Ok) return wb_car_state::Plug::Unknown;
    int st = d["r"]["st"] | -1;
    int cs = -1;
    String rt; copyCachedRealtime(rt, seq);
    if (!rt.isEmpty()) {
        JsonDocument rd;
        if (deserializeJson(rd, rt) == DeserializationError::Ok)
            cs = rd["r"]["charger_status"] | -1;
    }
    return wb_car_state::fromStatus(st, carConnectedFromCodes(st, cs, isLegacyPulsar()));
}

bool WallboxBLE::carConnectedFromCodes(int st, int cs, bool legacyPulsar) {
    if (legacyPulsar) {
        // The original Pulsar uses its own st enum (0 ready/no car, 1 charging,
        // 2 connected, 3 waiting, 4 paused session). st 6 = locked, both with
        // and without a car (#68), so plug state is unknown while locked and
        // reads as not connected. Keyed on the product, not the Zentri radio:
        // a Pulsar Plus on that radio (#74) uses the MAX/Plus set below.
        return st >= 1 && st <= 4;
    }
    // MAX/Plus r_dat.st codes where a car is physically plugged in. 15 is OCPP
    // "Finishing": the session ended but the cable is still in (OCPP 1.6
    // connector state); a backend schedule change showed a plugged-in car as
    // unplugged until it was added (#74).
    bool connected = (st == 1 || st == 2 || st == 3 || st == 4 || st == 5 ||
                      st == 8 || st == 10 || st == 11 || st == 12 || st == 13 ||
                      st == 15 || st == 18);
    // Locked (st 6) carries no plug info: Wallbox folds locked/no-car and
    // locked/car into the same code. STOPGAP: r_sta.charger_status 19 has been
    // observed when locked WITH a car (unverified for locked without one).
    if (st == 6 && cs == 19) connected = true;
    return connected;
}

// Is the charger ACTIVELY charging right now? Reads the cached r_dat.st
// (== 1 = Charging), falling back to r_sta.charger_status == 1. Used by the
// Resume action to decide whether the defensive Stop prefix is needed — a
// hard Stop is only required (and only safe) when actually charging; sending
// it while merely paused/waiting can fault the charger (#resume / error 114).
bool WallboxBLE::isCharging() {
    String s; uint32_t seq;
    copyCachedStatus(s, seq);
    if (!s.isEmpty()) {
        JsonDocument d;
        if (deserializeJson(d, s) == DeserializationError::Ok &&
            (d["r"]["st"] | -1) == 1) return true;
    }
    String rt; copyCachedRealtime(rt, seq);
    if (!rt.isEmpty()) {
        JsonDocument rd;
        if (deserializeJson(rd, rt) == DeserializationError::Ok &&
            (rd["r"]["charger_status"] | -1) == 1) return true;
    }
    return false;
}

bool WallboxBLE::schedulePaused() {
    // Manual override active (schedules / Eco-Smart suspended). Authoritative
    // signal is r_lse.control_mode == 1 (0 = automatic); model-agnostic. Fall
    // back to r_dat.gen != 0 ONLY for chargers without control_mode (Zentri /
    // original Pulsar) — on the MAX Pro `gen` is accumulated green energy, NOT
    // an override flag (which is why reading gen made the reminder false-ON
    // during solar charging).
    String lse; uint32_t lseSeq = 0;
    copyCachedLse(lse, lseSeq);
    if (!lse.isEmpty()) {
        JsonDocument ld;
        if (deserializeJson(ld, lse) == DeserializationError::Ok) {
            int cmode = ld["r"]["control_mode"] | -1;
            if (cmode >= 0) return cmode == 1;
        }
    }
    String stj; uint32_t sSeq = 0;
    copyCachedStatus(stj, sSeq);
    if (!stj.isEmpty()) {
        JsonDocument sd;
        if (deserializeJson(sd, stj) == DeserializationError::Ok)
            return (sd["r"]["gen"] | 0) != 0;
    }
    return false;
}

bool WallboxBLE::isPlusCommandFamily() const {
    // Original Pulsar (Zentri radio, no fw_v_ project): the Wallbox app stops
    // with w_cha par=0 and starts with par=1; par=2 is rejected with error 5
    // (HCI snoop, #68).
    if (isLegacyPulsar()) return true;
    // Product identity from the charger's own chg_project self-report — the
    // same source the HA device card uses. A Pulsar Plus reports par=0 stop
    // semantics regardless of whether it rides the Max single-char transport.
    const String m = inferredModel();   // "plus"/"max"/... from _chgProject, "" if unread
    if (m.length())
        return m == "plus" || m == "copper" || m == "quasar" || m == "quasar2";
    return configMgr.isPlusFamily();    // project not read yet → configured model
}

bool WallboxBLE::startStopRedundant(bool wantStart) {
    // A "start" while already charging, or a "stop" while already stopped, is a
    // redundant w_cha write. Harmless on most chargers, but some (e.g. Pulsar
    // Plus USA fw) treat w_cha as a TOGGLE and flip the state the wrong way on a
    // redundant write. Skipping it makes start/stop idempotent for every surface
    // (HA switch, HomeKit, dashboard, MQTT). (#23)
    // A stop at st 2 (session open, car full) is NOT redundant (#112).
    return wb_start_stop::redundant(wantStart, isCharging(), _cachedStatusCode(),
                                    isLegacyPulsar());
}

int WallboxBLE::_cachedStatusCode() {
    String s; uint32_t seq;
    copyCachedStatus(s, seq);
    if (s.isEmpty()) return -1;
    JsonDocument d;
    if (deserializeJson(d, s) != DeserializationError::Ok) return -1;
    return d["r"]["st"] | -1;
}

bool WallboxBLE::plugReminderActive(uint32_t leadMinutes) {
    if (leadMinutes == 0) return false;     // feature disabled
    // Only nudge once the charger has said the cable is out: plugged in needs
    // no nudge, and before the first status poll the plug state is unknown.
    if (carConnectedState() != wb_car_state::Plug::Unplugged) return false;
    uint32_t next = nextScheduledChargeEpoch();
    if (next == 0) return false;            // no schedule / NTP not ready
    uint32_t now = (uint32_t)time(nullptr);
    return (next > now) && (next - now <= leadMinutes * 60);
}

void WallboxBLE::copyCachedStatus(String& out, uint32_t& seq) {
    if (!_cacheMutex) { out = ""; seq = 0; return; }
    if (xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = _cachedStatusJson; seq = _seqStatus;
        xSemaphoreGive(_cacheMutex);
    } else { out = ""; seq = 0; }
}
void WallboxBLE::copyCachedRealtime(String& out, uint32_t& seq) {
    if (!_cacheMutex) { out = ""; seq = 0; return; }
    if (xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = _cachedRealtimeJson; seq = _seqRealtime;
        xSemaphoreGive(_cacheMutex);
    } else { out = ""; seq = 0; }
}
void WallboxBLE::copyCachedMeter(String& out, uint32_t& seq) {
    if (!_cacheMutex) { out = ""; seq = 0; return; }
    if (xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = _cachedMeterJson; seq = _seqMeter;
        xSemaphoreGive(_cacheMutex);
    } else { out = ""; seq = 0; }
}
void WallboxBLE::copyCachedLse(String& out, uint32_t& seq) {
    if (!_cacheMutex) { out = ""; seq = 0; return; }
    if (xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = _cachedLseJson; seq = _seqLse;
        xSemaphoreGive(_cacheMutex);
    } else { out = ""; seq = 0; }
}
void WallboxBLE::copyGattTopology(String& out) {
    if (!_cacheMutex) { out = _gattTopology; return; }
    if (xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = _gattTopology;
        xSemaphoreGive(_cacheMutex);
    } else { out = ""; }
}
void WallboxBLE::copyCachedSettings(String& out, uint32_t& seq) {
    if (!_cacheMutex) { out = ""; seq = 0; return; }
    if (xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = _cachedSettingsJson; seq = _seqSettings;
        xSemaphoreGive(_cacheMutex);
    } else { out = ""; seq = 0; }
}
void WallboxBLE::copyCachedNotifications(String& out, uint32_t& seq) {
    if (!_cacheMutex) { out = ""; seq = 0; return; }
    if (xSemaphoreTake(_cacheMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = _cachedNotificationsJson; seq = _seqNotifications;
        xSemaphoreGive(_cacheMutex);
    } else { out = ""; seq = 0; }
}

String WallboxBLE::lockPar(bool lock) const {
    String par = lock ? "1" : "0";
    if (isLegacyPulsar() && _lastUsid) par += ",\"usid\":" + String(_lastUsid);
    return par;
}

// Periodic reads go through here: skips a read this charger has proven it
// doesn't support, and feeds every reply to the tracker (wb_bapi_caps).
String WallboxBLE::_pollRead(const char* met, const char* par, uint32_t timeoutMs) {
    if (wb_bapi_caps::shouldSkip(met)) return String();
    String r = _sendCommandDirect(met, par, timeoutMs);
    wb_bapi_caps::record(met, r);
    return r;
}

// The lock state read straight from the charger, or -1.
int WallboxBLE::_readLockNow() {
    return wb_lock_verify::lockOf(_sendCommandDirect(bapi::MET_GET_LOCK_STATE, "null", 2000));
}

// Wait up to kVerifyMs for r_lck to reach `want`. Returns the last state read.
int WallboxBLE::_awaitLock(int want) {
    int now = -1;
    const uint32_t t0 = millis();
    do {
        vTaskDelay(pdMS_TO_TICKS(wb_lock_verify::kPollMs));
        now = _readLockNow();
        if (now == want) break;
    } while (millis() - t0 < wb_lock_verify::kVerifyMs && _state == State::CONNECTED);
    return now;
}

int WallboxBLE::_readAutolockNow() {
    return wb_lock_verify::autolockOf(_sendCommandDirect(bapi::MET_GET_AUTOLOCK, "null", 2000));
}

void WallboxBLE::_setAutolock(int secs) {
    _sendCommandDirect(bapi::MET_SET_AUTOLOCK, String(secs).c_str(), 3000);
}

// Put back the user's auto-lock setting after a hold (wb_lock_hold.h). Turning
// auto-lock off also unlocks, so this is the unlock for a held lock.
void WallboxBLE::_releaseLockHold(const char* why) {
    const int orig = wb_lock_hold::heldOriginal();
    if (orig < 0) return;
    Log.printf("[BLE] lock hold released (%s): auto-lock back to %d s (#47)\n", why, orig);
    if (orig > 0) _setAutolock(0);  // the on -> off step is what unlocks
    _setAutolock(orig);
    wb_lock_hold::clear();
}

// Any lock state the gateway reads: a held lock that is now unlocked (app,
// RFID) gets its auto-lock put back, or the charger would re-lock itself.
void WallboxBLE::_noteLockState(int lock) {
    if (lock == 0 && wb_lock_hold::heldOriginal() >= 0) _releaseLockHold("unlocked elsewhere");
}

String WallboxBLE::_sendLockVerified(const char* par, uint32_t timeoutMs) {
    const int want = wb_lock_verify::wantedOf(par);
    if (want < 0 || isLegacyPulsar()) return _sendCommandDirect(bapi::MET_LOCK, par, timeoutMs);

    // Unlocking a lock the gateway holds through auto-lock: restoring the
    // user's auto-lock setting is the unlock.
    if (want == 0 && wb_lock_hold::heldOriginal() >= 0) {
        String resp = _sendCommandDirect(bapi::MET_LOCK, par, timeoutMs);
        _releaseLockHold("unlock");
        const int now = _awaitLock(0);
        if (now == 0 || now == 1) _chgLockState = now;
        Log.printf("[BLE] unlock %s (r_lck %d)\n", now == 0 ? "applied" : "NOT applied", now);
        return resp;
    }

#ifdef WB_LOCK_TEST_SIMULATE_PLUS
    // Test builds only: act like a Plus that ignores a lock while auto-lock is
    // off, to exercise the hold path on a charger that locks normally.
    String resp = (want == 1) ? String("{\"r\":null}") : _sendCommandDirect(bapi::MET_LOCK, par, timeoutMs);
#else
    String resp = _sendCommandDirect(bapi::MET_LOCK, par, timeoutMs);
#endif
    if (resp.isEmpty()) return resp;
    int now = _awaitLock(want);

    if (now != want && want == 0) {
        // Ignored unlock: take auto-lock through ON and back to the user's
        // setting; the ON -> OFF step is what unlocks (measured on a MAX).
        const int orig = _readAutolockNow();
        if (orig >= 0) {
            const wb_lock_verify::Toggle t = wb_lock_verify::unlockToggle(orig);
            Log.printf("[BLE] unlock ignored (r_lck %d), toggling auto-lock %d -> %d -> %d s (#47)\n",
                       now, orig, t.first, t.second);
            _setAutolock(t.first);
            vTaskDelay(pdMS_TO_TICKS(wb_lock_verify::kToggleGapMs));
            _setAutolock(t.second);
            now = _awaitLock(0);
        }
    } else if (now != want && want == 1) {
        // Ignored lock: some Pulsar Plus firmware only locks while auto-lock is
        // on, and turning it off unlocks. Hold the lock with auto-lock on and
        // remember the user's setting, to put back on unlock.
        const int orig = _readAutolockNow();
        if (orig == 0) {
            Log.printf("[BLE] lock ignored, holding it with auto-lock %d s (#47)\n", wb_lock_hold::kHoldSecs);
            _setAutolock(wb_lock_hold::kHoldSecs);
            vTaskDelay(pdMS_TO_TICKS(wb_lock_verify::kToggleGapMs));
            _sendCommandDirect(bapi::MET_LOCK, par, timeoutMs);
            now = _awaitLock(1);
            if (now == 1) {
                wb_lock_hold::markHeld(orig);
            } else {
                _setAutolock(orig);  // didn't help: put the user's setting back
            }
        }
    }
    if (now == 0 || now == 1) _chgLockState = now;
    Log.printf("[BLE] %s %s (r_lck %d)\n", want ? "lock" : "unlock",
               now == want ? "applied" : "NOT applied", now);
    return resp;
}

void WallboxBLE::_pollLockFallback() {
    if (_state != State::CONNECTED) return;
    String r = _pollRead(bapi::MET_GET_LOCK_STATE, "null", 2000);
    if (r.isEmpty()) return;
    JsonDocument d;
    if (deserializeJson(d, r) != DeserializationError::Ok || !d["r"].is<int>()) return;
    const int lock = d["r"].as<int>();
    const bool changed = (lock != (int)_chgLockState);
    _chgLockState = lock;
    _noteLockState(lock);
    String cached; uint32_t seq;
    copyCachedRealtime(cached, seq);
    const bool needCeiling = _maxAvailCurrent >= 6 && cached.indexOf("max_available_current") < 0;
    if (changed || needCeiling || cached.indexOf("lock_status") < 0) {
        JsonDocument rt;
        rt["r"]["lock_status"] = lock;
        // The r_fsI current limit read at connect, in the field the
        // integration, add-on and dashboard already take the ceiling from.
        if (_maxAvailCurrent >= 6) rt["r"]["max_available_current"] = _maxAvailCurrent;
        String out;
        serializeJson(rt, out);
        _storeCache(_cachedRealtimeJson, _seqRealtime, out);
    }
}
