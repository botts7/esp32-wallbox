#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <memory>  // shared_ptr for BAPI response drain (task #104 phase 3)
#include "bapi.h"
#include "wb_car_state.h"
#include "wb_reply_lag.h"

// Wallbox BLE connection manager.
// Handles connect/reconnect, BAPI framing, PIN auth, notifications.
// Includes WiFi coexistence, keepalive, and smart reconnect.

class WallboxBLE {
public:
    enum class State {
        DISCONNECTED,
        CONNECTING,
        AUTHENTICATING,
        CONNECTED,
        ERROR
    };

    void begin(const char* addr);
    void loop();

    // Send a BAPI command (blocking, up to timeoutMs)
    String sendCommand(const char* met, const char* par = "null", uint32_t timeoutMs = 5000);

    // Non-blocking: queue a command
    void queueCommand(const char* met, const char* par = "null");

    // 2.7.0 async request queue (in-progress, see docs/plans/
    // 2.7.0-api-command-async.md). Public-section ReplyMode + BleReq
    // because `enqueueRequest` references them in default args.
    enum class ReplyMode : uint8_t {
        FIRE_AND_FORGET = 0,   // discard response
        WAKE_WAITER     = 1,   // xTaskNotify the originating task
        MQTT_PUBLISH    = 2,   // queue response for main task to publish
        WAKE_AND_MQTT   = 3,   // both — used by /api/command short-wait
                               // so a handler that times out (202) still
                               // has its response delivered to the
                               // wallbox/response/<met> topic for the
                               // client to pick up out-of-band
    };
    // Enqueues a BAPI request on the BLE task's internal queue and
    // returns immediately with the assigned request id (0 = queue
    // full or not yet initialised). The BLE task drains at ~50 Hz
    // and runs each request through sendCommand internally; the
    // response is stored in the RAM map (see tryFetchResponse).
    uint32_t enqueueRequest(const char* met,
                            const char* par = "null",
                            ReplyMode replyMode = ReplyMode::FIRE_AND_FORGET,
                            TaskHandle_t waiter = nullptr,
                            uint32_t bapiTimeoutMs = 0);

    // 2.7.0 step 3 — fetch a previously-enqueued request's response
    // by its assigned id. Returns true and fills `out` if the
    // response is available; false if the request hasn't completed
    // yet, or its entry has been FIFO-evicted from the small map
    // (cap kResponseMapSize). Callers race the map: poll, sleep,
    // poll again — or use xTaskNotifyWait (step 4) for the active
    // wake path.
    bool tryFetchResponse(uint32_t reqId, String& out);
    static const uint8_t kResponseMapSize = 4;

    // 2.7.0 step 5 — drain pending MQTT-publish responses queued by
    // the BLE-task drain when a request's replyMode was MQTT_PUBLISH.
    // Returns true and fills out_met + out_json if a publish is
    // pending; false if the queue is empty. Main task calls this in
    // its existing publishCached*IfNew block and publishes via
    // PubSubClient (which is not thread-safe — must stay on main
    // task). Same defer-via-queue pattern as _storeCache.
    bool drainPendingResponsePub(String& out_met, String& out_json);
    static const uint8_t kPendingPubSize = 4;

    // Step 9 hardening: snapshot of the next-to-be-issued request id.
    // /api/command_status uses this to distinguish "future id, never
    // issued" (410 Gone) from "could plausibly still be in flight" (202
    // pending) for an id that's already left the small response map.
    // Atomic load to match the atomic_fetch_add in enqueueRequest.
    uint32_t peekNextReqId() const {
        return __atomic_load_n(&_nextReqId, __ATOMIC_RELAXED);
    }

    // State
    State state() const { return _state; }
    bool isConnected() const { return _state == State::CONNECTED; }
    const char* stateStr() const;

    // Gate the pending-MQTT-publish ring: the BLE task only queues a response
    // for MQTT publishing when this is true (main sets it from the MQTT
    // connection state). Without it, on-demand /api/command passthroughs pile
    // into a ring nobody drains when MQTT is disabled / no broker configured
    // (HACS-integration-only setups) — filling it and logging "ring full,
    // dropping" on every poll forever (#25).
    void setMqttPubEnabled(bool en) { _mqttPubEnabled = en; }

    // Temporarily release BLE so the official app can connect
    void pause(uint32_t ms);
    bool isPaused() const { return _pausedUntil > millis(); }
    uint32_t pauseRemainingMs() const { return _pausedUntil > millis() ? _pausedUntil - millis() : 0; }

    // PIN
    void setPin(const char* pin) { _pin = pin; }
    bool pinRequired() const { return _pinRequired; }
    uint32_t blePasskey() const { return _pin.isEmpty() ? 0 : (uint32_t)_pin.toInt(); }

    // UUID override (single-char mode: write+notify on the same characteristic — Pulsar MAX)
    void setUUIDs(const char* svc, const char* chr) { _svcUUID = svc; _chrUUID = chr; _txChrUUID = ""; }
    // Dual-char mode (Pulsar Plus etc.): write on chr, notify on txChr.
    void setUUIDs(const char* svc, const char* chr, const char* txChr) {
        _svcUUID = svc; _chrUUID = chr; _txChrUUID = (txChr && *txChr) ? txChr : "";
    }

