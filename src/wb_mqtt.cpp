#include "wb_mqtt.h"
#include "wb_ble.h"
#include "wb_web.h"
#include "wb_config.h"
#include "wb_log.h"
#include "wb_diag.h"
#include "wb_net.h"
#include "wb_mqtt_net.h"
#include "wb_failsafe.h"
#include <WiFi.h>
#include <ArduinoJson.h>
#include <Preferences.h>

// Topic helpers using NVS config. The base is namespaced per gateway
// (`wallbox/<haDeviceId>`) so two chargers never publish to the same
// status/command topic — without this, a second gateway's values cycle into
// the first's HA entities (shared `wallbox/status`). haDeviceId is the same
// per-device id the HA discovery unique_id uses, and defaults MAC-unique.
static String baseTopic() {
    String id = configMgr.get().haDeviceId;
    id.trim();
    if (id.isEmpty()) id = "wallbox_pulsar_max";
    return "wallbox/" + id;
}
static String statusTopic()    { return baseTopic() + "/status"; }
static String realtimeTopic()  { return baseTopic() + "/realtime"; }
static String availTopic()     { return baseTopic() + "/availability"; }
static String cmdPrefix()      { return baseTopic() + "/cmd/"; }

WallboxMQTT wallboxMQTT;
static WbMqttNetClient wifiClient;   // closes on a stalled write (wb_mqtt_net.h)
static PubSubClient mqttClient(wifiClient);

// Static option arrays for the HA discovery `select` entities. Lifted
// out of sendDiscovery() so the state-machine switch can reference
// them; declared `const char*` (without inner const) to match the
// publishDiscoverySelect signature.
static const char* kEcoOptions[]  = {"Off", "Full Green (Solar Only)", "Solar + Grid"};
static const char* kHaloOptions[] = {"Off", "Low", "Medium", "High"};
// Comprehensive common IANA zones. The HA select rejects (and log-spams on)
// any value the charger reports that isn't in this list, so it must cover the
// zones users actually run — the curated 16-zone list missed Europe/Amsterdam
// and most others (#14). This is the populated-region set; exotic zones are
// still possible but rare.
static const char* kTzOptions[]   = {
    "UTC",
    // Europe
    "Europe/London", "Europe/Dublin", "Europe/Lisbon", "Europe/Madrid",
    "Europe/Paris", "Europe/Brussels", "Europe/Amsterdam", "Europe/Berlin",
    "Europe/Zurich", "Europe/Rome", "Europe/Vienna", "Europe/Prague",
    "Europe/Warsaw", "Europe/Copenhagen", "Europe/Stockholm", "Europe/Oslo",
    "Europe/Helsinki", "Europe/Athens", "Europe/Bucharest", "Europe/Sofia",
    "Europe/Tallinn", "Europe/Riga", "Europe/Vilnius",   // Baltic (EET) — #17
    "Europe/Budapest", "Europe/Belgrade", "Europe/Kyiv", "Europe/Moscow",
    "Europe/Istanbul",
    // Americas
    "America/New_York", "America/Chicago", "America/Denver",
    "America/Los_Angeles", "America/Phoenix", "America/Anchorage",
    "America/Toronto", "America/Vancouver", "America/Halifax",
    "America/Mexico_City", "America/Bogota", "America/Lima",
    "America/Santiago", "America/Sao_Paulo", "America/Argentina/Buenos_Aires",
    // Asia / Middle East
    "Asia/Tokyo", "Asia/Seoul", "Asia/Shanghai", "Asia/Hong_Kong",
    "Asia/Taipei", "Asia/Singapore", "Asia/Kuala_Lumpur", "Asia/Bangkok",
    "Asia/Jakarta", "Asia/Ho_Chi_Minh", "Asia/Manila", "Asia/Kolkata",
    "Asia/Karachi", "Asia/Dubai", "Asia/Tehran", "Asia/Jerusalem",
    "Asia/Riyadh",
    // Africa
    "Africa/Casablanca", "Africa/Algiers", "Africa/Cairo", "Africa/Lagos",
    "Africa/Nairobi", "Africa/Johannesburg",
    // Australia / Pacific
    "Australia/Perth", "Australia/Darwin", "Australia/Brisbane",
    "Australia/Adelaide", "Australia/Sydney", "Australia/Melbourne",
    "Australia/Hobart", "Pacific/Auckland", "Pacific/Fiji",
    "Pacific/Honolulu"
};

// Total number of discovery entities the state machine publishes.
// Keep in sync with the cases in tickDiscovery(). Bumping this requires
// adding a new case and renumbering nothing — cases are dense 0..N-1.
static const size_t kDiscoveryCount = 79;  // +solar/grid charging power (#10 discussion) +reboot_gateway (#89) +next_scheduled_charge +plug_reminder (#127) +last_burst_energy +charge_log_count (#141) +per-phase grid power L1/L2/L3 +meter total energy (EM340) +chip_temp (#162) -green_energy (v3.2.0: r_dat.gen is the override flag, not energy)

// ---------------------------------------------------------------------
// 3.0 task #77: table-driven HA discovery.
//
// Shipped in 3.0 after byte-identical verification against the
// legacy 57-case switch: captured all 56 published discovery
// payloads (1 NOOP slot dropped) from both code paths via
// mosquitto_sub and diff'd the JSON line-by-line — every payload
// matched, no HA re-registration event when the flag flipped.
//
// The default is 1 in this release. The legacy switch is removed.
// The `WB_DISCOVERY_TABLE_DRIVEN` macro is kept so an emergency
// rollback can set it to 0 and reinstate a legacy-style code path
// — but the legacy switch itself no longer exists in source, so
// `=0` builds will produce a sendDiscovery() that does nothing
// (discovery silently no-ops). This is documented so a rollback
// candidate knows what they're getting.
//
// The TopicSlot enum lets entries reference the runtime topic strings
// (which live in WallboxMQTT::_discTopics and are populated by
// sendDiscovery()) without storing raw c_str() pointers in a
// constexpr table. The resolver in _tickDiscoveryFromTable() maps
// slot → live String each tick.
// ---------------------------------------------------------------------
#ifndef WB_DISCOVERY_TABLE_DRIVEN
#define WB_DISCOVERY_TABLE_DRIVEN 1
#endif

namespace wb_disc {

enum class EntityKind : uint8_t {
    SENSOR,         // publishDiscoveryEntity, component="sensor"
    BINARY_SENSOR,  // publishDiscoveryEntity, component="binary_sensor"
    NUMBER,         // publishDiscoveryNumber
    SWITCH,         // publishDiscoverySwitch
    SELECT,         // publishDiscoverySelect
    BUTTON,         // publishDiscoveryButton
    CUSTOM,         // inline build (currently only case 13 — car_connected)
    NOOP,           // reserved-slot placeholder (currently only case 9)
};

enum class TopicSlot : uint8_t {
    NONE,
    STATUS,             // r_dat -> _discTopics.sTopic
    REALTIME,           // r_sta -> _discTopics.rTopic
    GATEWAY,            // response/gateway -> _discTopics.gTopic
    METER,              // response/meter -> _discTopics.mTopic
    NOTIFS,             // response/notifications -> _discTopics.nTopic
    SETTINGS,           // wallbox/settings -> _discTopics.setTopic
    LSE,                // response/r_lse -> _discTopics.lseTopic
    CMD_CURRENT,
    CMD_CHARGING,
    CMD_LOCK,
    CMD_REBOOT,
    CMD_REBOOT_GATEWAY,
    CMD_AUTOLOCK_EN,
    CMD_AUTOLOCK_TIME,
    CMD_ECO_MODE,
    CMD_ECO_POWER,
    CMD_POWER_SHARE,
    CMD_PHASE_SWITCH,
    CMD_HALO,
    CMD_TIMEZONE,
    CMD_RESUME_SCHEDULE,
};

struct DiscoveryEntry {
    EntityKind   kind;
    const char*  objectId;
    const char*  name;
    const char*  icon;
    TopicSlot    stateTopic;
    const char*  valueTemplate;
    // Common optional sensor fields. nullptr means "skip in payload."
    const char*  unit;
    const char*  deviceClass;
    const char*  stateClass;
    const char*  category;
    // Control fields. Used per-kind:
    //   NUMBER:  commandTopic + numMin/numMax/numStep + (unit) + numMode
    //   SWITCH:  commandTopic + switchOn/switchOff
    //   SELECT:  commandTopic + selectOptions + selectCount
    //   BUTTON:  commandTopic
    TopicSlot    commandTopic;
    int          numMin;
    int          numMax;
    int          numStep;
    const char*  numMode;
    const char*  switchOn;
    const char*  switchOff;
    // publishDiscoverySelect takes a `const char**` (the outer pointer
    // is not const). Match its signature here so we can pass the
    // field through without a cast. The pointed-to array of strings
    // is logically const at runtime; the helper never mutates it.
    const char** selectOptions;
    uint8_t      selectCount;
};

// The table itself. Filled out below with one entry per case slot in
// the legacy tickDiscovery() switch. When kEntryCount == kDiscoveryCount
// AND every entry has been verified against its legacy case body, the
// switch can be retired (3.0 plan step E).
extern const DiscoveryEntry kEntries[];
extern const size_t kEntryCount;

}  // namespace wb_disc

// ---- HA Discovery helpers ----

// Single source of truth for the `device` block embedded in every HA
// discovery payload. Previously each helper (entity/switch/number/
// button/select/binary_sensor) built this inline and they drifted —
// only the entity helper carried sw_version, so HA's "merge by
// identifiers" semantics flickered between payloads depending on
// arrival order. peter-mcc 2.4.1 follow-up.
//
// Includes:
//   - identifiers:    the haDeviceId, stable across reboots
//   - name/mfg/model: product info from configMgr
//   - sw_version:     live charger app FW once BLE has read fw_v_;
//                     falls back to the gateway version pre-read so
//                     HA always shows *something* during boot
//   - connections:    [["mac", <wifimac>]] so HA can identify the
//                     device by its WiFi MAC even if the friendly
//                     name changes (helps the device-merge logic
//                     when a user renames in HA UI)
//   - configuration_url: deep link to the gateway dashboard from
//                       the HA Device page header
static void populateDeviceBlock(JsonObject dev) {
    const WBConfig& cfg = configMgr.get();
    dev["identifiers"][0] = cfg.haDeviceId;
    const char* _fullName = nullptr; const char* _shortName = nullptr;
    // The HA device card shows the true PRODUCT (from the charger's own
    // chg_project self-report), not the BLE transport family the auto-switch
    // adopted — a Pulsar Plus on the Max single-char stack is a Plus, even
    // though its transport (and stop parameter) are handled as "max". Falls back
    // to the configured transport model until fw_v_ is read. (forum report)
    String prodModel = wallboxBLE.inferredModel();
    if (prodModel.isEmpty()) prodModel = cfg.chargerModel;
    configMgr.productNameFor(prodModel, _fullName, _shortName);
    dev["name"]         = _fullName;
    dev["manufacturer"] = "Wallbox";
    dev["model"]        = _shortName;
    // Live charger FW once BLE init has read fw_v_ — otherwise fall
    // back to the gateway version so HA never renders an empty string.
    {
        String fw = wallboxBLE.chargerAppFirmware();
        dev["sw_version"] = fw.length() ? fw : String(WB_VERSION);
    }
    // MAC connection — the gateway's MAC on its active link (WiFi STA, or
    // the Ethernet MAC on the W5500 build). Helps HA's device registry
    // merge entities that arrive via different code paths.
    {
        String mac = wb_net::macString();  // upper-case colon-separated
        mac.toLowerCase();
        JsonArray conns = dev["connections"].to<JsonArray>();
        JsonArray pair  = conns.add<JsonArray>();
        pair.add("mac");
        pair.add(mac);
    }
    // Direct link to the gateway dashboard from the HA Device page
    // header. Connected -> use the gateway's WiFi / wired IP; AP fallback
    // skipped (HA can't reach a captive-portal address anyway).
    if (wb_net::isConnected()) {
        String url = "http://" + wb_net::localIP().toString() + "/";
        dev["configuration_url"] = url;
    }
}