    // Charger model — drives auth model + keepalive choice.
    // Plus-family ("plus", "copper", "quasar", "quasar2") all share the
    // Nordic-UART-style dual-char protocol per jagheterfredrik/wallbox-ble
    // and -mqtt-bridge: no BAPI PIN, `r_dat` keepalive, Plus 0-18 status enum.
    void setChargerModel(const char* m) { _chargerModel = (m && *m) ? m : "max"; }
    // Nominal mains voltage (V) for deriving charge power from phase currents
    // on chargers that don't report `cp` (Zentri/original Pulsar, #12).
    void setMainsVoltage(uint32_t v) { _mainsVoltage = (v >= 50 && v <= 500) ? v : 230; }
    bool isPlus() const {
        return _chargerModel == "plus" || _chargerModel == "copper"
            || _chargerModel == "quasar" || _chargerModel == "quasar2";
    }
    // True once a Zentri TruConnect module (original no-WiFi Pulsar) is
    // detected on connect (#12). The UI uses this to read schedules via the
    // per-sid r_sch method (this firmware's r_schs times out) and show them
    // view-only.
    bool isZentri() const { return _isZentri; }

    // The Zentri radio is a transport, not a product: original (no-WiFi)
    // Pulsars use it, and so do some Pulsar Plus units (prj08-pulsar-plus on
    // 6.7.x, #74). Product behaviour (status codes, stop parameter, lock usid,
    // per-slot schedules) must follow the charger, not the radio. An original
    // Pulsar answers fw_v_ with a bare number and no project ("p"); a Plus
    // reports its project. So: Zentri radio + no project = original Pulsar.
    // Until fw_v_ has been read this reads true on any Zentri radio, which is
    // the pre-#74 behaviour.
    bool isLegacyPulsar() const { return _isZentri && _chgProject.length() == 0; }

    // w_lck parameter for this charger. The original Pulsar ignores w_lck
    // (ACKs {"r":null}, no change) unless it carries the user id the charger
    // reports as r_dat.usid; the Wallbox app sends
    //   {"met":"w_lck","par":0,"usid":<user id>,"id":n}   (HCI snoop, #68).
    // buildCmd splices par verbatim, so appending the key yields that frame.
    String lockPar(bool lock) const;

    // Is a car plugged in, from r_dat.st and r_sta.charger_status? The single
    // rule behind carConnected() and the MQTT car_connected topic.
    static bool carConnectedFromCodes(int st, int chargerStatus, bool legacyPulsar);

    // Power-meter capability (#129). False once the charger reports the
    // power-meter read (r_dca) as unsupported — BAPI error code 4 — i.e.
    // no Power Boost / Power Meter accessory fitted (e.g. the original
    // Pulsar). Surfaces drive grid/solar field visibility off this so a
    // meter-less charger doesn't show empty Grid/House values. Defaults
    // true so a metered charger shows immediately; flips false after the
    // first r_dca "not supported" response.
    bool meterPresent() const { return _meterPresent; }

    // Eco-Smart capability (#175). True once the charger returns a valid
    // g_ecos (Eco-Smart settings) object — i.e. it supports the solar/green
    // charging modes. False on a model that errors/omits g_ecos (Zentri /
    // original Pulsar, or a model without solar). The Add-on reads this to
    // grey out the resume-eco / solar-native pickers precisely, instead of
    // proxying off meterPresent(). Defaults false; latched after the first
    // definitive g_ecos read.
    bool ecoSmartPresent() const { return _ecoSmartPresent; }

    // ---- Charge-reminder engine (#127) ----
    // Computed from the charger's own schedules (fetched on a slow
    // cadence by _pollSchedules on the BLE task) plus NTP UTC time.
    // "Build once, consume many": /api/status, the gateway dashboard,
    // MQTT (publishGatewayInfo), the HA Integration, and the Add-on all
    // read these — none re-derive them.
    //
    // nextScheduledChargeEpoch(): UTC epoch of the soonest *enabled*
    // schedule start, or 0 when there are no enabled schedules or NTP
    // hasn't synced yet. Schedule days are matched against the charger's
    // local weekday (wb_tz, #81). Cheap + thread-safe (snapshots the slot cache
    // under _cacheMutex, then computes lock-free).
    uint32_t nextScheduledChargeEpoch();
    // carConnected(): reflects the cached r_dat status code using the
    // same plugged-in code set as WallboxMQTT::publishCarConnected.
    // false while the plug state is still unknown (no r_dat yet).
    bool carConnected();
    // carConnectedState(): plugged / unplugged, or Unknown before the first
    // status poll after boot or a reconnect (wb_car_state.h).
    wb_car_state::Plug carConnectedState();
    // isCharging(): true only when actively charging (cached r_dat.st == 1,
    // or r_sta.charger_status == 1). Lets Resume skip its defensive hard-Stop
    // when the charger is merely paused/waiting (error-114 fix).
    bool isCharging();
    // schedulePaused(): manual override active (schedules / Eco-Smart suspended,
    // the Wallbox app's "Resume" state). Authoritative signal is
    // r_lse.control_mode == 1; falls back to r_dat.gen != 0 ONLY for chargers
    // without control_mode (Zentri) — on the MAX Pro gen is green energy, not a
    // flag. Single source of truth for /api/status + the gateway MQTT payload.
    bool schedulePaused();
    // startStopRedundant(): true if a start/stop command is a no-op given the
    // current cached charging state (start while already charging, or stop while
    // already stopped; a stop at st 2, car full, is not redundant, #112). Used to make start/stop idempotent so a redundant w_cha
    // write can't flip the state on chargers that treat it as a toggle (#23).
    bool startStopRedundant(bool wantStart);
    // plugReminderActive(): true when a charge is due within leadMinutes
    // and the car is NOT plugged in. 0 leadMinutes disables the feature.
    bool plugReminderActive(uint32_t leadMinutes);