// ---- Shared discovery payload buffer ----
//
// Foundation fix (task #105) for the MQTT-discovery boot-time
// fragmentation source. The 5 publishDiscovery* helpers used to do
// `JsonDocument doc; String payload; serializeJson(doc, payload);`
// per entity — 59 alloc/free cycles in ~60 s right when WiFi + BLE
// + web server are also fighting for heap. Audit measured ~120 KB
// of churn over that window.
//
// Replacement: two file-static instances reused across every
// publish. JsonDocument keeps its allocator pool across clear();
// the String keeps its reserved capacity across `= ""`. Permanent
// RAM cost ~2 KB; boot-time alloc churn eliminated.
//
// Single-thread safety: discovery publishes only run from the main
// task's tickDiscovery() drain (one-publish-per-tick rate-limited
// since task #74). No concurrency on these statics.
namespace {
JsonDocument g_discDoc;
String       g_discPayload;
bool         g_discReserved = false;

void _discPrep() {
    if (!g_discReserved) {
        g_discPayload.reserve(2048);  // timezone select payload is ~2 KB (#14)
        g_discReserved = true;
    }
    g_discDoc.clear();
    g_discPayload = "";  // clears content; capacity preserved
}

void _discSerializeAndPublish(PubSubClient& mqtt, const String& topic) {
    serializeJson(g_discDoc, g_discPayload);
    mqtt.beginPublish(topic.c_str(), g_discPayload.length(), true);
    mqtt.print(g_discPayload);
    mqtt.endPublish();
}
}  // anonymous namespace

static void publishDiscoveryEntity(PubSubClient& mqtt, const char* component,
    const char* objectId, const char* name, const char* icon,
    const char* stateTopic, const char* valTemplate,
    const char* unit = nullptr, const char* devClass = nullptr,
    const char* cmdTopic = nullptr, const char* stateClass = nullptr,
    const char* entityCategory = nullptr) {

    const WBConfig& cfg = configMgr.get();
    String topic = cfg.haDiscoveryPrefix + "/" + component + "/" + cfg.haDeviceId + "/" + objectId + "/config";

    _discPrep();
    g_discDoc["name"] = name;
    g_discDoc["unique_id"] = cfg.haDeviceId + "_" + objectId;
    // HA Core 2026.4 removed `object_id` from the MQTT discovery schema —
    // replaced by `default_entity_id`, which must include the platform
    // prefix (e.g. "sensor.wallbox_pulsar_max_chg_power"). Pre-existing
    // entities aren't renamed; `default_entity_id` only sets the default
    // for first-registration.
    g_discDoc["default_entity_id"] = String(component) + "." + cfg.haDeviceId + "_" + objectId;
    g_discDoc["state_topic"] = stateTopic;
    g_discDoc["value_template"] = valTemplate;
    g_discDoc["availability_topic"] = availTopic();
    if (icon) g_discDoc["icon"] = icon;
    if (unit) g_discDoc["unit_of_measurement"] = unit;
    if (devClass) g_discDoc["device_class"] = devClass;
    if (stateClass) g_discDoc["state_class"] = stateClass;
    if (cmdTopic) g_discDoc["command_topic"] = cmdTopic;
    // HA recognises entity_category="diagnostic" — collapses these
    // entities into a separate "Diagnostic" section on the device
    // page, out of the main Sensors / Controls list. Use for
    // observability counters (max_reentry, loop_max_ms, heap_free,
    // etc.) that are useful for debugging but not for normal use.
    if (entityCategory) g_discDoc["entity_category"] = entityCategory;

    // Device block — populated by the shared helper so every helper
    // emits the same fields. See populateDeviceBlock() comment for
    // what's in there. No via_device — the ESP32 gateway IS the device.
    populateDeviceBlock(g_discDoc["device"].to<JsonObject>());

    _discSerializeAndPublish(mqtt, topic);
}

static void publishDiscoverySwitch(PubSubClient& mqtt, const char* objectId,
    const char* name, const char* icon, const char* cmdTopic,
    const char* stateTopic, const char* valTemplate,
    const char* payloadOn = "1", const char* payloadOff = "0",
    const char* stateOn = "1", const char* stateOff = "0") {

    const WBConfig& cfg = configMgr.get();
    String topic = cfg.haDiscoveryPrefix + "/switch/" + cfg.haDeviceId + "/" + objectId + "/config";

    _discPrep();
    g_discDoc["name"] = name;
    g_discDoc["unique_id"] = cfg.haDeviceId + "_" + objectId;
    // See publishDiscoveryEntity for the object_id -> default_entity_id
    // migration rationale.
    g_discDoc["default_entity_id"] = String("switch.") + cfg.haDeviceId + "_" + objectId;
    g_discDoc["command_topic"] = cmdTopic;
    g_discDoc["state_topic"] = stateTopic;
    g_discDoc["value_template"] = valTemplate;
    g_discDoc["payload_on"] = payloadOn;
    g_discDoc["payload_off"] = payloadOff;
    g_discDoc["state_on"] = stateOn;
    g_discDoc["state_off"] = stateOff;
    g_discDoc["availability_topic"] = availTopic();
    if (icon) g_discDoc["icon"] = icon;

    populateDeviceBlock(g_discDoc["device"].to<JsonObject>());

    _discSerializeAndPublish(mqtt, topic);
}

static void publishDiscoveryNumber(PubSubClient& mqtt, const char* objectId,
    const char* name, const char* icon, const char* cmdTopic,
    const char* stateTopic, const char* valTemplate,
    float minVal, float maxVal, float step, const char* unit = nullptr,
    const char* mode = nullptr) {

    const WBConfig& cfg = configMgr.get();
    String topic = cfg.haDiscoveryPrefix + "/number/" + cfg.haDeviceId + "/" + objectId + "/config";

    _discPrep();
    g_discDoc["name"] = name;
    g_discDoc["unique_id"] = cfg.haDeviceId + "_" + objectId;
    // See publishDiscoveryEntity for the object_id -> default_entity_id
    // migration rationale.
    g_discDoc["default_entity_id"] = String("number.") + cfg.haDeviceId + "_" + objectId;
    g_discDoc["command_topic"] = cmdTopic;
    g_discDoc["state_topic"] = stateTopic;
    g_discDoc["value_template"] = valTemplate;
    g_discDoc["min"] = minVal;
    g_discDoc["max"] = maxVal;
    g_discDoc["step"] = step;
    g_discDoc["availability_topic"] = availTopic();
    if (icon) g_discDoc["icon"] = icon;
    if (unit) g_discDoc["unit_of_measurement"] = unit;
    // HA's "box" mode renders an exact-value input field; default is a
    // slider. Used by the Auto Lock Timeout entity so users can type
    // 5/10/30 directly instead of dragging across a 60-step range.
    if (mode) g_discDoc["mode"] = mode;

    populateDeviceBlock(g_discDoc["device"].to<JsonObject>());

    _discSerializeAndPublish(mqtt, topic);
}

static void publishDiscoveryButton(PubSubClient& mqtt, const char* objectId,
    const char* name, const char* icon, const char* cmdTopic,
    const char* payload_press = "1") {

    const WBConfig& cfg = configMgr.get();
    String topic = cfg.haDiscoveryPrefix + "/button/" + cfg.haDeviceId + "/" + objectId + "/config";

    _discPrep();
    g_discDoc["name"] = name;
    g_discDoc["unique_id"] = cfg.haDeviceId + "_" + objectId;
    // See publishDiscoveryEntity for the object_id -> default_entity_id
    // migration rationale.
    g_discDoc["default_entity_id"] = String("button.") + cfg.haDeviceId + "_" + objectId;
    g_discDoc["command_topic"] = cmdTopic;
    g_discDoc["payload_press"] = payload_press;
    g_discDoc["availability_topic"] = availTopic();
    if (icon) g_discDoc["icon"] = icon;

    populateDeviceBlock(g_discDoc["device"].to<JsonObject>());

    _discSerializeAndPublish(mqtt, topic);
}

// Select entity (dropdown) — for Eco Smart mode, Halo LED, Timezone
static void publishDiscoverySelect(PubSubClient& mqtt, const char* objectId,
    const char* name, const char* icon, const char* cmdTopic,
    const char* stateTopic, const char* valTemplate,
    const char** options, int optionCount) {

    const WBConfig& cfg = configMgr.get();
    String topic = cfg.haDiscoveryPrefix + "/select/" + cfg.haDeviceId + "/" + objectId + "/config";

    _discPrep();
    g_discDoc["name"] = name;
    g_discDoc["unique_id"] = cfg.haDeviceId + "_" + objectId;
    // See publishDiscoveryEntity for the object_id -> default_entity_id
    // migration rationale.
    g_discDoc["default_entity_id"] = String("select.") + cfg.haDeviceId + "_" + objectId;
    g_discDoc["command_topic"] = cmdTopic;
    g_discDoc["state_topic"] = stateTopic;
    g_discDoc["value_template"] = valTemplate;
    g_discDoc["availability_topic"] = availTopic();
    if (icon) g_discDoc["icon"] = icon;

    JsonArray opts = g_discDoc["options"].to<JsonArray>();
    for (int i = 0; i < optionCount; i++) opts.add(options[i]);

    populateDeviceBlock(g_discDoc["device"].to<JsonObject>());

    _discSerializeAndPublish(mqtt, topic);
}

// ---- MQTT Implementation ----

void WallboxMQTT::begin() {
    const WBConfig& cfg = configMgr.get();
    // PubSubClient writes are sync. A write into a stalled socket blocks
    // ~10 s whatever the timeout (WiFiClient retries select() 10 x 1 s), so
    // the per-publish bound comes from WbMqttNetClient, which closes the
    // socket on the first stalled write so the rest of the pass fails fast
    // (#74: 80-90 s loop freezes). The discovery state machine retries on the
    // next arm and cached state publishes re-fire on the next BLE seq
    // advance, so a dropped publish heals itself.
    // Arduino-ESP32 2.0.x WiFiClient::setTimeout takes SECONDS (it was given
    // 1000, i.e. 16 min; harmless only because the bounded connect below
    // overwrites it with 4 s).
    wifiClient.setTimeout(1);
    mqttClient.setServer(cfg.mqttHost.c_str(), cfg.mqttPort);
    mqttClient.setCallback(_mqttCallback);
    mqttClient.setBufferSize(1024);
    // Widen keepalive from the PubSubClient default (15s) so that
    // brief blockages of MQTT.loop() (e.g. during a chain of BAPI
    // calls in pollSettings) don't trip the client-side timeout.
    // Pair with the MQTT.loop() call in the BLE yield callback to
    // belt-and-braces the keepalive-starvation case.
    mqttClient.setKeepAlive(60);
    // #4: bound how long a connect can wait for the CONNACK read. Default is
    // 15 s; a broker that accepts the TCP socket but never replies (half-up
    // during an overnight outage) would otherwise stall the loop that long.
    mqttClient.setSocketTimeout(5);
    _client = &mqttClient;
}