    // Responses
    String lastResponse() const { return _lastResponse; }
    using ResponseCallback = void (*)(const String& json);
    void onResponse(ResponseCallback cb) { _responseCb = cb; }

    // Yield callback — called during BLE wait so web server stays responsive
    using YieldCallback = void (*)();
    void onYield(YieldCallback cb) { _yieldCb = cb; }

    // Phase-2 polling — cadence setters (defaults match rc15 config).
    // Main task calls these from setup() with the user's config values.
    void setStatusPollMs(uint32_t ms)   { if (ms >= 1000) _statusPollMs = ms; }
    void setRealtimePollMs(uint32_t ms) { if (ms >= 1000) _realtimePollMs = ms; }

    // Nudge the BLE task to run _pollRealtime + _pollSettings ahead of
    // its regular cadence. `delayMs` is the minimum wait before the
    // re-poll fires — the BAPI write returns as soon as the charger
    // acknowledges receipt, but the charger's internal state machine
    // can take another 100-500 ms to actually apply the change. A
    // re-poll fired immediately can hit that window, read the OLD
    // value, and undo an optimistic publish (the user-visible
    // "sometimes it bounces, sometimes it doesn't" symptom). 500 ms
    // is a safe default — long enough to clear typical apply latency
    // without making the UI feel laggy.
    void requestSettingsRepoll(uint32_t delayMs = 500) {
        // Position _lastRealtimePoll so the BLE task's
        //   now - _lastRealtimePoll >= _realtimePollMs
        // becomes true exactly `delayMs` from now.
        uint32_t now = millis();
        uint32_t target = (now + delayMs > _realtimePollMs)
                            ? (now + delayMs - _realtimePollMs) : 0;
        _lastRealtimePoll = target;
    }

    // Phase-2 polling — thread-safe copy-out accessors. Each one
    // copies the latest cached value plus its seq counter; main task
    // compares to its remembered "last published" seq and only
    // re-publishes when seq has advanced.
    void copyCachedStatus(String& out, uint32_t& seq);
    void copyCachedRealtime(String& out, uint32_t& seq);
    void copyCachedMeter(String& out, uint32_t& seq);
    void copyCachedSettings(String& out, uint32_t& seq);
    void copyCachedNotifications(String& out, uint32_t& seq);
    void copyCachedLse(String& out, uint32_t& seq);
    // GATT topology captured at the last connect (services + chars +
    // properties), for the self-serve Compatibility Report so users can
    // map a new charger without nRF Connect.
    void copyGattTopology(String& out);

    // Stats
    uint32_t txCount() const { return _txCount; }
    uint32_t rxCount() const { return _rxCount; }
    // #168 instrumentation — worst-case BLE-op timings. A writeValue that
    // stalls under a marginal link is the suspected core-0-starvation trigger;
    // surfaced on /api/diag/runtime so the worst case is visible even after the
    // in-RAM log ring has wrapped (and it survives, since it's a live read).
    uint32_t bleMaxWriteMs() const { return _maxWriteMs; }
    uint32_t bleMaxRoundTripMs() const { return _maxRoundTripMs; }
    // #109: how many requests late the charger's replies are (0 = in step),
    // and how many readings were served from a late reply.
    int replyLag() const { return _replyLagOffset; }
    uint32_t replyStaleTotal() const { return _replyStaleTotal; }
    uint32_t replyLateUsed() const { return _replyLateUsed; }
    uint32_t replyLagEpisodes() const { return _replyLagEpisodes; }
    int rssi() const;
    int scanRSSI() const { return _scanRSSI; }
    uint32_t lastActivityAge() const { return millis() - _lastActivityTime; }

    // Device info (from GATT 0x180A Device Information service)
    String deviceManufacturer() const { return _devMfg; }
    String deviceModel() const { return _devModel; }
    String deviceFirmware() const { return _devFw; }
    String deviceName() const { return _devName; }