void WallboxMQTT::loop() {
    // No broker configured — don't attempt MQTT at all. Integration/Add-on-only
    // setups leave the MQTT host blank; without this the gateway pointlessly
    // tries to connect to "" forever and churns the publish ring. (#20)
    if (configMgr.get().mqttHost.isEmpty()) return;
    if (!_client->connected()) {
        // Edge-trigger the disconnect event on the first loop iteration
        // where we notice we're down. _wasConnected guards against
        // double-counting across many reconnect attempts.
        if (_wasConnected) {
            _wasConnected = false;
            wb_diag::reportDisconnect(wb_diag::Kind::MQTT);
        }
        // #168: never call PubSubClient::connect() while the network is down.
        // Its connect() -> readPacket() -> WiFiClient::read() path dereferences
        // a NULL/torn-down socket handle -> LoadProhibited crash in loopTask
        // (confirmed by coredump: read @0x14 in WiFiClient::read). Wait for the
        // link: WiFi GOT_IP, or on the Ethernet build link + DHCP lease (#62).
        if (!wb_net::isConnected()) return;
        if (millis() - _lastConnectAttempt >= _reconnectGateMs) {
            _connect();
        }
        return;
    }
    if (!_wasConnected) {
        // Just (re)connected — close the open MQTT disconnect event.
        // reportReconnect is a no-op if no disconnect was open (first boot).
        _wasConnected = true;
        wb_diag::reportReconnect(wb_diag::Kind::MQTT);
    }
    _client->loop();
}

bool WallboxMQTT::isConnected() const {
    return _client && _client->connected();
}

void WallboxMQTT::_connect() {
    _lastConnectAttempt = millis();
    Log.println("[MQTT] Connecting...");

    // #168: force a clean socket before PubSubClient::connect(). PubSubClient
    // skips its own TCP connect when wifiClient.connected() returns true; after
    // a WiFi blip that can be STALE (reports connected while the socket handle
    // is NULL), so connect() jumps straight to reading the CONNACK and
    // WiFiClient::read() dereferences the NULL handle -> crash. stop() clears
    // the half-open state so connect() always establishes a fresh socket.
    wifiClient.stop();

    const WBConfig& cfg = configMgr.get();
    const char* user = cfg.mqttUser.length() > 0 ? cfg.mqttUser.c_str() : nullptr;
    const char* pass = cfg.mqttPass.length() > 0 ? cfg.mqttPass.c_str() : nullptr;
    String avail = availTopic();

    // #4: pre-establish the TCP socket ourselves with BOUNDED DNS + connect
    // timeouts, so a broker/DNS outage (e.g. an overnight router reboot) can't
    // block the main loop ~15 s per attempt. PubSubClient reuses an already-
    // connected socket (PubSubClient.cpp:186 — skips its own blocking connect),
    // so we hand it a fresh one within our bound. On failure we back off exactly
    // as a failed PubSubClient::connect() would, then return.
    static const uint32_t kConnectTimeoutMs = 4000;
    IPAddress bip;
    if (!_resolveBroker(cfg.mqttHost, bip)) {
        Log.println("[MQTT] broker DNS unresolved within bound — backing off");
        _reconnectGateMs = _reconnectGateMs < 60000 ? _reconnectGateMs * 2 : 60000;
        return;
    }
    if (!wifiClient.connect(bip, cfg.mqttPort, kConnectTimeoutMs)) {
        Log.println("[MQTT] TCP connect timed out within bound — backing off");
        _reconnectGateMs = _reconnectGateMs < 60000 ? _reconnectGateMs * 2 : 60000;
        return;
    }

    // LWT: set availability to offline on disconnect
    if (_client->connect(cfg.mqttClientId.c_str(), user, pass, avail.c_str(), 0, true, "offline")) {
        Log.println("[MQTT] Connected");
        _reconnectGateMs = 5000;   // reset backoff on success
        _subscribe();
        publishAvailability(true);
        _sendFailsafeDiscovery();
        publishFailsafe();
        if (!_discoveryPublished) {
            sendDiscovery();
            _discoveryPublished = true;
        }
    } else {
        Log.printf("[MQTT] Failed, rc=%d\n", _client->state());
        // Exponential backoff up to 60 s so a permanently-unreachable broker
        // (rc=-2, #20) doesn't retry every 5 s forever, hogging the loop and
        // overflowing the pending-pub ring.
        _reconnectGateMs = _reconnectGateMs < 60000 ? _reconnectGateMs * 2 : 60000;
    }
}

// #4: bounded broker resolution. Literal IP -> immediate (no DNS); hostname ->
// last-good cached IP, else a DNS lookup with an explicit timeout so a dead
// resolver (overnight router/DNS outage) can't wedge the reconnect. A failed
// lookup clears the cache so the next attempt re-resolves; the TTL is generous
// because brokers rarely move.
bool WallboxMQTT::_resolveBroker(const String& host, IPAddress& out) {
    if (host.isEmpty()) return false;
    if (out.fromString(host)) return true;                  // literal IPv4 — no DNS
    const uint32_t now = millis();
    static const uint32_t kTtlMs = 10UL * 60UL * 1000UL;    // 10 min
    if (_brokerIpValid && (now - _brokerIpAt) < kTtlMs) { out = _brokerIp; return true; }
    // wb_net::hostByName (no timeout overload on this core); lwIP bounds it
    // internally. The 10-min cache above keeps DNS off the hot reconnect path,
    // so a transient overnight outage skips it entirely and only pays the
    // bounded 4 s TCP connect below. Not WiFi.hostByName(): unsafe on the
    // Ethernet build (#62, see wb_net.h).
    IPAddress ip;
    if (wb_net::hostByName(host.c_str(), ip)) {
        _brokerIp = ip; _brokerIpValid = true; _brokerIpAt = now;
        out = ip; return true;
    }
    _brokerIpValid = false;                                 // re-resolve next time
    return false;
}

void WallboxMQTT::_subscribe() {
    String base = baseTopic();
    String cmdWild = cmdPrefix() + "#";
    _client->subscribe(cmdWild.c_str());
    Log.printf("[MQTT] Subscribed to %s\n", cmdWild.c_str());

    _client->subscribe((base + "/config/pin").c_str());
    _client->subscribe((base + "/bapi").c_str());

    // Heartbeat failsafe: HA's own online/offline announcement, only when
    // "trip on HA offline" is enabled. The heartbeat itself arrives on
    // <base>/cmd/heartbeat (covered by cmd/#).
    if (wb_failsafe::enabled() && wb_failsafe::tripOnHaOffline()) {
        String st = configMgr.get().haDiscoveryPrefix + "/status";
        _client->subscribe(st.c_str());
        Log.printf("[Failsafe] subscribed to %s\n", st.c_str());
    }
}

void WallboxMQTT::_mqttCallback(char* topic, byte* payload, unsigned int len) {
    String t = topic;
    String p;
    p.reserve(len);
    for (unsigned int i = 0; i < len; i++) p += (char)payload[i];

    Log.printf("[MQTT] Received: %s = %s\n", topic, p.c_str());

    String prefix = cmdPrefix();
    String base = baseTopic();
    if (wb_failsafe::enabled() && wb_failsafe::tripOnHaOffline() &&
        t == configMgr.get().haDiscoveryPrefix + "/status") {
        String st = p; st.trim(); st.toLowerCase();
        if (st == "offline" || st == "online") wb_failsafe::noteHaStatus(st == "online");
        return;
    }
    if (t.startsWith(prefix)) {
        String subtopic = t.substring(prefix.length());
        wallboxMQTT._handleCommand(subtopic.c_str(), p.c_str());
    } else if (t == base + "/config/pin") {
        wallboxBLE.setPin(p.c_str());
        Log.printf("[MQTT] PIN updated to: %s\n", p.c_str());
    } else if (t == base + "/bapi") {
        // Raw BAPI command: {"met":"r_dat","par":null}
        JsonDocument doc;
        if (deserializeJson(doc, p) == DeserializationError::Ok) {
            const char* met = doc["met"];
            if (met) {
                String par = "null";
                if (doc.containsKey("par") && !doc["par"].isNull()) {
                    serializeJson(doc["par"], par);
                }
                // 2.7.0 step 8: raw /bapi topic now uses the async
                // queue with MQTT_PUBLISH replyMode. The BLE task
                // drains, executes, and stages the response on the
                // pending-pub ring; the main loop picks it up and
                // publishes to wallbox/response/<met> via the
                // existing publishResponse path. Net: HA sees the
                // same retained payload it always did, but the
                // _mqttCallback no longer blocks main loop for the
                // full BAPI roundtrip.
                wallboxBLE.enqueueRequest(met, par.c_str(),
                    WallboxBLE::ReplyMode::MQTT_PUBLISH);
            }
        }
    }
}