    // Charger-reported identity (read post-connect via BAPI r_sn_ / g_mac)
    String chargerSerial() const { return _chgSerial; }
    String chargerMac() const { return _chgMac; }
    // Grounding status (r_wel) — universal safety diagnostic.
    // Empty if not yet polled / not supported on this firmware.
    String chargerGrounding() const { return _chgGrounding; }

    // Charger application firmware (fw_v_.s) — the version Wallbox app
    // shows the user (e.g. "6.11.16" on MAX, "6.7.38" on Plus). This is
    // distinct from deviceFirmware() which is the BLE module's firmware.
    String chargerAppFirmware() const { return _chgAppFw; }

    // True iff fw_v_ has been read and HA discovery should be
    // re-published so the device's sw_version reflects the real charger
    // firmware instead of the WB_VERSION fallback. Cleared by the main
    // loop after it triggers the re-publish.
    bool discoveryStale() const { return _discoveryStale; }
    void clearDiscoveryStale() { _discoveryStale = false; }
    // Charger project name (fw_v_.p, e.g. "prj15-pulsar-max"). Source of
    // truth for charger model — preferred over the user-config dropdown.
    String chargerProject() const { return _chgProject; }
    // Total number of charging sessions recorded on the charger (r_ses.size).
    // Read at BLE init + refreshed on the slow settings-poll cadence.
    // -1 = not yet read / unsupported.
    int32_t chargerSessionCount() const { return _chgSessionCount; }

    // Power Boost current limit (r_hsh) — the household-meter-tied
    // dynamic current cap. Returns the configured value as an integer
    // (amps on observed chargers). -1 = not yet read / unsupported.
    int32_t chargerPowerBoost() const { return _chgPowerBoost; }

    // Discrete lock status (r_lck) — 0 = unlocked, 1 = locked, -1 = unread.
    // Same data as r_sta.lock_status but exposed as a dedicated read
    // for cleaner HA lock-entity wiring.
    int32_t chargerLockState() const { return _chgLockState; }

    // Charger-reported hardware/installation current ceiling (#39), from
    // r_dat.max_available_current. Raw value is -1 until first observed;
    // maxCurrentCeiling() returns the effective upper clamp for setpoints,
    // falling back to the legacy 32 A when the charger doesn't report one.
    int32_t maxAvailableCurrent() const { return _maxAvailCurrent; }
    int     maxCurrentCeiling()   const { return _maxAvailCurrent >= 6 ? _maxAvailCurrent : 32; }

    // Charger-side network status (gnsta) — IP/gateway/DNS/SSID/RSSI
    // as the charger sees them. Distinct from the gateway's own WiFi
    // (the ESP32 connects to user's WiFi; the charger connects to its
    // OWN WiFi for cloud / OCPP / firmware updates). Returns the
    // first network entry as a stringified summary.
    String chargerNetworkSsid() const { return _chgNetSsid; }
    String chargerNetworkIp()   const { return _chgNetIp; }
    // gnsta returns a 0-100 quality percentage in the `signal` field
    // (no `rssi`/dBm field on Pulsar MAX). Surfaced as a percent.
    int    chargerNetworkSignal() const { return _chgNetSignal; }

    // Best-effort mapping from fw_v_.p to our internal model key
    // (max/plus/copper/quasar/quasar2). Empty when fw_v_ hasn't been
    // read yet or the project string doesn't match a known prefix.
    // Read-only — does NOT update cfg.chargerModel (a wrong user
    // config would have prevented BLE from connecting in the first
    // place, so a mismatch at this point is informational, not load-
    // bearing). Used by /info to surface "your config vs what the
    // charger says" for the user to manually reconcile.
    String inferredModel() const {
        if (_chgProject.length() == 0) return "";
        // Lowercase strstr-style match — projects observed so far:
        //   "prj15-pulsar-max" (MAX, confirmed)
        //   pulsar-plus / copper / quasar / quasar2 expected to follow
        //   the same pattern based on jagheterfredrik's project list.
        if (_chgProject.indexOf("pulsar-max") >= 0) return "max";
        if (_chgProject.indexOf("pulsar-plus") >= 0) return "plus";
        if (_chgProject.indexOf("quasar2") >= 0) return "quasar2";
        if (_chgProject.indexOf("quasar") >= 0) return "quasar";
        if (_chgProject.indexOf("copper") >= 0) return "copper";
        return "";
    }

    // Command-semantics family for the w_cha stop parameter. Follows the
    // charger's OWN product (chg_project via inferredModel), NOT the BLE
    // transport the auto-switch adopted: a Pulsar Plus on the Max single-char
    // stack is still a Plus and needs par=0 (a Plus ACKs par=2 but ignores it —
    // confirmed on a prj08-pulsar-plus-pm3). Falls back to the
    // configured transport model until fw_v_ is read. Impl in wb_ble.cpp.
    bool isPlusCommandFamily() const;

    // Firmware-change tracking — set when the GATT-reported FW differs
    // from the value persisted from the previous boot. Catches Wallbox
    // silent auto-OTAs that change behaviour overnight.
    bool firmwareChanged() const { return _fwChanged; }
    String previousFirmware() const { return _prevFw; }
    void dismissFirmwareChange() { _fwChanged = false; _prevFw = ""; }

private:
    void _connect();
    void _disconnect();
    bool _authenticate();
    // A configured service/characteristic UUID genuinely absent from the
    // charger's GATT topology is a *config* error, not a transient drop —
    // retrying fast won't help and the scan/connect storm starves WiFi so
    // the user can't even reach /config to fix the UUIDs (gambys #12).
    // Disconnect, enter ERROR, and back off hard so the dashboard stays
    // responsive. Caller returns after this.
    void _enterConfigMismatch(const char* what);
    static void _notifyCb(NimBLERemoteCharacteristic* chr, uint8_t* data, size_t len, bool isNotify);

    static WallboxBLE* _instance;

    NimBLEClient* _client = nullptr;
    NimBLERemoteCharacteristic* _chr = nullptr;

    String _addr;
    String _pin;
    String _svcUUID;
    String _chrUUID;          // write characteristic (also notify in single-char mode)
    String _txChrUUID;        // optional separate notify characteristic (Pulsar Plus)
    NimBLEAddress _foundAddr;
    // volatile: written by BLE task (core 1), read by AsyncTCP task (core 0)
    // via isConnected(). Without this the compiler may cache the read.
    volatile State _state = State::DISCONNECTED;
    bool _pinRequired = false;
    uint32_t _lastStopSentMs = 0;  // millis() of the last w_cha stop put on the wire (wb_stop_guard)
    uint32_t _lastStartSentMs = 0; // millis() of the last w_cha start put on the wire (wb_stop_guard)
    uint32_t _lastCmodeSentMs = 0; // millis() of the last pause-clearing s_cmode sent (#105)
    bool _isZentri = false;  // set in _connect() when TruConnect module detected (#12)
    uint32_t _lastUsid = 0;  // r_dat.usid, needed by the original Pulsar's w_lck (#68)
    bool _meterPresent = true;  // #129: false once r_dca reports error code 4 (no meter)
    // #175: Eco-Smart (solar/green) capability. Default false — treat as
    // unsupported until g_ecos returns a valid object, so the Add-on greys
    // out the resume-eco / solar-native pickers precisely rather than
    // proxying off the power-meter's presence. Latched in _pollSettings():
    // flips true on a valid g_ecos `r` object, false on an error/omit;
    // a transient (empty/timeout) read leaves it untouched.
    bool _ecoSmartPresent = false;

    // Response handling
    bapi::ResponseParser _parser;
    String _lastResponse;
    volatile bool _responseReady = false;
    ResponseCallback _responseCb = nullptr;
    YieldCallback _yieldCb = nullptr;

    // Command queue
    String _pendingCmd;
    bool _hasPending = false;

    // Reconnect timing
    uint32_t _lastConnectAttempt = 0;
    uint32_t _connectBackoff = 2000;
    // Backoff applied when a configured UUID isn't in the GATT topology
    // (config mismatch). Long, because only a /config edit will fix it —
    // fast retries just starve WiFi and the web UI.
    static const uint32_t CONFIG_MISMATCH_BACKOFF_MS = 60000;

    // Pause window (for releasing BLE to official app)
    uint32_t _pausedUntil = 0;

    // Keepalive & activity tracking
    uint32_t _lastActivityTime = 0;
    static const uint32_t PING_INTERVAL_MS = 30000;

    // Charger clock sync (Wtime). The charger doesn't NTP itself; if
    // its WiFi is down it drifts. The gateway has SNTP so it can push
    // the wall-clock to the charger periodically. 0 = never synced
    // this session (forces a sync on the first keepalive after auth).
    uint32_t _lastTimeSyncMs = 0;
    // Pacing (wb_time_sync.h): unanswered tries in a row, and the time of the
    // last try in any connection, so a charger that never answers backs off.
    uint8_t _timeSyncMisses = 0;
    uint32_t _lastTimeSyncAnyMs = 0;
    // Whether the last _sendCommandDirect got any reply ({"r":null} included,
    // which comes back as an empty String just like a timeout).
    bool _lastDirectReplied = false;
    // Consecutive invalid r_dat replies (missing integer r.st). Reconnects BLE
    // at wb_poll_guard::kMaxBadStatusPolls to resync a shifted stream (#89).
    uint8_t _badStatusPolls = 0;

    // Scan cache for smart reconnect
    uint32_t _lastSeenTime = 0;
    static const uint32_t SCAN_CACHE_MS = 30000;

    // ---- Phase 1 BLE task refactor (rc15) ----
    // The state machine (scan / connect / auth / keepalive) and sendCommand
    // serialisation move onto a dedicated FreeRTOS task so the Arduino
    // main loop never blocks on BLE work. sendCommand() can still be called
    // from any task and remains synchronous, but only one BAPI command is
    // in flight at a time (serialised by _cmdMutex). The task itself drives
    // loop() ~50 Hz.
    SemaphoreHandle_t _cmdMutex = nullptr;