void WallboxMQTT::_handleCommand(const char* subtopic, const char* payload) {
    String sub = subtopic;
    // Gateway reboot does not need BLE, so handle it before the BLE check (#89).
    if (sub == "reboot_gateway") {
        Log.println("[MQTT] Rebooting gateway via MQTT");
        webServer.requestReboot();
        return;
    }
    // Failsafe heartbeat from the controller (any payload). Handled before the
    // BLE check: the controller being alive has nothing to do with the BLE link.
    if (sub == "heartbeat") {
        wb_failsafe::noteHeartbeat("mqtt");
        return;
    }

    if (!wallboxBLE.isConnected()) {
        Log.println("[MQTT] BLE not connected, ignoring command");
        return;
    }

    String par;

    if (sub == "charging") {
        // payload: "start", "stop", "pause", or 1/2
        // w_cha par: 1=start, then EITHER 2 (Pulsar MAX hard stop)
        // OR 0 (Pulsar Plus family pause). Plus chargers don't accept
        // par=2 — they ACK the command but the charger keeps charging.
        // jagheterfredrik/wallbox-ble uses par=0 for the Plus protocol
        // family and that's what peter-mcc's Plus needed (issue #4 follow-up).
        // Note: "resume" is NOT routed here — it has a dedicated sub
        // below that sends s_cmode {"mode":0} (clears schedule override).
        String action = payload;
        action.toLowerCase();
        int val = 0;
        if (action == "start" || action == "1") {
            val = 1;
        } else if (action == "stop" || action == "pause" || action == "2") {
            // Plus family -> par 0 (pause; a Plus ACKs par 2 but ignores it),
            // MAX -> par 2 (hard stop). Use the charger's RUNTIME chg_project
            // self-report, not the statically configured model — a custom model
            // string made configMgr.isPlusFamily() false for an actual Plus, so
            // MQTT stop sent par 2 and the charger kept charging while the web/
            // api path (which already uses the runtime detector) stopped it
            // correctly (jncanches, forum). Matches wb_cmd.cpp's action=stop.
            val = wallboxBLE.isPlusCommandFamily() ? 0 : 2;
        } else {
            Log.printf("[CMD] Unknown charging action: %s\n", payload);
            return;
        }
        // Idempotent start/stop (#23): skip if already in the target state, so a
        // redundant write can't toggle a charger that treats w_cha as a toggle.
        if (wallboxBLE.startStopRedundant(val == 1)) {
            Log.printf("[CMD] charging %s skipped — already in target state\n", payload);
            return;
        }
        // Pause-aware start (ollitaipale #47): if the charger is schedule/Eco
        // paused, a bare w_cha start gets re-paused within ~10s. Clear the pause
        // too (start then s_cmode mode:0), so the charging switch actually
        // charges. Only when paused; a normal start is unchanged. Mirrors
        // wb_cmd.cpp's action=start.
        if (val == 1 && wallboxBLE.schedulePaused()) {
            // Clear the pause FIRST, then start: s_cmode after the start hands
            // control to Eco-Smart and re-queues it (measured on a MAX).
            wallboxBLE.enqueueRequest("s_cmode", "{\"mode\":0}");
            wallboxBLE.enqueueRequest(bapi::MET_START_STOP, "1");
        } else {
            par = String(val);
            wallboxBLE.enqueueRequest(bapi::MET_START_STOP, par.c_str());
        }

    } else if (sub == "resume_schedule") {
        // Clears the schedule/eco-smart manual-override flag — what the Wallbox
        // app's Resume button does. Idempotent: if nothing is paused there is
        // nothing to clear, and re-sending it while charging normally would fire
        // the defensive Stop below and interrupt charging ~10s (ollitaipale #47).
        if (!wallboxBLE.schedulePaused()) {
            Log.println("[CMD] resume_schedule skipped — not paused");
            return;
        }
        // Defensive prefix: send Stop first because s_cmode mode=0 rejects
        // (subcode 6) when actively charging. But a hard Stop (par=2 on the MAX)
        // while merely paused/waiting is NOT a no-op — it can fault the charger
        // (error 114). So gate the Stop on isCharging(), matching the web/async
        // paths (was unconditional — bug).
        if (wallboxBLE.isCharging()) {
            const char* stopPar = wallboxBLE.isPlusCommandFamily() ? "0" : "2";  // runtime chg_project, not static config
            wallboxBLE.enqueueRequest(bapi::MET_START_STOP, stopPar);
        }
        wallboxBLE.enqueueRequest("s_cmode", "{\"mode\":0}");

    } else if (sub == "current") {
        // payload: integer 6 .. charger-reported ceiling (#39). A fixed 32 A
        // upper bound silently dropped 33-40 A writes on a 40 A charger even
        // after the HA number's max was raised — the number would snap back.
        int hi = wallboxBLE.maxCurrentCeiling();
        int amps = atoi(payload);
        if (amps < 6 || amps > hi) {
            Log.printf("[CMD] Invalid current: %d (must be 6-%d)\n", amps, hi);
            return;
        }
        // While the failsafe is active this write is lowered in
        // WallboxBLE::_sendCommandDirect (wb_failsafe::clampRequest).
        par = String(amps);
        wallboxBLE.enqueueRequest(bapi::MET_SET_CURRENT, par.c_str());

    } else if (sub == "lock") {
        // payload: "1"/"lock"/"true" or "0"/"unlock"/"false"
        String action = payload;
        action.toLowerCase();
        int val = (action == "1" || action == "lock" || action == "true") ? 1 : 0;
        Log.printf("[MQTT] %s via MQTT (payload '%s')\n", val ? "lock" : "unlock", payload);
        par = wallboxBLE.lockPar(val == 1);   // + usid on the original Pulsar (#68)
        wallboxBLE.enqueueRequest(bapi::MET_LOCK, par.c_str());

    } else if (sub == "reboot") {
        wallboxBLE.enqueueRequest(bapi::MET_REBOOT, "null");

    } else if (sub == "autolock") {
        // payload: JSON {"enabled":1,"time":60}
        wallboxBLE.enqueueRequest(bapi::MET_SET_AUTOLOCK, payload);

    } else if (sub == "eco_smart") {
        wallboxBLE.enqueueRequest(bapi::MET_SET_ECO_SMART, payload);

    } else if (sub == "schedule") {
        wallboxBLE.enqueueRequest(bapi::MET_SET_SCHEDULE, payload);

    } else if (sub == "power_boost") {
        wallboxBLE.enqueueRequest(bapi::MET_SET_POWER_BOOST, payload);

    } else if (sub == "halo") {
        // The HA "Halo LED" select sends a coarse level string
        // (Off/Low/Medium/High), but the charger's s_halocfg wants the full
        // JSON object {"bright":0-100,"mode":0|1,"time_s":N} — exactly what the
        // web UI's saveHalo() builds. Forwarding the raw select string did
        // nothing (charger silently ignored it): that was the #174 bug.
        //
        // Map the level back to a representative brightness in each band. This
        // reverses the #158 READ bucketing (0=Off, 1-33=Low, 34-66=Med,
        // 67-100=High); we pick a mid-band value so a read-back re-buckets to
        // the same level. mode/time_s aren't exposed by the select, so we
        // preserve the last-polled standby config (RAM cache from #158) and
        // change only brightness — matching how autolock_enable replays its
        // remembered timeout.
        String s = payload;
        int bright;
        if      (s == "Off")  bright = 0;
        else if (s == "Low")  bright = 20;   // ~mid of 1-33
        else if (s == "High") bright = 100;  // top of 67-100
        else                  bright = 50;   // "Medium" / any unknown -> mid of 34-66
        String p = "{\"bright\":" + String(bright) +
                   ",\"mode\":" + String(wallboxBLE.lastHaloMode()) +
                   ",\"time_s\":" + String(wallboxBLE.lastHaloTimeS()) + "}";
        wallboxBLE.enqueueRequest(bapi::MET_SET_HALO, p.c_str());

    // ---- Native HA entity handlers (Batch 1) ----
    } else if (sub == "autolock_enable") {
        // s_alo takes a bare scalar in seconds: 0 = off, N = on, lock
        // after N seconds. Previous version sent an object payload that
        // the charger silently ignored (benvanmierloo PR #9).
        // Toggling ON restores the last-known timeout from BLE polling
        // so the user doesn't see the timeout reset to a default.
        String s = payload; s.toLowerCase();
        bool on = (s == "1" || s == "on" || s == "true");
        int mins = wallboxBLE.lastAutolockMin();
        if (mins < 1) mins = 1;
        int secs = on ? mins * 60 : 0;
        wallboxBLE.enqueueRequest(bapi::MET_SET_AUTOLOCK, String(secs).c_str());

    } else if (sub == "autolock_time") {
        // HA sends minutes (matching the Wallbox app); charger wants
        // seconds. Setting a timeout implies enabling auto-lock.
        int mins = atoi(payload);
        if (mins < 1) mins = 1;
        if (mins > 60) mins = 60;
        wallboxBLE._lastAutolockMin = mins;  // remember for the next switch ON
        wallboxBLE.enqueueRequest(bapi::MET_SET_AUTOLOCK, String(mins * 60).c_str());

    } else if (sub == "eco_mode") {
        // HA sends: "Off", "Full Green (Solar Only)", "Solar + Grid".
        // Documented Wallbox eco_smart enum (cloud API + community libs, and
        // measured on-charger in #38): esm 0 = Eco (blends grid + solar),
        // 1 = Full Green (solar surplus only). There is NO esm 2 — the old
        // code sent 2 for "Solar + Grid" and the charger silently ignored it
        // (behaved like Full Green, never blending grid). So "Solar + Grid" is
        // Eco => esm 0. The ese master flag is what turns Eco-Smart on/off.
        String s = payload;
        // Preserve the user's solar target instead of forcing it to 100 %:
        // hard-coding `esp` here silently wiped whatever percentage the user
        // had configured (and, with the eco_power write broken below, left no
        // way to set it back from HA). The web UI already replays the current
        // value in saveEco(); do the same from the last settings poll.
        String esp = String(wallboxBLE.lastEcoPct());
        if (s == "Off") {
            // Disabling: the charger ignores an `esm` change that arrives
            // together with ese=0, leaving `esm` stuck at its previous value
            // (which then reads back as a phantom mode). Send with the master
            // flag still ON first so the write is accepted, then drop the flag
            // — this leaves the charger at {ese:0} = Eco-Smart off (#29).
            String on  = "{\"esm\":0,\"ese\":1,\"esp\":" + esp + "}";
            String off = "{\"esm\":0,\"ese\":0,\"esp\":" + esp + "}";
            wallboxBLE.enqueueRequest(bapi::MET_SET_ECO_SMART, on.c_str());
            wallboxBLE.enqueueRequest(bapi::MET_SET_ECO_SMART, off.c_str());
        } else {
            int esm = s.startsWith("Full Green") ? 1 : 0;   // "Solar + Grid" => Eco => 0
            String p = "{\"esm\":" + String(esm) + ",\"ese\":1,\"esp\":" + esp + "}";
            Log.printf("[CMD] eco_mode '%s' -> s_ecos esm=%d ese=1 esp=%s\n",
                       s.c_str(), esm, esp.c_str());
            wallboxBLE.enqueueRequest(bapi::MET_SET_ECO_SMART, p.c_str());
        }

    } else if (sub == "eco_power") {
        int pct = atoi(payload);
        if (pct < 0) pct = 0; if (pct > 100) pct = 100;
        // s_ecos needs all three fields — a lone {"esp":N} is silently
        // rejected on charger fw 6.11.x, exactly like the {mode,esp} payload
        // the web UI used to send (see the comment in saveEco(), wb_web.cpp).
        // Replay the last polled mode *and* master flag: writing the solar
        // target must not switch Eco-Smart on behind the user's back.
        String p = "{\"esm\":" + String(wallboxBLE.lastEcoMode()) +
                   ",\"ese\":" + String(wallboxBLE.lastEcoEnabled()) +
                   ",\"esp\":" + String(pct) + "}";
        wallboxBLE.enqueueRequest(bapi::MET_SET_ECO_SMART, p.c_str());

    } else if (sub == "power_sharing") {
        String s = payload; s.toLowerCase();
        int en = (s == "1" || s == "on" || s == "true") ? 1 : 0;
        // s_psh is a whole-record replace: a bare {"dyps":en} zeroes the omitted
        // mcpp/minI/nchg and, with nchg=0, the charger even rejects the dyps
        // change (#181). Rebuild the full record from the last g_psh poll.
        String p = "{\"dyps\":" + String(en) +
                   ",\"mcpp\":" + String(wallboxBLE.lastPshMcpp()) +
                   ",\"minI\":" + String(wallboxBLE.lastPshMinI()) +
                   ",\"nchg\":" + String(wallboxBLE.lastPshNchg()) + "}";
        wallboxBLE.enqueueRequest(bapi::MET_SET_POWER_SHARE, p.c_str());

    } else if (sub == "phase_switch") {
        String s = payload; s.toLowerCase();
        int en = (s == "1" || s == "on" || s == "true") ? 1 : 0;
        String p = "{\"enabled\":" + String(en) + "}";
        wallboxBLE.enqueueRequest(bapi::MET_SET_PHASE, p.c_str());

    } else if (sub == "timezone") {
        // HA sends the timezone string directly
        String p = "{\"timezone\":\"" + String(payload) + "\"}";
        wallboxBLE.enqueueRequest(bapi::MET_SET_TIMEZONE, p.c_str());

    } else {
        Log.printf("[CMD] Unknown command: %s\n", subtopic);
        return;  // unknown — don't bother nudging the poll
    }

    // Any command that reached this point may have changed charger
    // state. Tell the BLE task to re-run its realtime + settings poll
    // on the very next iteration so HA picks up the new state in
    // ~150 ms instead of bouncing through the regular-cadence window.
    wallboxBLE.requestSettingsRepoll();
}

void WallboxMQTT::publishStatus(const String& json) {
    if (!isConnected()) return;
    String topic = statusTopic();
    _client->beginPublish(topic.c_str(), json.length(), false);
    _client->print(json);
    _client->endPublish();
}

void WallboxMQTT::publishRealtime(const String& json) {
    if (!isConnected()) return;
    String topic = realtimeTopic();
    _client->beginPublish(topic.c_str(), json.length(), false);
    _client->print(json);
    _client->endPublish();
}

void WallboxMQTT::publishCarConnected(const String& statusJson, const String& realtimeJson) {
    if (!isConnected()) return;
    int st = -1, cs = -1;
    if (!statusJson.isEmpty()) {
        JsonDocument sd;
        if (deserializeJson(sd, statusJson) == DeserializationError::Ok)
            st = sd["r"]["st"] | -1;
    }
    if (!realtimeJson.isEmpty()) {
        JsonDocument rd;
        if (deserializeJson(rd, realtimeJson) == DeserializationError::Ok)
            cs = rd["r"]["charger_status"] | -1;
    }
    // No status yet (a realtime reply can land first after boot): leave the
    // retained value alone rather than publish a false OFF (#89 follow-up).
    if (!wb_car_state::known(wb_car_state::fromStatus(st, false))) return;
    bool connected = WallboxBLE::carConnectedFromCodes(st, cs, wallboxBLE.isLegacyPulsar());
    String topic = baseTopic() + "/car_connected";
    _client->publish(topic.c_str(), connected ? "ON" : "OFF", true);  // retain
}