    // Guards the response parser + buffer (_parser / _lastResponse /
    // _responseReady) across tasks. The NimBLE notify callback runs on the host
    // task (core 0) and feeds the parser; _sendCommandDirect runs on the BLE
    // task (core 1) and reset()s it / moves _lastResponse out. _cmdMutex only
    // serialises callers — it does NOT cover the callback, so without this a
    // late/duplicate notification racing the next command's reset corrupts the
    // String buffer → panic (the marginal-link crash class). Distinct lock so a
    // brief callback can't block a whole BAPI round-trip.
    SemaphoreHandle_t _parserMutex = nullptr;
    TaskHandle_t      _taskHandle = nullptr;
    static void _taskFn(void* arg);

    // ---- Phase 2 polling on the BLE task (rc16) ----
    // The BLE task drives all periodic BAPI polling (status, realtime,
    // settings, meter, notifications). Results live in these cached
    // strings; each has a monotonic seq counter. The main task reads
    // seq vs its own "last published" counter and publishes when it
    // advances — so MQTT/WS publishing stays on main task (PubSubClient
    // is not thread-safe), but the BAPI traffic that drives it no
    // longer blocks main loop iterations.
    SemaphoreHandle_t _cacheMutex = nullptr;
    String   _cachedStatusJson, _cachedRealtimeJson, _cachedMeterJson;
    String   _cachedSettingsJson, _cachedNotificationsJson, _cachedLseJson;
    String   _gattTopology;   // captured at connect for the compat report
    uint32_t _seqStatus = 0,   _seqRealtime = 0, _seqMeter = 0;
    uint32_t _seqSettings = 0, _seqNotifications = 0, _seqLse = 0;
    // #168 BLE-op timing (written on BLE task, read on AsyncTCP for /diag).
    volatile uint32_t _lastWriteMs = 0;      // last ATT-write duration
    volatile uint32_t _maxWriteMs = 0;       // worst ATT-write duration
    volatile uint32_t _maxRoundTripMs = 0;   // worst write+response round-trip
    // #109 charger reply lag. Touched only inside _sendCommandDirect (under
    // _cmdMutex); the volatile copies are what /api/status and /diag read.
    wb_reply_lag::LagTracker _lag;
    wb_reply_lag::SentRing _sentRing;
    wb_reply_lag::LateStore<String> _lateStore;
    volatile int _replyLagOffset = 0;
    volatile uint32_t _replyStaleTotal = 0, _replyLateUsed = 0, _replyLagEpisodes = 0;
    uint32_t _lagLogAt = 0;
    void _keepLate(int gotId, String& json);
    void _resetReplyLag();
    void _syncLagStats(bool wasActive);
    // Poll timers (BLE-task local)
    uint32_t _lastStatusPoll = 0, _lastRealtimePoll = 0, _lastNotifPoll = 0;
    uint32_t _lastLsePoll = 0;   // #168 experiment: throttle the large r_lse read
    uint32_t _statusPollMs = 10000, _realtimePollMs = 30000;
    static const uint32_t NOTIF_POLL_MS = 60000;
    void _pollStatus();
    void _pollRealtime();
    void _captureMaxAvail(JsonVariantConst r);  // #39 — cache charger current ceiling
    void _pollSettings();
    void _pollNotifications();
    void _storeCache(String& dst, uint32_t& seq, const String& value);

    // ---- Charge-reminder engine: normalized schedule cache (#127) ----
    // Both charger families reduce to one shape: start time as minutes
    // past midnight UTC, a days bitmask with bit0=Sunday (matches
    // struct tm.tm_wday), and an enabled flag. Array models (MAX/Plus/
    // Copper/Quasar) fill this from one r_schs read; the legacy Zentri
    // Pulsar fills it from sequential per-sid r_sch reads (r_schs times
    // out there). Guarded by _cacheMutex like the other cached reads.
    struct SchedSlot { uint16_t startMin; uint8_t days; bool enabled; };
    static const uint8_t  kMaxSchedSlots = 16;
    SchedSlot _schedSlots[kMaxSchedSlots] = {};
    uint8_t   _schedCount   = 0;
    bool      _schedFetched = false;  // true once a poll has completed OK (even 0 schedules)
    uint32_t  _lastSchedPoll = 0;
    static const uint32_t SCHED_POLL_MS = 300000;  // 5 min steady cadence — schedules rarely change
    static const uint32_t SCHED_POLL_MS_INIT = 15000;  // fast retry until first successful fetch
    void _pollSchedules();

    // ---- Phase 3 BLE request queue (2.7.0 in progress) ----
    // Single-slot _pendingCmd is being replaced by a real FreeRTOS queue
    // so /api/command and MQTT _handleCommand can enqueue commands
    // without blocking on _cmdMutex. See docs/plans/2.7.0-api-command-async.md.
    // ReplyMode is in the public section above.
    struct BleReq {
        uint32_t  reqId;
        char      met[16];
        char      par[192];     // BAPI payloads are small; truncate-and-warn
        ReplyMode replyMode;
        TaskHandle_t waiter;    // xTaskNotify target, NULL if fire-and-forget
        uint32_t  enqueuedAt;   // millis() for timeout / drop-old logic
        uint32_t  bapiTimeoutMs;// step 9d: per-request BAPI timeout. 0 =
                                // use _sendCommandDirect default (5000 ms).
                                // Web handler sets this to match the caller's
                                // ?wait so the BAPI roundtrip doesn't give up
                                // earlier than the HTTP wait — that mismatch
                                // was causing 202s on slow methods like gupdc
                                // even though the caller would have waited.
    };
    // FreeRTOS queue handle, depth kBleReqQueueDepth.
    QueueHandle_t _reqQueue = nullptr;
    static const uint8_t kBleReqQueueDepth = 6;
    // Monotonic request ID counter. Bumped via __atomic_fetch_add
    // because enqueueRequest runs on both the main task (web handler)
    // and the BLE task (MQTT callback invoked from inside yield during
    // a sendCommand wait). Plain ++ would race and produce duplicate
    // ids; using _cmdMutex would serialise long BAPI roundtrips behind
    // a counter increment. Atomic RELAXED is lock-free, microsecond,
    // and correct under both visit orders.
    uint32_t _nextReqId = 1;

    // Step 3: response RAM map. Capped FIFO ring of {reqId, json}
    // pairs populated by the drain loop after sendCommand returns
    // and drained by tryFetchResponse(). Cap is intentionally small
    // — if a caller hasn't polled within ~4 subsequent requests
    // they probably aren't coming back, and the response would have
    // been delivered via MQTT/WS by step 5 anyway. Mutex-protected.
    struct ResponseSlot {
        uint32_t reqId;          // 0 = empty slot
        uint32_t completedAt;    // millis() when stored, for diag
        // shared_ptr so the BLE-task drain can hand the same response
        // body to BOTH this map (for /api/command_status pollers) and
        // _pendingPub (for MQTT subscribers) under WAKE_AND_MQTT mode
        // without a second copy. Audit task #104 phase 3.
        std::shared_ptr<String> json;
    };
    ResponseSlot _responseMap[kResponseMapSize] = {};
    uint8_t      _responseMapHead = 0;  // next eviction index (FIFO)
    SemaphoreHandle_t _responseMapMutex = nullptr;
    // Internal: store a response in the map under _responseMapMutex.
    // No-op if reqId == 0 (fire-and-forget) or json is empty.
    int _cachedStatusCode();   // last polled r_dat.st, -1 when there is none
    void _storeResponse(uint32_t reqId, std::shared_ptr<String> json);

    // Step 5: pending-MQTT-publish ring. BLE-task drain enqueues
    // when replyMode == MQTT_PUBLISH; main task drains via
    // drainPendingResponsePub() and publishes through wallboxMQTT.
    // Capped so a wedged MQTT can't grow unbounded — drops oldest
    // with a log line.
    struct PendingPub {
        String met;
        // shared_ptr (see ResponseSlot above) so the same BAPI response
        // body lives ONCE on the heap and gets handed to both ring
        // buffers without a second copy. Audit task #104 phase 3.
        std::shared_ptr<String> json;
    };
    PendingPub _pendingPub[kPendingPubSize] = {};
    uint8_t    _pendingPubHead = 0;   // next eviction (write) index
    uint8_t    _pendingPubTail = 0;   // next read index
    SemaphoreHandle_t _pendingPubMutex = nullptr;
    // Only queue responses for MQTT publish when MQTT is actually up (set by main
    // from the MQTT connection state). Default false so we never queue before the
    // first connection — and never at all when MQTT is disabled/unconfigured (#25).
    volatile bool _mqttPubEnabled = false;
    void _enqueueMqttPub(const String& met, std::shared_ptr<String> json);

    // 2.7.0 step 4: the "direct" BAPI write+wait path. Same body as
    // the pre-step-4 sendCommand: takes _cmdMutex, writes the framed
    // BAPI bytes to _chr, polls _responseReady. Used by the BLE-task-
    // internal callers (periodic polls, keepalive, post-connect
    // identity reads, PIN auth, drain loop). External callers go
    // through the public sendCommand() wrapper which queues + waits.
    // minLateId: a kept late reply (#109) only stands in for this read if its
    // request id is at least this. 0 = any kept reply.
    String _sendCommandDirect(const char* met, const char* par = "null", uint32_t timeoutMs = 5000,
                              int minLateId = 0);
    // r_dat as it is now, never an older kept reply: for reads that decide
    // something (stop/start guard, blip confirm).
    String _readStatusFresh(uint32_t timeoutMs);
    // Periodic read that skips methods this charger doesn't support
    // (wb_bapi_caps) and records every reply. Same signature as above.
    String _pollRead(const char* met, const char* par = "null", uint32_t timeoutMs = 5000);
    // Original Pulsar: refresh lock state from r_lck when r_sta is unsupported.
    void _pollLockFallback();
    // Lock / unlock with a check that it took, and the unlock fallback (#47).
    String _sendLockVerified(const char* par, uint32_t timeoutMs);
    int _awaitLock(int want);
    int _readLockNow();
    int _readAutolockNow();
    void _setAutolock(int secs);
    void _releaseLockHold(const char* why);
    void _noteLockState(int lock);