void WallboxMQTT::publishSettings(const String& json) {
    if (!isConnected()) return;
    String topic = baseTopic() + "/settings";
    _client->beginPublish(topic.c_str(), json.length(), true);  // retain
    _client->print(json);
    _client->endPublish();
}

void WallboxMQTT::publishAvailability(bool online) {
    if (!isConnected()) return;
    String topic = availTopic();
    _client->publish(topic.c_str(), online ? "online" : "offline", true);
}

// Failsafe state: <base>/failsafe, retained JSON (wb_failsafe::stateJson()).
void WallboxMQTT::publishFailsafe() {
    if (!isConnected() || !wb_failsafe::enabled()) return;
    String json = wb_failsafe::stateJson();
    String topic = baseTopic() + "/failsafe";
    _client->publish(topic.c_str(), json.c_str(), true);
}

// HA discovery for the failsafe: a problem binary_sensor, a reason sensor and
// a heartbeat-age sensor on the same device. Published on every (re)connect.
// With the failsafe off, the retained configs are cleared so HA drops the
// entities after the setting is turned off.
// Whether this gateway has published the failsafe discovery configs, kept in
// NVS so a gateway that never enabled the failsafe publishes nothing at all,
// and one that had it on clears its three entities once after it is turned
// off (not on every reconnect).
static bool _fsDiscoveryPublished() {
    Preferences p;
    if (!p.begin("wbfs", true)) return false;
    bool v = p.getBool("disc", false);
    p.end();
    return v;
}
static void _setFsDiscoveryPublished(bool v) {
    if (_fsDiscoveryPublished() == v) return;   // no flash write when unchanged
    Preferences p;
    if (!p.begin("wbfs", false)) return;
    p.putBool("disc", v);
    p.end();
}

void WallboxMQTT::_sendFailsafeDiscovery() {
    if (!isConnected()) return;
    const WBConfig& cfg = configMgr.get();
    if (!cfg.haDiscoveryEnabled) return;
    String topic = cfg.haDiscoveryPrefix + "/binary_sensor/" + cfg.haDeviceId + "/failsafe_active/config";
    String pre = cfg.haDiscoveryPrefix + "/sensor/" + cfg.haDeviceId;
    if (!wb_failsafe::enabled()) {
        if (!_fsDiscoveryPublished()) return;   // nothing to clear
        _client->publish(topic.c_str(), "", true);
        _client->publish((pre + "/failsafe_reason/config").c_str(), "", true);
        _client->publish((pre + "/failsafe_heartbeat_age/config").c_str(), "", true);
        _setFsDiscoveryPublished(false);
        return;
    }
    String st = baseTopic() + "/failsafe";
    _discPrep();
    g_discDoc["name"] = "Failsafe Active";
    g_discDoc["unique_id"] = cfg.haDeviceId + "_failsafe_active";
    g_discDoc["default_entity_id"] = String("binary_sensor.") + cfg.haDeviceId + "_failsafe_active";
    g_discDoc["state_topic"] = st;
    g_discDoc["value_template"] = "{{ 'ON' if value_json.active else 'OFF' }}";
    g_discDoc["device_class"] = "problem";
    g_discDoc["icon"] = "mdi:shield-alert";
    g_discDoc["availability_topic"] = availTopic();   // same as the reason/age sensors
    populateDeviceBlock(g_discDoc["device"].to<JsonObject>());
    _discSerializeAndPublish(*_client, topic);
    publishDiscoveryEntity(*_client, "sensor", "failsafe_reason", "Failsafe Reason",
        "mdi:shield-search", st.c_str(), "{{ value_json.reason }}",
        nullptr, nullptr, nullptr, nullptr, "diagnostic");

    // Heartbeat Age: hb_age_s is null until the first heartbeat, which a
    // duration sensor would log as non-numeric. A second availability source
    // on the same topic keeps it unavailable until there is a number.
    _discPrep();
    g_discDoc["name"] = "Failsafe Heartbeat Age";
    g_discDoc["unique_id"] = cfg.haDeviceId + "_failsafe_heartbeat_age";
    g_discDoc["default_entity_id"] = String("sensor.") + cfg.haDeviceId + "_failsafe_heartbeat_age";
    g_discDoc["state_topic"] = st;
    g_discDoc["value_template"] = "{{ value_json.hb_age_s }}";
    g_discDoc["icon"] = "mdi:heart-pulse";
    g_discDoc["unit_of_measurement"] = "s";
    g_discDoc["device_class"] = "duration";
    g_discDoc["state_class"] = "measurement";
    g_discDoc["entity_category"] = "diagnostic";
    JsonArray av = g_discDoc["availability"].to<JsonArray>();
    av.add<JsonObject>()["topic"] = availTopic();
    JsonObject hbAv = av.add<JsonObject>();
    hbAv["topic"] = st;
    hbAv["value_template"] = "{{ 'online' if value_json.hb_age_s is number else 'offline' }}";
    g_discDoc["availability_mode"] = "all";
    populateDeviceBlock(g_discDoc["device"].to<JsonObject>());
    _discSerializeAndPublish(*_client, pre + "/failsafe_heartbeat_age/config");

    _setFsDiscoveryPublished(true);
}

void WallboxMQTT::publishResponse(const char* method, const String& json) {
    if (!isConnected()) return;
    // Never publish an empty payload — HA renders it as state '' and a numeric
    // sensor bound to the topic (e.g. ble_rssi on response/gateway) logs
    // "Invalid state message ''" (#31). Callers mostly guard already; this is
    // the belt-and-suspenders backstop so no path can emit an empty state.
    if (json.isEmpty()) return;
    String topic = baseTopic() + "/response/" + method;
    _client->beginPublish(topic.c_str(), json.length(), false);
    _client->print(json);
    _client->endPublish();
}

// ---- HA Auto-Discovery ----

// =================== HA Discovery state machine ====================
//
// sendDiscovery() ARMS the state machine: populates _discTopics from
// the current config and resets _discoveryIndex to 0. Returns instantly.
// Then on every main-loop iteration (post-MQTT-connected), the main
// task calls tickDiscovery() which publishes EXACTLY ONE entity from
// the switch below and increments the index. When the index reaches
// kDiscoveryCount, the index is set to SIZE_MAX (idle/complete).
//
// Why: PubSubClient is sync. A single ~60-entity burst on a wedged
// broker can compound to tens-of-seconds wall-clock as each
// publish hits the TCP write timeout in series — peter-mcc saw
// loop_max_ms = 80,000 ms overnight with 2.5.1. Per-tick publishing
// bounds the per-iteration cost to ONE publish, so the worst-case
// loop_max_ms during a broker outage is about one stalled write (~10 s),
// after which WbMqttNetClient closes the socket (wb_mqtt_net.h).
//
// On HA's side, autodiscovery is per-message — entities are merged
// by `identifiers` from each payload's device block, so partial bursts
// are safe; HA just gradually populates the device page.
void WallboxMQTT::sendDiscovery() {
    // When HA discovery is disabled (user drives HA via the HACS Integration),
    // run the state machine in CLEARING mode: publish empty retained payloads
    // to each config topic so HA removes the MQTT entities cleanly.
    _discoveryClearing = !configMgr.get().haDiscoveryEnabled;
    Log.printf("[MQTT] HA discovery armed (%s) — one entity per main-loop tick\n",
               _discoveryClearing ? "CLEARING — discovery disabled" : "publishing");

    // ---- 2.6.0 cleanup: remove discovery for entities that we no
    // longer publish, so existing HA installs don't keep showing them
    // as stale entities. Empty retained payload to the discovery topic
    // is HA's documented "delete this entity" mechanism.
    {
        const WBConfig& cfg = configMgr.get();
        // Status Code (raw) — was case 9 in older code, dropped in
        // 2.6.0 as truly debug-only (the friendly Charger Status
        // sensor is the canonical user-facing value).
        String stale = cfg.haDiscoveryPrefix + "/sensor/" + cfg.haDeviceId + "/charger_status_code/config";
        _client->publish(stale.c_str(), "", true);
        // v3.2.0: "Green Energy" (was value_json.r.gen/100) removed — r_dat.gen is
        // the sticky schedule/eco override FLAG on MAX/Plus, not accumulated green
        // energy (reads 0 during a real Eco-Smart solar session). The authoritative
        // per-session green is the r_lse "Green Energy (Session)" sensor.
        String staleGreen = cfg.haDiscoveryPrefix + "/sensor/" + cfg.haDeviceId + "/green_energy/config";
        _client->publish(staleGreen.c_str(), "", true);
    }

    // Populate the topic cache once per arm. The switch cases read
    // from _discTopics by reference.
    _discTopics.sTopic   = statusTopic();
    _discTopics.rTopic   = realtimeTopic();
    _discTopics.gTopic   = baseTopic() + "/response/gateway";
    _discTopics.mTopic   = baseTopic() + "/response/meter";
    _discTopics.nTopic   = baseTopic() + "/response/notifications";
    _discTopics.setTopic = baseTopic() + "/settings";
    _discTopics.lseTopic = baseTopic() + "/response/r_lse";

    String cPrefix = cmdPrefix();
    _discTopics.cmdCurrent       = cPrefix + "current";
    _discTopics.cmdCharging      = cPrefix + "charging";
    _discTopics.cmdLock          = cPrefix + "lock";
    _discTopics.cmdReboot        = cPrefix + "reboot";
    _discTopics.cmdRebootGateway = cPrefix + "reboot_gateway";
    _discTopics.cmdAutolockEnable= cPrefix + "autolock_enable";
    _discTopics.cmdAutolockTime  = cPrefix + "autolock_time";
    _discTopics.cmdEcoMode       = cPrefix + "eco_mode";
    _discTopics.cmdEcoPower      = cPrefix + "eco_power";
    _discTopics.cmdPowerShare    = cPrefix + "power_sharing";
    _discTopics.cmdPhaseSwitch   = cPrefix + "phase_switch";
    _discTopics.cmdHalo          = cPrefix + "halo";
    _discTopics.cmdTimezone      = cPrefix + "timezone";
    _discTopics.cmdResumeSched   = cPrefix + "resume_schedule";

    _discoveryIndex = 0;
}

void WallboxMQTT::tickDiscovery() {
    if (_discoveryIndex == SIZE_MAX) return;
    if (!isConnected()) return;
    if (_discoveryIndex >= kDiscoveryCount) {
        Log.printf("[MQTT] HA discovery published (%u entities)\n", (unsigned)kDiscoveryCount);
        _discoveryIndex = SIZE_MAX;
        return;
    }

#if WB_DISCOVERY_TABLE_DRIVEN
    // 3.0 task #77 — dispatch via the static kEntries[] table at the
    // bottom of this TU. Legacy 57-case switch removed; payloads were
    // verified byte-identical (56/56) before the cutover.
    _tickDiscoveryFromTable(_discoveryIndex);
    _discoveryIndex++;
#else
    // Emergency rollback path. The legacy switch was deleted in 3.0;
    // building with =0 silently no-ops discovery (HA will not see any
    // entities). Restore the switch from git history if you actually
    // need this branch — see commit history for src/wb_mqtt.cpp around
    // the 3.0 release.
    _discoveryIndex = SIZE_MAX;
#endif
}


// =====================================================================
// 3.0 task #77 — table-driven dispatcher + entry table.
//
// The legacy 57-case switch was removed in 3.0 after byte-identical
// verification (56/56 HA discovery payloads matched across both
// paths via mosquitto_sub + JSON diff). Each row in kEntries[] below
// corresponds to one HA entity. Slot 9 is intentionally a NOOP — it
// was a raw-status-code sensor dropped in 2.6.0 and the slot is kept
// to avoid renumbering subsequent entries.
//
// To add an entity: append a row, bump kDiscoveryCount, rebuild.
// The static_assert at the bottom of this block guards against the
// table and the count diverging.
// =====================================================================