    // RSSI smoothing — NimBLE's getRssi() returns per-packet instantaneous
    // values that swing wildly (issue #6). Sample on a fixed cadence and
    // apply an EMA so all UI/MQTT/WS consumers see the same stable number.
    mutable int _rssiSmoothed = -127;
    mutable uint32_t _rssiLastSample = 0;
    static const uint32_t RSSI_SAMPLE_MS = 2000;

    // Raw-RX diagnostic state — only spams the log buffer before we see
    // the first valid BAPI frame on a fresh connection. Reset in _disconnect().
    bool _seenBapiThisConnection = false;

    // Stats
    uint32_t _txCount = 0;
    uint32_t _rxCount = 0;
    int _scanRSSI = -127;
    String _devMfg, _devModel, _devFw, _devName;
    String _chgSerial, _chgMac, _chgGrounding;
    String _chgAppFw;     // fw_v_.s — charger application FW (e.g. "6.11.16")
    String _chgProject;   // fw_v_.p — project name (e.g. "prj15-pulsar-max")
    int32_t _chgSessionCount = -1;  // r_ses.size — lifetime session counter
    int32_t _chgPowerBoost   = -1;  // r_hsh — household-meter current cap
    int32_t _chgLockState    = -1;  // r_lck — 0=unlocked, 1=locked
    int32_t _maxAvailCurrent = -1;  // r_dat.max_available_current — HW ceiling (#39)
    String  _chgNetSsid;
    String  _chgNetIp;
    int     _chgNetSignal = 0;  // 0-100 quality % (gnsta.signal)
    // Set true once fw_v_ is read so the main loop can re-trigger HA
    // discovery with the real charger app FW in dev["sw_version"].
    bool    _discoveryStale = false;

public:
    // Last observed auto-lock timeout in minutes (g_alo, converted from
    // seconds). Defaults to 1 so toggling the HA Auto Lock switch ON
    // without ever having seen a non-zero value still produces a
    // sensible 1-minute window. Persisted in RAM across BLE polls; not
    // in NVS (no need — the next poll re-reads from the charger).
    // peter-mcc + benvanmierloo PR #9 follow-up.
    int     _lastAutolockMin = 1;
    int     lastAutolockMin() const { return _lastAutolockMin; }

    // Last observed Halo LED standby config (g_halocfg, #158). The HA "Halo
    // LED" select only carries brightness (four coarse levels), but s_halocfg
    // wants the whole {bright,mode,time_s} object — so we stash mode/time_s
    // from each settings poll and replay them unchanged on a select write,
    // altering only brightness. Defaults mirror the web UI (standby on, 10 s)
    // for the first write before any poll has landed. RAM-only, like autolock.
    int     _lastHaloMode  = 1;
    int     _lastHaloTimeS = 10;
    int     lastHaloMode()  const { return _lastHaloMode; }
    int     lastHaloTimeS() const { return _lastHaloTimeS; }

    // Last observed Eco-Smart mode/percentage (g_ecos). s_ecos is rejected in
    // silence on charger fw 6.11.x unless all three fields (ese/esm/esp) are
    // present — the web UI already learned this the hard way (saveEco() in
    // wb_web.cpp). The MQTT handlers only carry one field each (the select
    // sends the mode, the number sends the percentage), so we stash the other
    // one from each settings poll and replay it, exactly like halo/autolock.
    // Defaults match the charger's own (Eco-Smart off, 100 % solar target).
    int     _lastEcoMode    = 0;
    int     _lastEcoPct     = 100;
    int     _lastEcoEnabled = 0;
    int     lastEcoMode()    const { return _lastEcoMode; }
    int     lastEcoPct()     const { return _lastEcoPct; }
    int     lastEcoEnabled() const { return _lastEcoEnabled; }

    // Power-sharing companion fields (#181). s_psh is a whole-record replace:
    // a partial write like {"dyps":1} zeroes the omitted mcpp/minI/nchg (which,
    // with nchg=0, also makes the charger reject the dyps change). So we stash
    // the other three from each g_psh poll and replay them when an MQTT write
    // toggles dyps — same read-modify-write pattern as Eco-Smart above.
    // Defaults match the charger's own (unlimited power, 6 A min, 1 charger).
    int     _lastPshMcpp = 0;
    int     _lastPshMinI = 6;
    int     _lastPshNchg = 1;
    int     lastPshMcpp() const { return _lastPshMcpp; }
    int     lastPshMinI() const { return _lastPshMinI; }
    int     lastPshNchg() const { return _lastPshNchg; }

private:
    String _chargerModel = "max";
    uint32_t _mainsVoltage = 230;   // phase-current power derivation fallback (#12)
    String _prevFw;
    bool _fwChanged = false;

    int _nextId = 1;
};

extern WallboxBLE wallboxBLE;