namespace wb_disc {

const DiscoveryEntry kEntries[] = {
    // ----- Group 1: r_dat / r_sta sensors (cases 0-12) -----

    /*  0 */ { EntityKind::SENSOR, "charging_power", "Charging Power", "mdi:flash",
               TopicSlot::STATUS, "{{ value_json.r.cp | round(2) }}",
               "kW", "power", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /*  1 */ { EntityKind::SENSOR, "current_l1", "Charging Current L1", "mdi:current-ac",
               TopicSlot::STATUS, "{{ (value_json.r.L1 / 10) | round(1) }}",
               "A", "current", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /*  2 */ { EntityKind::SENSOR, "current_l2", "Charging Current L2", "mdi:current-ac",
               TopicSlot::STATUS, "{{ (value_json.r.L2 / 10) | round(1) }}",
               "A", "current", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /*  3 */ { EntityKind::SENSOR, "current_l3", "Charging Current L3", "mdi:current-ac",
               TopicSlot::STATUS, "{{ (value_json.r.L3 / 10) | round(1) }}",
               "A", "current", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /*  4 */ { EntityKind::SENSOR, "energy_session", "Session Energy", "mdi:lightning-bolt",
               TopicSlot::STATUS, "{{ (value_json.r.en / 100) | round(2) }}",
               "kWh", "energy", "total_increasing", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /*  5 */ { EntityKind::SENSOR, "grid_energy", "Grid Energy", "mdi:transmission-tower",
               // r_sta.grid is in Wh (÷1000 → kWh), NOT the 10-Wh units its
               // siblings en/gen use. The old ÷100 read exactly 10x too high;
               // confirmed on both a Pulsar Plus (6.7.41) and a MAX Pro, where
               // grid_energy tracked 10.0x the grid_energy_session sensor (#52).
               TopicSlot::STATUS, "{{ (value_json.r.grid / 1000) | round(2) }}",
               "kWh", "energy", "total_increasing", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // (green_energy from r_dat.gen removed in v3.2.0 — gen is the override flag,
    //  not energy; see the stale-cleanup above and r_lse "Green Energy (Session)".)

    /*  6 */ { EntityKind::SENSOR, "discharge_energy", "Discharge Energy (V2H)", "mdi:battery-arrow-up",
               // r_dat.den is a sibling of en/grid/gen in the same object → centi-kWh
               // (÷100), NOT ÷1000. Was ÷1000 (10× low) and disagreed with the
               // integration's ÷100. Aligned to the r_dat.en convention.
               // (Quasar-only; unverified on hardware — no Quasar in the fleet yet.)
               TopicSlot::STATUS, "{{ (value_json.r.den / 100) | round(2) }}",
               "kWh", "energy", "total_increasing", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /*  8 */ { EntityKind::SENSOR, "status", "Charger Status", "mdi:ev-station",
               TopicSlot::STATUS,
               "{% set s = value_json.r.st %}"
               "{% set m = {0:'Ready',1:'Charging',2:'Waiting for Car',3:'Waiting for Schedule',"
               "4:'Paused',5:'Charge Complete',6:'Locked',7:'Error',"
               "8:'Waiting for Current Allocation',9:'Power Sharing Not Configured',"
               "10:'Queued (Power Boost)',11:'Discharging',12:'Waiting for MID Auth',"
               "13:'MID Safety Margin Exceeded',14:'OCPP Unavailable',15:'OCPP Finishing',"
               "16:'OCPP Reserved',17:'Updating',18:'Queued (Eco-Smart)',"
               "19:'Connected (No Current)'} %}"
               "{{ m.get(s, 'Code ' ~ s) }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /*  9 */ { EntityKind::NOOP, nullptr, nullptr, nullptr,
               TopicSlot::NONE, nullptr,
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 10 */ { EntityKind::SENSOR, "lock_status", "Lock Status", "mdi:lock",
               TopicSlot::REALTIME,
               "{% if value_json.r.lock_status == 0 %}Unlocked{% else %}Locked{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 11 */ { EntityKind::SENSOR, "max_available_current", "Max Available Current", "mdi:current-ac",
               TopicSlot::REALTIME, "{{ value_json.r.max_available_current }}",
               "A", nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 12 */ { EntityKind::SENSOR, "ocpp_status", "OCPP Status", "mdi:lan-connect",
               TopicSlot::REALTIME,
               "{% set s = value_json.r.ocpp_status %}"
               "{% if s == 0 %}Not Available{% elif s == 1 %}Not Configured{% elif s == 2 %}Connected{% elif s == 3 %}Charging{% else %}Code {{ s }}{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // ----- Special: case 13 — car_connected (CUSTOM inline JSON) -----

    /* 13 */ { EntityKind::CUSTOM, "car_connected", nullptr, nullptr,
               TopicSlot::NONE, nullptr,
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // ----- Group 2: main controls (cases 14-17) -----

    /* 14 */ { EntityKind::NUMBER, "max_charging_current", "Max Charging Current", "mdi:current-ac",
               TopicSlot::STATUS, "{{ value_json.r.cur }}",
               "A", nullptr, nullptr, nullptr,
               TopicSlot::CMD_CURRENT, 6,32,1, nullptr,
               nullptr, nullptr, nullptr, 0 },

    /* 15 */ { EntityKind::SWITCH, "charging", "Charging", "mdi:ev-station",
               TopicSlot::STATUS,
               "{% if value_json.r.st == 1 %}1{% else %}0{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_CHARGING, 0,0,0, nullptr,
               "start", "stop", nullptr, 0 },

    /* 16 */ { EntityKind::SWITCH, "lock", "Charger Lock", "mdi:lock",
               TopicSlot::REALTIME,
               "{% if value_json.r.lock_status == 1 %}1{% else %}0{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_LOCK, 0,0,0, nullptr,
               "lock", "unlock", nullptr, 0 },

    /* 17 */ { EntityKind::BUTTON, "reboot", "Reboot Charger", "mdi:restart",
               TopicSlot::NONE, nullptr,
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_REBOOT, 0,0,0, nullptr,
               nullptr, nullptr, nullptr, 0 },

    // ----- Group 3: meter + BLE rssi (cases 18-22) -----

    /* 18 */ { EntityKind::SENSOR, "ble_rssi", "BLE Signal", "mdi:bluetooth-connect",
               // default(0): the ONLY numeric GATEWAY sensor that lacked a guard
               // — a missing/unparseable rssi rendered '' and HA logged an
               // "Invalid state message ''" for this signal_strength sensor (#31).
               TopicSlot::GATEWAY, "{{ value_json.rssi | default(0) }}",
               "dBm", "signal_strength", "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 19 */ { EntityKind::SENSOR, "mains_voltage", "Mains Voltage", "mdi:flash-triangle",
               TopicSlot::METER, "{{ value_json.r.v1 }}",
               "V", "voltage", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 20 */ { EntityKind::SENSOR, "grid_power", "Grid Power", "mdi:home-lightning-bolt",
               TopicSlot::METER, "{{ (value_json.r.p1|default(0)) + (value_json.r.p2|default(0)) + (value_json.r.p3|default(0)) }}",
               "W", "power", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 21 */ { EntityKind::SENSOR, "meter_current", "House Current", "mdi:current-ac",
               TopicSlot::METER, "{{ (value_json.r.c1 / 10) | round(1) }}",
               "A", "current", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // EM340 / Power-Boost meter detail (r_dca): per-phase power, mains
    // voltage and house current, plus lifetime total energy. Diagnostic-
    // category per-phase (collapsed in HA); the total energy feeds the HA
    // Energy dashboard. Unavailable (auto-hidden via the meterPresent() gate)
    // when no meter accessory is fitted.
    { EntityKind::SENSOR, "grid_power_l1", "Grid Power L1", "mdi:flash",
      TopicSlot::METER, "{{ value_json.r.p1 }}",
      "W", "power", "measurement", "diagnostic",
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },
    { EntityKind::SENSOR, "grid_power_l2", "Grid Power L2", "mdi:flash",
      TopicSlot::METER, "{{ value_json.r.p2 }}",
      "W", "power", "measurement", "diagnostic",
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },
    { EntityKind::SENSOR, "grid_power_l3", "Grid Power L3", "mdi:flash",
      TopicSlot::METER, "{{ value_json.r.p3 }}",
      "W", "power", "measurement", "diagnostic",
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },
    { EntityKind::SENSOR, "mains_voltage_l2", "Mains Voltage L2", "mdi:sine-wave",
      TopicSlot::METER, "{{ value_json.r.v2 }}",
      "V", "voltage", "measurement", "diagnostic",
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },
    { EntityKind::SENSOR, "mains_voltage_l3", "Mains Voltage L3", "mdi:sine-wave",
      TopicSlot::METER, "{{ value_json.r.v3 }}",
      "V", "voltage", "measurement", "diagnostic",
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },
    { EntityKind::SENSOR, "house_current_l2", "House Current L2", "mdi:current-ac",
      TopicSlot::METER, "{{ (value_json.r.c2 / 10) | round(1) }}",
      "A", "current", "measurement", "diagnostic",
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },
    { EntityKind::SENSOR, "house_current_l3", "House Current L3", "mdi:current-ac",
      TopicSlot::METER, "{{ (value_json.r.c3 / 10) | round(1) }}",
      "A", "current", "measurement", "diagnostic",
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },
    { EntityKind::SENSOR, "meter_energy", "Meter Total Energy", "mdi:counter",
      TopicSlot::METER, "{{ (value_json.r.e / 1000) | round(2) }}",
      "kWh", "energy", "total_increasing", nullptr,
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 22 */ { EntityKind::SENSOR, "meter_total_energy", "Lifetime Energy", "mdi:counter",
               TopicSlot::METER, "{{ (value_json.r.e / 1000) | round(1) }}",
               "kWh", "energy", "total_increasing", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // ----- Group 4: notifications + settings entities (cases 23-32) -----

    /* 23 */ { EntityKind::SENSOR, "notification_count", "Active Notifications", "mdi:bell-alert-outline",
               TopicSlot::NOTIFS, "{{ value_json.count }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 24 */ { EntityKind::SENSOR, "notification_latest", "Latest Notification", "mdi:bell-outline",
               TopicSlot::NOTIFS, "{{ value_json.latest or 'None' }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 25 */ { EntityKind::SWITCH, "autolock", "Auto Lock", "mdi:lock-clock",
               TopicSlot::SETTINGS,
               "{% if value_json.autolock == 1 %}1{% else %}0{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_AUTOLOCK_EN, 0,0,0, nullptr,
               "1", "0", nullptr, 0 },

    /* 26 */ { EntityKind::NUMBER, "autolock_time", "Auto Lock Timeout", "mdi:timer-lock",
               TopicSlot::SETTINGS,
               "{{ value_json.autolock_time | default(1) }}",
               "min", nullptr, nullptr, nullptr,
               TopicSlot::CMD_AUTOLOCK_TIME, 1,60,1, "box",
               nullptr, nullptr, nullptr, 0 },

    /* 27 */ { EntityKind::SELECT, "eco_mode", "Eco Smart Mode", "mdi:solar-power",
               TopicSlot::SETTINGS,
               "{% set m = value_json.eco_mode | default(0) %}"
               "{% if m == 0 %}Off{% elif m == 1 %}Full Green (Solar Only){% elif m == 2 %}Solar + Grid{% else %}Off{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_ECO_MODE, 0,0,0, nullptr,
               nullptr, nullptr, kEcoOptions, 3 },

    /* 28 */ { EntityKind::NUMBER, "eco_power", "Eco Smart Solar %", "mdi:percent",
               TopicSlot::SETTINGS, "{{ value_json.eco_power | default(100) }}",
               "%", nullptr, nullptr, nullptr,
               TopicSlot::CMD_ECO_POWER, 0,100,5, nullptr,
               nullptr, nullptr, nullptr, 0 },

    /* 29 */ { EntityKind::SWITCH, "power_sharing", "Dynamic Power Sharing", "mdi:transit-connection-variant",
               TopicSlot::SETTINGS,
               "{% if value_json.power_sharing == 1 %}1{% else %}0{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_POWER_SHARE, 0,0,0, nullptr,
               "1", "0", nullptr, 0 },

    /* 30 */ { EntityKind::SWITCH, "phase_switch", "Phase Switch", "mdi:numeric-3-circle",
               TopicSlot::SETTINGS,
               "{% if value_json.phase_switch == 1 %}1{% else %}0{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_PHASE_SWITCH, 0,0,0, nullptr,
               "1", "0", nullptr, 0 },

    /* 31 */ { EntityKind::SELECT, "halo", "Halo LED", "mdi:led-on",
               TopicSlot::SETTINGS,
               "{% set h = value_json.halo | default(2) %}"
               "{% if h == 0 %}Off{% elif h == 1 %}Low{% elif h == 2 %}Medium{% else %}High{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_HALO, 0,0,0, nullptr,
               nullptr, nullptr, kHaloOptions, 4 },

    /* 32 */ { EntityKind::SELECT, "timezone", "Timezone", "mdi:earth",
               TopicSlot::SETTINGS, "{{ value_json.timezone | default('UTC') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_TIMEZONE, 0,0,0, nullptr,
               nullptr, nullptr, kTzOptions,
               (int)(sizeof(kTzOptions) / sizeof(kTzOptions[0])) },

    // ----- Group 5: charger details from gTopic (cases 33-45) -----

    /* 33 */ { EntityKind::SENSOR, "gateway_ip", "Gateway IP", "mdi:ip-network",
               TopicSlot::GATEWAY, "{{ value_json.ip | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 34 */ { EntityKind::SENSOR, "dev_name", "Charger Name", "mdi:tag",
               TopicSlot::GATEWAY, "{{ value_json.dev_name | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 35 */ { EntityKind::SENSOR, "dev_mfg", "Charger Manufacturer", "mdi:factory",
               TopicSlot::GATEWAY, "{{ value_json.dev_mfg | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 36 */ { EntityKind::SENSOR, "dev_model", "BLE Radio Model", "mdi:chip",
               TopicSlot::GATEWAY, "{{ value_json.dev_model | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 37 */ { EntityKind::SENSOR, "dev_fw", "BLE Module FW", "mdi:cog",
               TopicSlot::GATEWAY, "{{ value_json.dev_fw | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 38 */ { EntityKind::SENSOR, "chg_app_fw", "Charger Firmware", "mdi:package-variant-closed",
               TopicSlot::GATEWAY, "{{ value_json.chg_app_fw | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 39 */ { EntityKind::SENSOR, "chg_project", "Charger Project", "mdi:tag-outline",
               TopicSlot::GATEWAY, "{{ value_json.chg_project | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 40 */ { EntityKind::SENSOR, "chg_sessions", "Total Charging Sessions", "mdi:counter",
               TopicSlot::GATEWAY,
               "{% if value_json.chg_sessions is none %}None{% else %}{{ value_json.chg_sessions }}{% endif %}",
               nullptr, nullptr, "total_increasing", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 41 */ { EntityKind::SENSOR, "chg_power_boost", "Power Boost Limit", "mdi:home-lightning-bolt-outline",
               TopicSlot::GATEWAY, "{{ value_json.chg_power_boost | default(0) }}",
               "A", "current", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 42 */ { EntityKind::BINARY_SENSOR, "chg_lock_state", "Lock State", "mdi:lock",
               TopicSlot::GATEWAY,
               "{% if value_json.chg_lock_state == 0 %}ON{% else %}OFF{% endif %}",
               nullptr, "lock", nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 43 */ { EntityKind::SENSOR, "chg_net_ssid", "Charger WiFi SSID", "mdi:wifi",
               TopicSlot::GATEWAY, "{{ value_json.chg_net_ssid | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 44 */ { EntityKind::SENSOR, "chg_net_ip", "Charger IP", "mdi:ip-network-outline",
               TopicSlot::GATEWAY, "{{ value_json.chg_net_ip | default('') }}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 45 */ { EntityKind::SENSOR, "chg_net_signal", "Charger WiFi Signal", "mdi:wifi",
               TopicSlot::GATEWAY, "{{ value_json.chg_net_signal | default(0) }}",
               "%", nullptr, "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // ----- Group 6: diagnostic-category entities (cases 46-56) -----

    /* 46 */ { EntityKind::SENSOR, "gateway_fw", "Gateway Firmware", "mdi:package-variant",
               TopicSlot::GATEWAY, "{{ value_json.fw | default('') }}",
               nullptr, nullptr, nullptr, "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 47 */ { EntityKind::SENSOR, "boot_reason", "Last Boot Reason", "mdi:restart",
               TopicSlot::GATEWAY, "{{ value_json.boot_reason | default('unknown') }}",
               nullptr, nullptr, nullptr, "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 48 */ { EntityKind::SENSOR, "max_reentry", "Reentry Tripwire", "mdi:shield-bug-outline",
               TopicSlot::GATEWAY, "{{ value_json.max_reentry | default(1) }}",
               nullptr, nullptr, nullptr, "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 49 */ { EntityKind::SENSOR, "tokens", "Rate-Limit Tokens", "mdi:gauge",
               TopicSlot::GATEWAY, "{{ value_json.tokens | default(0) }}",
               nullptr, nullptr, "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 50 */ { EntityKind::SENSOR, "loop_max_ms", "Loop Max ms", "mdi:timer-alert-outline",
               TopicSlot::GATEWAY, "{{ value_json.loop_max_ms | default(0) }}",
               "ms", "duration", "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 51 */ { EntityKind::SENSOR, "heap_min_ever", "Heap Min Watermark", "mdi:memory",
               TopicSlot::GATEWAY, "{{ value_json.heap_min_ever | default(0) }}",
               "B", nullptr, "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 52 */ { EntityKind::SENSOR, "heap_free", "Heap Free", "mdi:memory",
               TopicSlot::GATEWAY, "{{ value_json.heap | default(0) }}",
               "B", nullptr, "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 53 */ { EntityKind::SENSOR, "gw_uptime", "Gateway Uptime", "mdi:clock-outline",
               TopicSlot::GATEWAY, "{{ value_json.uptime | default(0) }}",
               "s", "duration", "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 54 */ { EntityKind::SENSOR, "ble_paused", "BLE Paused", "mdi:bluetooth-off",
               TopicSlot::GATEWAY,
               "{% if value_json.ble_paused %}Yes ({{ value_json.ble_pause_remaining_s }}s remaining){% else %}No{% endif %}",
               nullptr, nullptr, nullptr, "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 55 */ { EntityKind::SENSOR, "chg_grounding", "Charger Grounding", "mdi:earth",
               TopicSlot::GATEWAY, "{{ value_json.chg_grounding | default('Unknown') }}",
               nullptr, nullptr, nullptr, "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 56 */ { EntityKind::SENSOR, "wifi_rssi", "WiFi Signal", "mdi:wifi",
               TopicSlot::GATEWAY, "{{ value_json.wifi_rssi | default(0) }}",
               "dBm", "signal_strength", "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // ESP32-S3 internal die temperature — diagnostic, for spotting thermal
    // issues (hot enclosure/garage) rather than guessing (#162).
    { EntityKind::SENSOR, "chip_temp", "Gateway Temperature", "mdi:thermometer",
      // Render empty (→ HA "unavailable") when chip_temp is null — hardware
      // without a real internal temp sensor (classic ESP32/WROOM) emits null so
      // this shows unavailable instead of a fake 0 °C.
      TopicSlot::GATEWAY, "{% if value_json.chip_temp is not none %}{{ value_json.chip_temp | round(1) }}{% endif %}",
      "°C", "temperature", "measurement", "diagnostic",
      TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // Surfaces the Wallbox app's "Schedule paused" + "Solar charging
    // paused" labels. The `gen` field in r_dat is the sticky
    // manual-override flag: 0 = schedule armed (will fire normally),
    // non-zero = schedule paused (override active, regardless of
    // whether the charger is currently charging or stopped). Only the
    // Wallbox app's Resume action clears it back to 0; pressing Start
    // or Stop in our gateway does NOT change it. ON = paused.
    /* 57 */ { EntityKind::BINARY_SENSOR, "schedule_paused", "Schedule Paused", "mdi:calendar-clock",
               // Model-aware override signal from the gateway payload (r_lse
               // control_mode). Was value_json.r.gen on STATUS — green energy on
               // the MAX Pro, so it false-tripped ON whenever solar-charging.
               TopicSlot::GATEWAY,
               "{% if value_json.schedule_paused %}ON{% else %}OFF{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // Button-press of "Resume Schedule" -> publishes any payload to
    // the resume_schedule command topic; the MQTT callback routes
    // that to s_cmode {"mode":0} which clears r_dat.gen back to 0.
    /* 58 */ { EntityKind::BUTTON, "resume_schedule", "Resume Schedule", "mdi:play-circle",
               TopicSlot::NONE, nullptr,
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_RESUME_SCHEDULE, 0,0,0, nullptr,
               nullptr, nullptr, nullptr, 0 },

    // ----- Group N: live-session energy (r_lse) entities (cases 59-63) -----
    // Backed by response/r_lse, published with user_id stripped at the BLE
    // layer. Per-session counters reset when a new session starts, so they
    // are MEASUREMENT not total_increasing.

    /* 59 */ { EntityKind::SENSOR, "green_energy_session", "Green Energy (Session)", "mdi:solar-power",
               TopicSlot::LSE, "{{ value_json.r.green_energy | round(2) }}",
               // total_increasing (not measurement): HA rejects measurement for
               // device_class energy; per-session kWh resets each session and
               // accumulates within it, which total_increasing models (#14).
               "kWh", "energy", "total_increasing", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 60 */ { EntityKind::SENSOR, "grid_energy_session", "Grid Energy (Session)", "mdi:transmission-tower",
               TopicSlot::LSE, "{{ value_json.r.grid_energy | round(2) }}",
               "kWh", "energy", "total_increasing", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 61 */ { EntityKind::SENSOR, "surplus_power", "Solar Surplus Power", "mdi:solar-power-variant",
               TopicSlot::LSE, "{{ value_json.r.active_feature.surplus_power | round(2) }}",
               "kW", "power", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 62 */ { EntityKind::SENSOR, "active_feature", "Active Feature", "mdi:cog-outline",
               TopicSlot::LSE, "{{ value_json.r.active_feature.feature }}",
               nullptr, nullptr, "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 63 */ { EntityKind::SENSOR, "control_mode", "Control Mode", "mdi:tune-variant",
               TopicSlot::LSE, "{{ value_json.r.control_mode }}",
               nullptr, nullptr, "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // ----- Charge-reminder engine (#127), gateway-computed from gTopic -----
    // next_scheduled_charge: UTC epoch -> as_datetime gives HA a tz-aware
    // timestamp. When there's no schedule the field is null; render the literal
    // `None` (HA maps it to `unknown`) rather than an empty string — a
    // device_class:timestamp sensor rejects '' and logs "Invalid state message
    // ''" on every 60s gateway publish (#47). Same idiom as chg_sessions below.
    /* 64 */ { EntityKind::SENSOR, "next_scheduled_charge", "Next Scheduled Charge", "mdi:calendar-clock",
               TopicSlot::GATEWAY,
               "{% if value_json.next_scheduled_charge %}{{ value_json.next_scheduled_charge | as_datetime }}{% else %}None{% endif %}",
               nullptr, "timestamp", nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // plug_reminder: ON when a charge is due within the lead window and the
    // car isn't plugged in. The single source a notify blueprint binds to.
    /* 65 */ { EntityKind::BINARY_SENSOR, "plug_reminder", "Plug-In Reminder", "mdi:power-plug-off",
               TopicSlot::GATEWAY,
               "{% if value_json.plug_reminder %}ON{% else %}OFF{% endif %}",
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // ----- Charge-interval capture (#141), gateway-computed from gTopic.
    // MQTT parity with the HACS Integration's charge-log sensors. -----
    /* 66 */ { EntityKind::SENSOR, "last_burst_energy", "Last Charge Burst", "mdi:lightning-bolt",
               TopicSlot::GATEWAY,
               "{{ ((value_json.last_burst_wh | default(0)) / 1000) | round(3) }}",
               // No state_class: a per-burst snapshot, not a cumulative total.
               // HA rejects "measurement" for the energy device_class, and
               // total_increasing would misread a smaller next burst as a reset.
               "kWh", "energy", nullptr, nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 67 */ { EntityKind::SENSOR, "charge_log_count", "Recorded Charge Bursts", "mdi:counter",
               TopicSlot::GATEWAY,
               "{{ value_json.charge_log_count | default(0) }}",
               nullptr, nullptr, "measurement", "diagnostic",
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    // Gateway reboot button alongside "Reboot Charger" so the two are clear (#89).
    /* 76 */ { EntityKind::BUTTON, "reboot_gateway", "Reboot Gateway", "mdi:restart-alert",
               TopicSlot::NONE, nullptr,
               nullptr, nullptr, nullptr, nullptr,
               TopicSlot::CMD_REBOOT_GATEWAY, 0,0,0, nullptr,
               nullptr, nullptr, nullptr, 0 },

    // Live solar / grid split of the car's draw (discussion #10). The gateway
    // adds r.solar_power / r.grid_power to the cached r_lse (wb_lse_split).
    /* 77 */ { EntityKind::SENSOR, "solar_charging_power", "Solar Charging Power", "mdi:solar-power",
               TopicSlot::LSE, "{{ value_json.r.solar_power | default(0) | round(2) }}",
               "kW", "power", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },

    /* 78 */ { EntityKind::SENSOR, "grid_charging_power", "Grid Charging Power", "mdi:transmission-tower-import",
               TopicSlot::LSE, "{{ value_json.r.grid_power | default(0) | round(2) }}",
               "kW", "power", "measurement", nullptr,
               TopicSlot::NONE, 0,0,0, nullptr, nullptr, nullptr, nullptr, 0 },
};

const size_t kEntryCount = sizeof(kEntries) / sizeof(kEntries[0]);

// Compile-time invariant: the table must have exactly the same number
// of slots as the legacy switch. If you add/remove a row above without
// updating kDiscoveryCount (or vice versa), this fails at build time.
static_assert(kEntryCount == kDiscoveryCount,
              "wb_disc::kEntries[] size diverged from kDiscoveryCount — "
              "keep the table and the legacy switch in lock-step until "
              "the migration is complete.");

}  // namespace wb_disc

// ---------------------------------------------------------------------
// Topic resolver + table dispatcher.
//
// Only referenced when WB_DISCOVERY_TABLE_DRIVEN is non-zero, but
// always compiled — keeps build correctness honest even with the
// default-off flag, so we catch typos before the flag flips.
// ---------------------------------------------------------------------

static const char* _resolveTopic(wb_disc::TopicSlot slot,
                                 const class WallboxMQTT*) {
    // Lifted into a free function to keep the dispatcher readable; the
    // WallboxMQTT* is reserved for the day the resolver needs anything
    // beyond _discTopics — for now it's unused (the topics live in the
    // instance, but the resolver below uses the friend-pattern via a
    // dedicated accessor).
    (void)slot;
    return nullptr;
}

// HA MQTT-discovery component name for a table entry's kind (CUSTOM is the
// car_connected binary_sensor). Used to build the config topic when clearing.
static const char* _discComponentFor(wb_disc::EntityKind k) {
    using EK = wb_disc::EntityKind;
    switch (k) {
        case EK::SENSOR:        return "sensor";
        case EK::BINARY_SENSOR: return "binary_sensor";
        case EK::NUMBER:        return "number";
        case EK::SWITCH:        return "switch";
        case EK::SELECT:        return "select";
        case EK::BUTTON:        return "button";
        case EK::CUSTOM:        return "binary_sensor";  // car_connected
        case EK::NOOP:          return nullptr;
    }
    return nullptr;
}

// Entities that make no sense on this build's transport. The Ethernet build
// has no WiFi link, so "WiFi Signal" (#56) would be a fake 0 dBm sensor (#62).
static bool _hiddenOnThisTransport(const wb_disc::DiscoveryEntry& e) {
    // objectId is nullptr on NOOP placeholder slots (e.g. #9).
    return wb_net::isWired() && e.objectId && strcmp(e.objectId, "wifi_rssi") == 0;
}

void WallboxMQTT::_tickDiscoveryFromTable(size_t index) {
    if (index >= wb_disc::kEntryCount) return;
    const auto& e = wb_disc::kEntries[index];

    // Discovery disabled (or entity hidden on this transport): delete the
    // entity instead of publishing it. An empty retained payload to the
    // config topic is HA's documented "remove this entity" mechanism.
    // Idempotent on every reconnect.
    if (_discoveryClearing || _hiddenOnThisTransport(e)) {
        const char* comp = _discComponentFor(e.kind);
        if (comp) {
            const WBConfig& cfg = configMgr.get();
            String topic = cfg.haDiscoveryPrefix + "/" + comp + "/"
                         + cfg.haDeviceId + "/" + e.objectId + "/config";
            _client->publish(topic.c_str(), "", true);
        }
        return;
    }

    auto resolve = [&](wb_disc::TopicSlot s) -> const char* {
        switch (s) {
            case wb_disc::TopicSlot::NONE:             return nullptr;
            case wb_disc::TopicSlot::STATUS:           return _discTopics.sTopic.c_str();
            case wb_disc::TopicSlot::REALTIME:         return _discTopics.rTopic.c_str();
            case wb_disc::TopicSlot::GATEWAY:          return _discTopics.gTopic.c_str();
            case wb_disc::TopicSlot::METER:            return _discTopics.mTopic.c_str();
            case wb_disc::TopicSlot::NOTIFS:           return _discTopics.nTopic.c_str();
            case wb_disc::TopicSlot::SETTINGS:         return _discTopics.setTopic.c_str();
            case wb_disc::TopicSlot::LSE:              return _discTopics.lseTopic.c_str();
            case wb_disc::TopicSlot::CMD_CURRENT:      return _discTopics.cmdCurrent.c_str();
            case wb_disc::TopicSlot::CMD_CHARGING:     return _discTopics.cmdCharging.c_str();
            case wb_disc::TopicSlot::CMD_LOCK:         return _discTopics.cmdLock.c_str();
            case wb_disc::TopicSlot::CMD_REBOOT:       return _discTopics.cmdReboot.c_str();
            case wb_disc::TopicSlot::CMD_REBOOT_GATEWAY: return _discTopics.cmdRebootGateway.c_str();
            case wb_disc::TopicSlot::CMD_AUTOLOCK_EN:  return _discTopics.cmdAutolockEnable.c_str();
            case wb_disc::TopicSlot::CMD_AUTOLOCK_TIME:return _discTopics.cmdAutolockTime.c_str();
            case wb_disc::TopicSlot::CMD_ECO_MODE:     return _discTopics.cmdEcoMode.c_str();
            case wb_disc::TopicSlot::CMD_ECO_POWER:    return _discTopics.cmdEcoPower.c_str();
            case wb_disc::TopicSlot::CMD_POWER_SHARE:  return _discTopics.cmdPowerShare.c_str();
            case wb_disc::TopicSlot::CMD_PHASE_SWITCH: return _discTopics.cmdPhaseSwitch.c_str();
            case wb_disc::TopicSlot::CMD_HALO:         return _discTopics.cmdHalo.c_str();
            case wb_disc::TopicSlot::CMD_TIMEZONE:     return _discTopics.cmdTimezone.c_str();
            case wb_disc::TopicSlot::CMD_RESUME_SCHEDULE: return _discTopics.cmdResumeSched.c_str();
        }
        return nullptr;
    };

    const char* st  = resolve(e.stateTopic);
    const char* cmd = resolve(e.commandTopic);

    switch (e.kind) {
        case wb_disc::EntityKind::SENSOR:
            publishDiscoveryEntity(*_client, "sensor", e.objectId, e.name,
                e.icon, st, e.valueTemplate,
                e.unit, e.deviceClass, cmd, e.stateClass, e.category);
            break;
        case wb_disc::EntityKind::BINARY_SENSOR:
            publishDiscoveryEntity(*_client, "binary_sensor", e.objectId, e.name,
                e.icon, st, e.valueTemplate,
                e.unit, e.deviceClass, cmd, e.stateClass, e.category);
            break;
        case wb_disc::EntityKind::NUMBER: {
            // The max-charging-current setpoint's upper bound follows the
            // charger's own reported hardware ceiling (#39) — a fixed 32 A
            // capped 40 A USA Pulsar Plus units. maxCurrentCeiling() falls back
            // to the table's 32 A default when the charger doesn't report one.
            // Discovery re-arms (via _discoveryStale) when the ceiling changes.
            float numMax = (float)e.numMax;
            if (strcmp(e.objectId, "max_charging_current") == 0)
                numMax = (float)wallboxBLE.maxCurrentCeiling();
            publishDiscoveryNumber(*_client, e.objectId, e.name, e.icon,
                cmd, st, e.valueTemplate,
                (float)e.numMin, numMax, (float)e.numStep,
                e.unit, e.numMode);
            break;
        }
        case wb_disc::EntityKind::SWITCH:
            publishDiscoverySwitch(*_client, e.objectId, e.name, e.icon,
                cmd, st, e.valueTemplate,
                e.switchOn, e.switchOff);
            break;
        case wb_disc::EntityKind::SELECT:
            publishDiscoverySelect(*_client, e.objectId, e.name, e.icon,
                cmd, st, e.valueTemplate,
                e.selectOptions, e.selectCount);
            break;
        case wb_disc::EntityKind::BUTTON:
            publishDiscoveryButton(*_client, e.objectId, e.name, e.icon, cmd);
            break;
        case wb_disc::EntityKind::CUSTOM:
            // Case 13 (car_connected): publishDiscoveryEntity doesn't
            // handle binary_sensor with payload_on/off + custom
            // availability_topic, so the legacy switch built the
            // JsonDocument inline. Mirror that here.
            if (strcmp(e.objectId, "car_connected") == 0) {
                const WBConfig& bsCfg = configMgr.get();
                String topic = bsCfg.haDiscoveryPrefix + "/binary_sensor/"
                             + bsCfg.haDeviceId + "/car_connected/config";
                // Use the shared discovery buffer (task #105) instead
                // of a fresh JsonDocument + String per call.
                _discPrep();
                g_discDoc["name"] = "Car Connected";
                g_discDoc["unique_id"] = bsCfg.haDeviceId + "_car_connected";
                // See publishDiscoveryEntity for the object_id ->
                // default_entity_id migration rationale.
                g_discDoc["default_entity_id"] = String("binary_sensor.") + bsCfg.haDeviceId + "_car_connected";
                g_discDoc["state_topic"] = baseTopic() + "/car_connected";
                g_discDoc["payload_on"] = "ON";
                g_discDoc["payload_off"] = "OFF";
                g_discDoc["device_class"] = "plug";
                g_discDoc["availability_topic"] = availTopic();
                g_discDoc["icon"] = "mdi:ev-plug-type2";
                populateDeviceBlock(g_discDoc["device"].to<JsonObject>());
                _discSerializeAndPublish(*_client, topic);
            }
            break;
        case wb_disc::EntityKind::NOOP:
            // Reserved slot (case 9 — formerly raw status code,
            // dropped in 2.6.0). Do nothing; the empty-retained-payload
            // delete is published once in sendDiscovery().
            break;
    }
}
