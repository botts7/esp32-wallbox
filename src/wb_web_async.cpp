#include "wb_web_async.h"
#include "wb_failsafe.h"
#include "wb_netprobe.h"
#include "wb_config.h"
#include "wb_log.h"
#include "wb_version.h"
#include "wb_health.h"
#include "wb_diag.h"
#include "wb_charge_log.h"
#include "wb_coredump.h"
#include "wb_ota_history.h"
#include "wb_ble.h"
#include "wb_web.h"  // for webServer.requestReboot()
#include "bapi.h"     // for MET_* constants used in /api/command
#include "wb_control.h"  // last-command-by tracking for arbitration
#include "wb_heapwatch.h"
#include "wb_cmd.h"      // shared /api/command action resolver (#179)

#if WB_ASYNC_WEB

#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <esp_task_wdt.h>  // TWDT feed during long xTaskNotifyWait slices
#include "_gen_settings_body_gz.h"  // pre-gzipped /settings body (task #75)
#include "_gen_info_body_gz.h"      // pre-gzipped /info body (v3.1 #103)
#include "_gen_dashboard_body_gz.h" // pre-gzipped "/" dashboard body (v3.1 #103)
#include "wb_config_page.h"        // /config shell + pre-gzipped body (#102)
#include "wb_setup_page.h"         // /setup shell + pre-gzipped body (#102)
#include "_gen_sessions_body_gz.h"  // pre-gzipped /sessions body (v3.1 #103)
#include "wb_health.h"     // OTA admission guard (step I)
#include "wb_ws.h"         // AsyncWebSocket handler (#82 migration)
#include "wb_watchdog.h"   // wb_wdt::extendTo/restore for OTA flash erase
#include "wb_ota_history.h" // recordOta() for the OTA history badge
#include "wb_version.h"    // WB_VERSION for OTA history records
#include <Update.h>         // ESP32 Arduino OTA write API
#include <esp_ota_ops.h>    // esp_ota_get_next_update_partition for size check
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block for /api/health
#include <WiFi.h>
#include <functional>
#include <memory>

// File-scope (global namespace) externs for the shared CSS/JS
// literals defined in wb_web.cpp. MUST live outside namespace
// wb_web_async — otherwise the linker mangles them as
// wb_web_async::wb_getStyleCssLiteral() and fails to resolve.
extern const char* wb_getStyleCssLiteral();
extern const char* wb_getAppJsLiteral();
extern String wb_buildConfigExportJson();

// Forward declarations of state exposed by sync wb_web.cpp that the
// async handlers need to read. Defined in wb_web.cpp (the `static`
// qualifier was dropped on the auth-lockout vars so the linker can
// resolve these externs across translation units).
extern volatile uint32_t g_loopMaxMs;
extern volatile int      g_webMaxReentry;
int wb_web_tokens_remaining();

// OTA shared state — defined in wb_web.cpp. Sharing prevents a
// concurrent upload on the other port from sneaking past the
// otaInProgress guard, and lets the rejection retry-after counter
// roll over consistently.
extern bool     otaInProgress;
extern size_t   expectedOtaSize;
extern uint16_t otaRetryAfterSec;
extern String   otaRejectReason;

// 3.0 task #78: JSON builders extracted from sync handlers in
// wb_web.cpp so the async server emits IDENTICAL payloads without
// duplicating the field lists. See those functions for the per-field
// rationale (charger_sessions null encoding, cache-age semantics,
// etc.).
String wb_buildStatusJson();
String wb_buildChargerJson();
String wb_buildDiagRuntimeJson();
String wb_buildBootHistoryJson();
// HTML-page builders extracted from the sync handlers in wb_web.cpp.
String wb_buildDashboardPage();
String wb_buildInfoPage();
String wb_buildSessionsPage();
String wb_buildOtaBody();      // /ota without head/foot (#102)
String wb_htmlHead(const char* title);
String wb_htmlFoot(const char* activePath);
String wb_buildLogsPage();
String wb_buildSettingsPage();
// Form-POST helpers (3.0 task #78 step E):
String wb_applySaveForm(std::function<String(const char*)> getArg);
String wb_applyResetAndPage();
// BLE-passthrough helpers (3.0 task #78 step F):
String wb_runBleScan();
struct ScanResult { int status; String body; };
ScanResult wb_runWifiScan();
// JSON-body POST helper (3.0 task #78 step G — config import):
struct ImportResult { int status; String body; bool reboot; };
ImportResult wb_applyConfigImport(const String& jsonBody);
bool tbAllow();

// Sync server's auth lockout state. Sharing it between sync and
// async servers means a brute-forcer can't double their throughput
// by alternating ports. When the sync server retires post-migration,
// this re-homes into local state in this TU.
extern uint32_t authFailCount;
extern uint32_t authLockoutUntil;

// CSRF state — also shared with sync server for the same reason.
extern String csrfToken;
extern bool   csrfTokenReady;
void ensureCsrfToken();

namespace wb_web_async {

// Async-server instance. Port 8081 during migration; will move to
// port 80 when all 40 sync routes have been migrated and the legacy
// sync server is retired.
// 3.0 task #78 step J — port swap. Async is now the production
// server on port 80. The sync WebServer in wb_web.cpp moved to
// port 81 as a fallback during 3.0 testing; once the async path
// has been exercised across both botts7+peter-mcc rigs the sync
// server retires entirely (next commit's territory).
static AsyncWebServer _async(80);

// --- Heap-pressure admission guard ---
//
// Big HTML pages reserve 16-40 KB up-front to avoid grow-and-copy
// heap fragmentation (see project_esp32_oom_pattern.md). When the
// heap's largest contiguous block is below the page's reservation,
// the reserve() silently keeps the smaller capacity and += falls
// back to many small allocations — which under concurrent BLE
// response parsing can OOM panic. To prevent that, refuse the
// request with 503 + Retry-After before we even attempt the build.
//
// Heap-pressure crashes captured via crash-trace breadcrumbs on
// 2026-06-09: path=/info, bapi=r_dca, multiple panics. Pre-reserve
// alone wasn't enough under sustained navigation; the guard backs
// pressure off to the client.
// Smart busy page: actively polls /api/health for heap recovery and
// only reloads when the gateway has the contiguous block this page
// needs. Surfaces progress (current vs needed kB) so the user sees
// it actually working. All-static so the page itself never touches
// the heap. The "need" query-param is set by the guard.
//
// No // comments inside the script: these lines are joined without newlines,
// so one would comment out everything after it. That is what happened from 3.0
// to 3.2.25-rc.3, and the page never reloaded (#102).
static const char HEAP_BUSY_HTML[] PROGMEM =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Gateway busy</title>"
"<style>"
"html,body{margin:0;height:100%;background:#0a0e14;color:#e5e7eb;"
"font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;"
"display:flex;align-items:center;justify-content:center}"
".card{text-align:center;padding:24px;max-width:340px}"
".sp{width:36px;height:36px;border:3px solid rgba(59,130,246,.25);"
"border-top-color:#3b82f6;border-radius:50%;margin:0 auto 14px;"
"animation:s 1s linear infinite}"
"@keyframes s{to{transform:rotate(360deg)}}"
"h1{font-size:17px;margin:0 0 6px;font-weight:600}"
"p{font-size:13px;color:#9ca3af;margin:4px 0}"
".meter{font-size:11px;color:#6b7280;margin-top:10px;font-variant-numeric:tabular-nums}"
"</style></head><body><div class='card'>"
"<div class='sp'></div>"
"<h1>Gateway busy</h1>"
"<p>Loading… will continue automatically.</p>"
"<p class='meter' id='m'>Checking memory&hellip;</p>"
"</div><script>"
"var need=40000;"
"var target=location.href;"
"var tries=0;"
"function tick(){"
"  tries++;"
"  fetch('/api/health',{cache:'no-store'}).then(function(r){return r.json()}).then(function(d){"
"    var lg=d.heap_largest||0;"
"    document.getElementById('m').textContent='Free contiguous '+(lg/1024).toFixed(0)+' KB / need '+(need/1024).toFixed(0)+' KB';"
"    if(lg>=need){location.replace(target)}"
"    else{setTimeout(tick, tries<5?1500:3000)}"
"  }).catch(function(){setTimeout(tick,3000)});"
"}"
"setTimeout(tick,800);"
"</script></body></html>";

// Answer with the "Gateway busy" page, which reloads once the gateway has a free
// block of `need` bytes.
static void _sendBusyPage(AsyncWebServerRequest* req, size_t need) {
    // Redirect to the same path with ?need=N so the busy page knows
    // both where to come back to and what threshold to wait for.
    // 303 keeps the URL semantically idempotent and prevents browsers
    // re-submitting any form data the user was working with.
    // The busy page waits for THIS page's need, not a fixed 40 KB: a classic
    // ESP32 rarely has a 40 KB block, so users sat on "Gateway busy" forever
    // (#102). The copy is ~1.6 KB, well under the block that just failed.
    String busy = FPSTR(HEAP_BUSY_HTML);
    busy.replace("var need=40000;", "var need=" + String((uint32_t)need) + ";");
    AsyncWebServerResponse* res = busy.length()
        ? req->beginResponse(503, "text/html", busy)
        : req->beginResponse_P(503, "text/html",
              (const uint8_t*)HEAP_BUSY_HTML, strlen_P(HEAP_BUSY_HTML));
    res->addHeader("Retry-After", "3");
    req->send(res);
}

static bool _checkHeapHeadroom(AsyncWebServerRequest* req, size_t need) {
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest >= need) return true;
    Log.printf("[Web] heap pressure: largest=%u needed=%u — 503 %s\n",
               (unsigned)largest, (unsigned)need, req->url().c_str());
    _sendBusyPage(req, need);
    return false;
}

// --- Large-HTML-page send helper ---
//
// req->send(200, "text/html", bigString) forwards body.c_str() to the
// const char* overload, which builds an AsyncBasicResponse that COPIES
// the whole string into its own buffer. That means two ~40 KB blocks
// must be live at once. On the fragmented heap the second allocation
// fails for the largest pages (/info 34 KB, /sessions 35 KB) and the
// response goes out with Content-Length 0 — a silent failure (observed
// v3.0.0: builder returns 34429 bytes, client receives 0).
//
// Instead we hand ownership of the already-built String to a shared_ptr
// captured by a pull-based filler. AsyncTCP memcpy's slices out on
// demand; no second full-size allocation ever happens. Pull-based, so
// unlike AsyncResponseStream's push cbuf (which tripped the task WDT
// under load — see task #103) the filler just copies from a complete
// buffer and returns immediately. WDT-safe by construction.
static int _htmlInFlight = 0;
static const int _HTML_MAX_INFLIGHT = 3;

// --- Stalled-send reclaim (#102) ---
//
// ESPAsyncWebServer 3.12.1 AsyncAbstractResponse::write_send_buffs() gates
// every send past the first TCP window (5760 B) on an "in-flight credit". A
// pass that moves no data (the 2872 B send buffer can't be allocated, or
// tcp_write() returns ERR_MEM) still spends a credit. If that pass ran on the
// ACK of the last in-flight segment, nothing is in flight any more, so no ACK
// ever returns the credit, and polls never do. The response then sits forever,
// holding its whole page String (and an _htmlInFlight slot): the AsyncTCP ack
// timeout only covers unacked data, and AsyncWebServerRequest::_send() forces
// the rx timeout to 0. On a WROOM (~58 KB free) a held 24 KB page starves
// WiFi/lwIP buffers, so the box drops off the network without any task
// spinning or blocking, and the TWDT never fires.
//
// Re-arm the rx timeout from inside the filler, which first runs after
// _send() zeroed it. AsyncClient refreshes the rx timestamp on every ACK as
// well as on data, so this is an idle timeout: a transfer that is making
// progress is never cut, a wedged one is closed and its memory freed. Raw req
// is safe here: the request owns the response, which owns this filler.
// Limit: if the library can't allocate its send buffer the filler never runs,
// so this is never armed. _canStartSend() below keeps a response from starting
// in that state, and wb_heapwatch reboots if the heap stays that fragmented.
static const uint32_t _SEND_STALL_TIMEOUT_S = 15;

static inline void _armStallTimeout(AsyncWebServerRequest* req) {
    AsyncClient* c = req ? req->client() : nullptr;
    if (c) c->setRxTimeout(_SEND_STALL_TIMEOUT_S);
}

// Multi-part HTML send (#102). Same pull-based shared_ptr filler as
// _sendHtmlPage, but the page lives in several Strings (head / body / foot)
// so no single large contiguous block is ever needed. The filler copies
// across part boundaries.
struct _HtmlParts {
    String part[3];
    size_t total() const { return part[0].length() + part[1].length() + part[2].length(); }
};

// Can a response that was just built actually start? (#102 trace) The library
// sends the body through a CONFIG_LWIP_TCP_MSS*2 (~2.9 KB) buffer it allocates
// with nothrow. With no block that big the body never starts: our filler is
// never called, so the stall timeout above is never armed, and the response
// sits holding its page. The page-level headroom check ran BEFORE the page was
// built; building it can fragment the heap (seen: largest 19 KB before, 1972 B
// after). So check again once it is built, and if the send buffer won't fit,
// free the page and send the small "Gateway busy" page instead (that one goes
// out without the send buffer).
static const size_t _SEND_START_NEED = (size_t)CONFIG_LWIP_TCP_MSS * 2 + 1536;

static bool _canStartSend(AsyncWebServerRequest* req, String* parts[], int n) {
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= _SEND_START_NEED) return true;
    size_t built = 0;
    for (int i = 0; i < n; i++) {
        built += parts[i]->length();
        // Move it out so it is freed here. Assigning String() would keep the
        // buffer: this core copies a short string into the existing one.
        String drop(std::move(*parts[i]));
    }
    Log.printf("[Web] page built (%u B) but no %u B block left to send it: busy %s\n",
               (unsigned)built, (unsigned)_SEND_START_NEED, req->url().c_str());
    // Wait for room to build the page again plus the send buffer, or the reload
    // would land straight back here. Sent even if freeing the page already made
    // room: this request still needs an answer.
    _sendBusyPage(req, built + _SEND_START_NEED);
    return false;
}

static void _sendHtmlParts(AsyncWebServerRequest* req,
                           String&& head, String&& body, String&& foot) {
    {
        String* p[3] = { &head, &body, &foot };
        if (!_canStartSend(req, p, 3)) return;
    }
    if (_htmlInFlight >= _HTML_MAX_INFLIGHT) {
        AsyncWebServerResponse* busy = req->beginResponse(503, "text/plain", "busy, retry");
        busy->addHeader("Retry-After", "2");
        req->send(busy);
        return;
    }
    _htmlInFlight++;
    auto parts = std::make_shared<_HtmlParts>();
    parts->part[0] = std::move(head);
    parts->part[1] = std::move(body);
    parts->part[2] = std::move(foot);
    auto guard = std::shared_ptr<void>(reinterpret_cast<void*>(1),
                                       [](void*){
                                           if (_htmlInFlight > 0) _htmlInFlight--;
#ifdef WB_HEAP_TRACE
                                           Serial.printf("[HtmlTrace] released, inflight=%d free=%u\n",
                                                         _htmlInFlight, (unsigned)ESP.getFreeHeap());
#endif
                                       });
    const size_t len = parts->total();
#ifdef WB_HEAP_TRACE
    Serial.printf("[HtmlTrace] %s start parts=%u/%u/%u inflight=%d free=%u largest=%u\n",
                  req->url().c_str(), (unsigned)parts->part[0].length(),
                  (unsigned)parts->part[1].length(), (unsigned)parts->part[2].length(),
                  _htmlInFlight, (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
#endif
    AsyncWebServerResponse* res = req->beginResponse("text/html", len,
        [parts, guard, req](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
            _armStallTimeout(req);
#ifdef WB_HEAP_TRACE
            Serial.printf("[HtmlTrace] fill index=%u max=%u free=%u\n",
                          (unsigned)index, (unsigned)maxLen, (unsigned)ESP.getFreeHeap());
#endif
            size_t written = 0;
            size_t base = 0;  // offset of part[i] within the whole page
            for (int i = 0; i < 3 && written < maxLen; i++) {
                const String& p = parts->part[i];
                const size_t plen = p.length();
                const size_t pos = index + written;  // next byte wanted
                if (pos < base + plen) {
                    size_t off = pos - base;
                    size_t n = plen - off;
                    if (n > maxLen - written) n = maxLen - written;
                    memcpy(buf + written, p.c_str() + off, n);
                    written += n;
                }
                base += plen;
            }
            return written;
        });
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
}

static void _sendHtmlPage(AsyncWebServerRequest* req, String&& html) {
    // Bound concurrent big-page responses. Each shell is ~13 KB held in a
    // shared_ptr until the async send finishes, so a per-request heap check is
    // too leaky (measured: 10 concurrent /info let 6 through and drove heap to
    // ~8 KB even with a 24 KB guard). Hard cap instead: at most
    // _HTML_MAX_INFLIGHT served at once, the rest get a fast 503 + Retry-After.
    // 3 x ~13 KB is a safe peak. All on the single AsyncTCP task, so a plain int
    // needs no atomics. Released when the captured guard (hence the response) is
    // destroyed — covers normal completion and a mid-send disconnect alike.
    {
        String* p[1] = { &html };
        if (!_canStartSend(req, p, 1)) return;
    }
    if (_htmlInFlight >= _HTML_MAX_INFLIGHT) {
        AsyncWebServerResponse* busy = req->beginResponse(503, "text/plain", "busy, retry");
        busy->addHeader("Retry-After", "2");
        req->send(busy);
        return;
    }
    _htmlInFlight++;
    auto body = std::make_shared<String>(std::move(html));
    auto guard = std::shared_ptr<void>(reinterpret_cast<void*>(1),
                                       [](void*){ if (_htmlInFlight > 0) _htmlInFlight--; });
    const size_t len = body->length();
    AsyncWebServerResponse* res = req->beginResponse("text/html", len,
        [body, guard, req](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
            _armStallTimeout(req);  // #102: reclaim a wedged send
            size_t remaining = body->length() - index;
            size_t n = remaining < maxLen ? remaining : maxLen;
            if (n) memcpy(buf, body->c_str() + index, n);
            return n;
        });
    // Never cache the HTML pages. Without this the browser/PWA/service-worker
    // heuristically caches the page and serves stale JS after an OTA — which
    // is how a user kept hitting the old schedule-delete (clr_sch null) on a
    // gateway already updated to the fixed firmware. The page JS itself is
    // tiny relative to the gzipped /settings body; no-store costs nothing
    // here and guarantees a fresh page every load.
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
}

// --- Large-JSON send helper ---
//
// Same rationale as _sendHtmlPage: req->send(code, "application/json", big)
// forwards to the const char* overload, which COPIES the whole body into an
// AsyncBasicResponse. So a multi-KB /api/charge_log or /api/diag response needs
// two full copies live at once on the fragmented internal heap — exactly the
// transient peak that starves a concurrent /api/status poll and flaps HA
// entities (heap-min watermark seen collapsing to ~5 KB on a full charge-log
// ring under the integration's 5-8 concurrent polls). Hand the built String to
// a shared_ptr pull-based filler instead: AsyncTCP memcpy's slices out on
// demand, so no second full-size allocation ever happens. Pull-based (not
// AsyncResponseStream's push cbuf), so WDT-safe by construction — same proven
// mechanism as _sendHtmlPage.
static void _sendJson(AsyncWebServerRequest* req, String&& json) {
    auto body = std::make_shared<String>(std::move(json));
    const size_t len = body->length();
    AsyncWebServerResponse* res = req->beginResponse("application/json", len,
        [body, req](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
            _armStallTimeout(req);  // #102: reclaim a wedged send
            size_t remaining = body->length() - index;
            size_t n = remaining < maxLen ? remaining : maxLen;
            if (n) memcpy(buf, body->c_str() + index, n);
            return n;
        });
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
}

// JSON variant of the heap-headroom guard. When the largest free block is below
// `need`, fail fast with a tiny 503 + Retry-After rather than building a
// multi-KB response that would collapse the heap and starve the critical
// /api/status poll. The HA integration treats a non-200 on these secondary
// endpoints (charge_log, diag) as "keep the previous value" (integration #8),
// so the device stays available while the gateway rides out the pressure —
// unlike the HTML guard this sends JSON, not the busy page.
static bool _checkHeapHeadroomJson(AsyncWebServerRequest* req, size_t need) {
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest >= need) return true;
    Log.printf("[Web] heap pressure: largest=%u needed=%u — 503 %s\n",
               (unsigned)largest, (unsigned)need, req->url().c_str());
    AsyncWebServerResponse* res = req->beginResponse(503, "application/json",
        "{\"error\":\"heap_pressure\"}");
    res->addHeader("Retry-After", "3");
    req->send(res);
    return false;
}

// --- Auth helper ---
//
// Mirrors wb_web.cpp::checkAuth() but operates on the
// AsyncWebServerRequest object instead of the global sync server
// state. Returns true if authorised; sends 401 + returns false
// otherwise.
static bool _checkAuth(AsyncWebServerRequest* req) {
    const WBConfig& cfg = configMgr.get();
    if (!cfg.authEnabled || cfg.authPass.length() == 0) return true;

    if (authFailCount >= 5 && millis() < authLockoutUntil) {
        req->send(429, "text/plain",
            "Too many attempts. Try again in 30 seconds.");
        return false;
    }
    // Reset only when a lockout has actually run out. (It used to run on every
    // request: before any lockout authLockoutUntil is 0, so the count went back
    // to 0 each time, never passed 1/5, and the lockout never triggered.)
    if (authLockoutUntil != 0 && millis() >= authLockoutUntil) {
        authFailCount = 0;
        authLockoutUntil = 0;
    }

    // A request with no credentials at all is the normal first step of a
    // browser login (it asks, gets the prompt, then sends them), and a page
    // load fires several at once. Only a wrong password counts towards the
    // lockout; otherwise opening the page could lock everyone out for 30 s.
    if (!req->hasHeader("Authorization")) {
        req->requestAuthentication();
        return false;
    }
    if (!req->authenticate(cfg.authUser.c_str(), cfg.authPass.c_str())) {
        authFailCount++;
        if (authFailCount >= 5) {
            authLockoutUntil = millis() + 30000;
            Log.printf("[Auth-async] LOCKED OUT after %d failures\n",
                       authFailCount);
        } else {
            Log.printf("[Auth-async] Failed %d/5\n", authFailCount);
        }
        req->requestAuthentication();
        return false;
    }
    authFailCount = 0;
    return true;
}

// --- CSRF helper for state-mutating endpoints ---
//
// Mirrors wb_web.cpp::checkCsrf() — reads the `csrf` query/form
// parameter and compares against the persisted token. Returns true
// if the token matches; sends 403 and returns false otherwise.
//
// Same shared-token rationale as auth state — running two CSRF
// secrets across the migration window is wasted complexity.
static bool _checkCsrf(AsyncWebServerRequest* req) {
    ensureCsrfToken();
    String token;
    if (req->hasParam("csrf"))         token = req->getParam("csrf")->value();
    else if (req->hasParam("csrf", true)) token = req->getParam("csrf", true)->value();  // POST form
    if (token.length() == 0 || token != csrfToken) {
        req->send(403, "text/plain", "CSRF token mismatch");
        return false;
    }
    return true;
}

// =====================================================================
// First batch of migrated routes — read-only JSON endpoints.
// Each route reads from in-memory state (no BLE calls, no MQTT
// publishes, no NVS writes), so handler execution on the AsyncTCP
// task is straight-forward.
// =====================================================================

static void _registerReadOnlyRoutes() {

    // GET /api/health — cheap status snapshot. Matches the sync
    // server's payload bit-for-bit so external monitors can hit
    // either port and see the same thing during migration.
    _async.on("/api/health", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        JsonDocument doc;
        doc["ok"]             = true;
        doc["max_reentry"]    = g_webMaxReentry;
        doc["tokens"]         = wb_web_tokens_remaining();
        doc["loop_max_ms"]    = (uint32_t)g_loopMaxMs;
        doc["heap_free"]      = (uint32_t)ESP.getFreeHeap();
        // Largest contiguous free block — drops below heap_free under
        // fragmentation, which is what triggers OOM panics for the
        // big page builders even when total free heap looks fine.
        // Aim to keep this above ~40 KB; below 20 KB is danger zone.
        doc["heap_largest"]   = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        // Lifetime minimum — the absolute worst-case dip since boot.
        doc["heap_min_ever"]  = (uint32_t)ESP.getMinFreeHeap();
        doc["uptime"]         = (uint32_t)(millis() / 1000);
        doc["ota_proven"]     = wb_health::otaProven();
        doc["ota_min_uptime"] = wb_health::effectiveOtaMinUptimeMs() / 1000;
        wb_heapwatch::toJson(doc.as<JsonObject>());
        wb_netprobe::toJson(doc.as<JsonObject>());   // #102 connected-but-dead watchdog
        String out;
        serializeJson(doc, out);
        _sendJson(req, std::move(out));
    });

    // GET /api/async/ping — async-stack proof of life. No auth.
    // Returns build version so a test can confirm the async server
    // is the SAME firmware (vs. a stale process from a prior boot).
    _async.on("/api/async/ping", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        String body = String("{\"ok\":true,\"fw\":\"")
                    + WB_VERSION
                    + "\",\"server\":\"async\"}";
        req->send(200, "application/json", body);
    });

    // GET /api/status — large status snapshot for /info + the web UI's
    // diag panel.
    _async.on("/api/status", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        // No heap guard here: /api/status is the critical endpoint HA depends
        // on, so it must always be served. _sendJson keeps it single-copy so it
        // survives even when the heavy endpoints are under pressure.
        _sendJson(req, wb_buildStatusJson());
    });

    // GET /api/charger — cached status JSON for the dashboard. Never
    // blocks on BLE; the cache is refreshed by the main task's BLE
    // poll completion.
    _async.on("/api/charger", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        _sendJson(req, wb_buildChargerJson());
    });

    // GET /api/diag/disconnects — counters + NVS-persisted ring of
    // BLE/MQTT/WiFi reconnect events.
    _async.on("/api/diag/disconnects", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkHeapHeadroomJson(req, 12288)) return;
        _sendJson(req, wb_diag::toJson());
    });

    // GET /api/charge_log — real per-session charge-burst windows (cp>0
    // intervals), so consumers can bill/plot energy at the time it was
    // actually delivered, not at plug-in time.
    _async.on("/api/charge_log", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkHeapHeadroomJson(req, 20480)) return;
        _sendJson(req, wb_charge_log::toJson());
    });

    // GET /api/diag/runtime — heap + per-task stack high-water marks.
    _async.on("/api/diag/runtime", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkHeapHeadroomJson(req, 12288)) return;
        _sendJson(req, wb_buildDiagRuntimeJson());
    });

    // GET /api/diag/gatt — GATT topology captured at the last connect
    // (services + chars + properties). Feeds the Compatibility Report so
    // users can map a new charger without nRF Connect.
    _async.on("/api/diag/gatt", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        String topo;
        wallboxBLE.copyGattTopology(topo);
        if (topo.isEmpty()) topo = "(no topology captured yet — connect to the charger first)\n";
        AsyncWebServerResponse* res = req->beginResponse(200, "text/plain", topo);
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });

    // GET /api/boot/history — last ~10 boot reasons.
    _async.on("/api/boot/history", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        AsyncWebServerResponse* res = req->beginResponse(200,
            "application/json", wb_buildBootHistoryJson());
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });

    // GET /api/coredump/summary — the crashing task + backtrace from the
    // last panic/watchdog reset (#168). Needs no ELF and no USB cable: this
    // is what turns "it rebooted, no idea why" into a named task and a stack.
    _async.on("/api/coredump/summary", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        AsyncWebServerResponse* res = req->beginResponse(200,
            "application/json", wb_coredump::summaryJson());
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });

    // GET /api/coredump — the raw ELF core for full symbolisation. Streamed
    // chunked straight off flash: the image runs to hundreds of KB and
    // building it into a String would blow the heap (see #103).
    _async.on("/api/coredump", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        // Deliberately STRICTER than _checkAuth: a core dump is an unmasked
        // RAM image and can contain the MQTT password, the auth password and
        // anything else that was in memory. _checkAuth waves everything
        // through when auth is disabled, which is fine for /api/status but
        // would hand a full credential-bearing memory image to any client on
        // the LAN. /api/config/export already masks its secrets; there is no
        // way to mask a memory snapshot, so we refuse instead. The summary
        // endpoint (task name + PCs, no secrets) stays open so crash triage
        // still works without auth.
        if (!configMgr.get().authEnabled ||
            configMgr.get().authPass.length() == 0) {
            req->send(403, "application/json",
                "{\"error\":\"auth must be enabled to download a core dump\","
                "\"reason\":\"the dump is a raw RAM image and may contain "
                "credentials\",\"hint\":\"use /api/coredump/summary for the "
                "crashing task and backtrace, which carries no secrets\"}");
            return;
        }
        if (!wb_coredump::present()) {
            req->send(404, "application/json",
                "{\"error\":\"no coredump stored\"}");
            return;
        }
        AsyncWebServerResponse* res = req->beginChunkedResponse(
            "application/octet-stream",
            [](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
                return wb_coredump::readChunk(index, buf, maxLen);
            });
        res->addHeader("Content-Disposition",
                       "attachment; filename=\"coredump.elf\"");
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });

    // POST /api/coredump/clear — erase so the next crash starts clean.
    // POST (not GET) because it destroys evidence: a browser prefetch or a
    // crawler must not be able to wipe a crash we haven't read yet.
    _async.on("/api/coredump/clear", HTTP_POST,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        bool ok = wb_coredump::erase();
        req->send(ok ? 200 : 500, "application/json",
                  ok ? "{\"status\":\"cleared\"}"
                     : "{\"error\":\"erase failed\"}");
    });

    // GET /api/ota/history — newest-first list of OTA attempts.
    // GET /api/config/export — JSON dump of current config with
    // secret fields masked. Audit fix: was missed during the
    // per-route migration and surfaced after the port swap.
    _async.on("/api/config/export", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        AsyncWebServerResponse* res = req->beginResponse(200,
            "application/json", ::wb_buildConfigExportJson());
        res->addHeader("Content-Disposition",
            "attachment; filename=\"wallbox-config.json\"");
        req->send(res);
    });

    _async.on("/api/ota/history", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        AsyncWebServerResponse* res = req->beginResponse(200,
            "application/json", wb_ota_history::toJson());
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });

    // GET /api/logs — last ~16 KB of serial / telnet output as plain
    // text. Used by /logs page and external monitors.
    _async.on("/api/logs", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        String body;
        Log.copyBuffer(body);
        AsyncWebServerResponse* res = req->beginResponse(200,
            "text/plain; charset=utf-8", body);
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });

    // GET /api/command_status?id=N — poll endpoint for async BAPI
    // requests enqueued via /api/command?wait=0. Returns:
    //   200 + body  → response landed (consumed-on-read)
    //   202         → still in flight or evicted but possibly tracked
    //   410         → id was never issued by this gateway boot
    //   400         → missing or zero id
    // Same semantics as the sync handler in wb_web.cpp. Calls
    // wallboxBLE.tryFetchResponse / peekNextReqId which are both
    // already cross-task safe (mutex-protected response map + atomic
    // _nextReqId per the 2.7.0 audit fix).
    _async.on("/api/command_status", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!req->hasParam("id")) {
            req->send(400, "application/json", "{\"error\":\"missing id\"}");
            return;
        }
        uint32_t reqId = (uint32_t)req->getParam("id")->value().toInt();
        if (reqId == 0) {
            req->send(400, "application/json", "{\"error\":\"invalid id\"}");
            return;
        }
        String body;
        if (wallboxBLE.tryFetchResponse(reqId, body) && body.length()) {
            // Single-copy send, same reason as the /api/command reply below:
            // req->send(200, type, String) keeps two full copies of a sizable
            // BAPI reply live at once on the fragmented heap.
            _sendJson(req, std::move(body));
            return;
        }
        uint32_t nextId = wallboxBLE.peekNextReqId();
        if (reqId >= nextId) {
            req->send(410, "application/json",
                "{\"error\":\"unknown id — never issued\"}");
            return;
        }
        String pending = "{\"id\":" + String(reqId) + ",\"status\":\"pending\"}";
        req->send(202, "application/json", pending);
    });
}

// =====================================================================
// Static-content routes (sw.js, manifest.json, favicon) and small
// state-mutating endpoints (reboot, pin, fw/dismiss, diag/clear,
// ble/pause). These call into modules that are already cross-task
// safe — wallboxBLE has its own mutex, configMgr's Preferences/NVS
// API is thread-safe per ESP-IDF docs, webServer.requestReboot() is
// a single bool write.
// =====================================================================

static void _registerStaticAndPostRoutes() {

    // GET /sw.js — service worker. Static body.
    _async.on("/sw.js", HTTP_GET, [](AsyncWebServerRequest* req) {
        AsyncWebServerResponse* res = req->beginResponse(200,
            "application/javascript",
            "self.addEventListener('install',function(e){e.waitUntil(caches.keys().then(function(keys){return Promise.all(keys.map(function(k){return caches.delete(k)}))}).then(function(){return self.skipWaiting()}))});"
            "self.addEventListener('activate',function(e){e.waitUntil(self.clients.claim())});"
            "self.addEventListener('fetch',function(e){e.respondWith(fetch(e.request,{cache:'no-cache'}))});");
        res->addHeader("Cache-Control", "no-cache");
        req->send(res);
    });

    // GET /manifest.json — PWA manifest. Static body matching sync.
    _async.on("/manifest.json", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        AsyncWebServerResponse* res = req->beginResponse(200,
            "application/manifest+json",
            "{\"name\":\"Wallbox Gateway\",\"short_name\":\"Wallbox\","
            "\"display\":\"standalone\",\"orientation\":\"portrait\","
            "\"background_color\":\"#0f1117\",\"theme_color\":\"#0f1117\","
            "\"start_url\":\"/\",\"scope\":\"/\","
            "\"icons\":[{"
            "\"src\":\"data:image/svg+xml;utf8,"
            "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 192 192'>"
            "<rect width='192' height='192' rx='40' fill='%230f1117'/>"
            "<path d='M104 36 L60 104 L92 104 L88 156 L132 88 L100 88 L104 36 Z' fill='%233b82f6'/>"
            "</svg>\","
            "\"sizes\":\"192x192\",\"type\":\"image/svg+xml\",\"purpose\":\"any\"}]}");
        res->addHeader("Cache-Control", "public, max-age=86400");
        req->send(res);
    });

    // GET /favicon.ico — return 204. Same as sync.
    _async.on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest* req) {
        req->send(204);
    });

    // GET /style.css — shared dashboard stylesheet. The literal lives
    // in wb_web.cpp behind ::wb_getStyleCssLiteral(); same
    // Cache-Control header as the sync handler (immutable / 1 year
    // — URL carries ?v=<buildVer> as the cache-bust signal).
    _async.on("/style.css", HTTP_GET, [](AsyncWebServerRequest* req) {
        // Pointer + length sends straight from flash; the const char* overload
        // copies the whole file into RAM first (#102).
        const char* text = ::wb_getStyleCssLiteral();
        AsyncWebServerResponse* res = req->beginResponse(200, "text/css",
            (const uint8_t*)text, strlen(text));
        res->addHeader("Cache-Control",
            "public, max-age=31536000, immutable");
        req->send(res);
    });

    // GET /app.js — shared dashboard JS. Same caching contract as
    // /style.css; was a missed migration in step C that surfaced
    // only after step J flipped async onto port 80.
    _async.on("/app.js", HTTP_GET, [](AsyncWebServerRequest* req) {
        // Pointer + length sends straight from flash; the const char* overload
        // copies the whole file into RAM first (#102).
        const char* text = ::wb_getAppJsLiteral();
        AsyncWebServerResponse* res = req->beginResponse(200, "application/javascript",
            (const uint8_t*)text, strlen(text));
        res->addHeader("Cache-Control",
            "public, max-age=31536000, immutable");
        req->send(res);
    });

    // GET /api/ble/pause?ms=N — pause BLE for N milliseconds.
    // 5 min default, 30s minimum, 30 min maximum. wallboxBLE.pause()
    // is mutex-protected internally.
    _async.on("/api/ble/pause", HTTP_GET,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        uint32_t ms = 5 * 60 * 1000;
        if (req->hasParam("ms")) {
            ms = (uint32_t)req->getParam("ms")->value().toInt();
        }
        if (ms < 30000)            ms = 30000;
        if (ms > 30 * 60 * 1000)   ms = 30 * 60 * 1000;
        wallboxBLE.pause(ms);
        String body = String("{\"paused_for_s\":") + String(ms / 1000) + "}";
        req->send(200, "application/json", body);
    });

    // POST /api/fw/dismiss — clear the "firmware changed" banner.
    // Auth only; no CSRF (matches sync, which intentionally allows
    // a click-dismiss flow without form tokens).
    _async.on("/api/fw/dismiss", HTTP_POST,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        wallboxBLE.dismissFirmwareChange();
        req->send(200, "application/json", "{\"ok\":true}");
    });

    // POST /api/diag/clear — wipe reconnect counters, smart-tripwire
    // ring, NVS-persisted event history. Auth + CSRF.
    _async.on("/api/diag/clear", HTTP_POST,
              [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkCsrf(req)) return;
        wb_diag::clear();
        req->send(200, "application/json", "{\"ok\":true}");
    });

    // POST /api/reboot — schedule a reboot via the main task. We don't
    // call ESP.restart() directly because the HTTP response needs to
    // flush first; webServer.requestReboot() flips a flag that the
    // sync server's loop() picks up after the current request.
    _async.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkCsrf(req)) return;
        req->send(200, "application/json",
            "{\"ok\":true,\"rebooting\":true}");
        webServer.requestReboot();
    });
    // Auth-only gateway reboot (no CSRF) so the stateless HA integration /
    // Add-on can reboot the gateway — matches /api/control_owner. POST so a
    // stray browser request can't trigger it.
    _async.on("/api/reboot_gateway", HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        req->send(200, "application/json",
            "{\"ok\":true,\"rebooting\":true}");
        webServer.requestReboot();
    });

    // POST /api/pin — update the stored BLE passcode (NVS) and reboot
    // so the new value takes effect on the next pair attempt. Sync
    // handler validates "digits only, ≤ 16 chars" — mirror here.
    _async.on("/api/pin", HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkCsrf(req)) return;
        String pin;
        if (req->hasParam("pin"))            pin = req->getParam("pin")->value();
        else if (req->hasParam("pin", true)) pin = req->getParam("pin", true)->value();
        pin.trim();
        if (pin.length() > 16) {
            req->send(400, "application/json",
                "{\"error\":\"passcode too long\"}");
            return;
        }
        for (size_t i = 0; i < pin.length(); i++) {
            char c = pin[i];
            if (c < '0' || c > '9') {
                req->send(400, "application/json",
                    "{\"error\":\"passcode must be digits only\"}");
                return;
            }
        }
        configMgr.mut().blePin = pin;
        configMgr.save();
        req->send(200, "application/json",
            "{\"ok\":true,\"rebooting\":true}");
        webServer.requestReboot();
    });

    // Set the charge-control owner. Auth-only (no CSRF) so the stateless HA
    // integration / Add-on can set it, matching /api/command. Persists to NVS
    // immediately (no reboot) so the selection survives a power cycle.
    _async.on("/api/control_owner", HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        String owner;
        if (req->hasParam("owner"))            owner = req->getParam("owner")->value();
        else if (req->hasParam("owner", true)) owner = req->getParam("owner", true)->value();
        owner.trim();
        if (owner != "wallbox_schedule" && owner != "integration"
            && owner != "addon" && owner != "none") {
            req->send(400, "application/json",
                "{\"error\":\"owner must be wallbox_schedule|integration|addon|none\"}");
            return;
        }
        configMgr.mut().controlOwner = owner;
        configMgr.save();
        Log.printf("[Web] control_owner set to '%s' via API\n", owner.c_str());
        req->send(200, "application/json",
            String("{\"ok\":true,\"control_owner\":\"") + owner + "\"}");
    });
}

// =====================================================================
// HTML pages — each dispatches to a wb_buildXxxPage() helper extracted
// from the sync handler in wb_web.cpp. Same builder, same output —
// the only thing the async server does differently is dispatch on
// the AsyncTCP task instead of the main loop.
// =====================================================================

static void _registerHtmlPages() {

    // GET / — STA-mode landing. Sync server only registers `/` for
    // the dashboard in STA mode (the `/dashboard` path is captive-
    // portal-only). Match that to keep sync vs async behavior
    // identical.
    _async.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
        // The dashboard shell is ~13 KB (not the ~2 KB the #103 note assumed),
        // built into a String. Many concurrent loads — a wall panel or extra
        // tabs on top of the HA pollers — pile up shell copies and can exhaust
        // internal heap (an aggressive burst wedged a gateway). Shed load with a
        // 503 under real memory pressure. Re-adds the guard #103 removed.
        if (!_checkHeapHeadroom(req, 24000)) return;
        _sendHtmlPage(req, wb_buildDashboardPage());
    });

    // GET /dashboard/body.gz — pre-gzipped "/" dashboard body (v3.1 #103).
    // PROGMEM, no heap. "/" only exact-matches, so order vs "/" is moot, but
    // it lives with the other body.gz routes for clarity.
    _async.on("/dashboard/body.gz", HTTP_GET, [](AsyncWebServerRequest* req) {
        // No auth gate — the "/" dashboard shell is open (view without login),
        // so its body must be too, else an unauthenticated viewer gets the
        // shell but a 401 on the fetch and a blank page. (#103 regression fix.)
        AsyncWebServerResponse* res = req->beginResponse_P(200, "text/html",
            (const uint8_t*)DASH_BODY_GZ, DASH_BODY_GZ_LEN);
        res->addHeader("Content-Encoding", "gzip");
        res->addHeader("Cache-Control", "no-store");
        res->addHeader("X-Uncompressed-Bytes", String((unsigned long)DASH_BODY_RAW_LEN));
        req->send(res);
    });

    // GET /config — config UI. No auth gate on the page itself
    // (matches sync behavior — the config page is the entry point
    // for setting up auth in the first place).
    // #102: head / shell / foot built in RAM (~13 KB, was ~25 KB); the fixed
    // body comes from flash below.
    _async.on("/config/body.gz", HTTP_GET, [](AsyncWebServerRequest* req) {
        // MUST register before /config (prefix match). No auth, like /config.
        AsyncWebServerResponse* res = req->beginResponse(200, "text/html",
            wb_config_page::bodyGz(), wb_config_page::bodyGzLen());
        res->addHeader("Content-Encoding", "gzip");
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });
    _async.on("/config", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkHeapHeadroom(req, 14000)) return;
        _sendHtmlParts(req, wb_htmlHead("Config"), wb_config_page::shell(),
                       wb_htmlFoot("/config"));
    });

    // GET /setup — first-time onboarding wizard. Same page builder as
    // the sync server uses in AP mode; here in STA it's available for
    // users who want to re-run a guided setup (after a factory reset
    // dance, or to update creds without diving into /config's tabs).
    _async.on("/setup/body.gz", HTTP_GET, [](AsyncWebServerRequest* req) {
        // MUST register before /setup (prefix match).
        AsyncWebServerResponse* res = req->beginResponse(200, "text/html",
            wb_setup_page::bodyGz(), wb_setup_page::bodyGzLen());
        res->addHeader("Content-Encoding", "gzip");
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });
    _async.on("/setup", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkHeapHeadroom(req, 14000)) return;
        _sendHtmlParts(req, wb_htmlHead("Setup"), wb_setup_page::shell(),
                       wb_htmlFoot("/setup"));
    });

    // GET /info/body.gz — pre-gzipped /info body (v3.1 #103). PROGMEM, no
    // heap. MUST register BEFORE /info: AsyncWebServer prefix-matches a
    // path-bearing URI, so /info would otherwise swallow /info/body.gz.
    _async.on("/info/body.gz", HTTP_GET, [](AsyncWebServerRequest* req) {
        // No auth gate — /info is an open page (same as before #103), so its
        // body must be open too or the open shell can't load it. (regression fix)
        AsyncWebServerResponse* res = req->beginResponse_P(200, "text/html",
            (const uint8_t*)INFO_BODY_GZ, INFO_BODY_GZ_LEN);
        res->addHeader("Content-Encoding", "gzip");
        res->addHeader("Cache-Control", "no-store");
        res->addHeader("X-Uncompressed-Bytes", String((unsigned long)INFO_BODY_RAW_LEN));
        req->send(res);
    });

    // GET /info — now just a tiny shell that fetches /info/body.gz above, so
    // the old 40 KB build + heap guard are gone (v3.1 #103). The body never
    // becomes a runtime String — it streams from PROGMEM.
    _async.on("/info", HTTP_GET, [](AsyncWebServerRequest* req) {
        wb_health::setBreadcrumbPath("/info");
        if (!_checkHeapHeadroom(req, 24000)) return;
        _sendHtmlPage(req, wb_buildInfoPage());
    });

    // GET /sessions/body.gz — pre-gzipped /sessions body (v3.1 #103). PROGMEM,
    // no heap. MUST register BEFORE /sessions: AsyncWebServer prefix-matches a
    // path-bearing URI, so /sessions would otherwise swallow /sessions/body.gz.
    _async.on("/sessions/body.gz", HTTP_GET, [](AsyncWebServerRequest* req) {
        // No auth gate — /sessions is an open page, so its body must be open
        // too or the open shell can't load it. (#103 regression fix)
        AsyncWebServerResponse* res = req->beginResponse_P(200, "text/html",
            (const uint8_t*)SESS_BODY_GZ, SESS_BODY_GZ_LEN);
        res->addHeader("Content-Encoding", "gzip");
        res->addHeader("Cache-Control", "no-store");
        res->addHeader("X-Uncompressed-Bytes", String((unsigned long)SESS_BODY_RAW_LEN));
        req->send(res);
    });

    // GET /sessions — charging sessions heatmap. Now a ~2 KB shell that
    // fetches /sessions/body.gz from PROGMEM (v3.1 #103), so the old 20 KB
    // heap guard is gone — /sessions no longer 503s under heap pressure.
    _async.on("/sessions", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkHeapHeadroom(req, 24000)) return;
        _sendHtmlPage(req, wb_buildSessionsPage());
    });

    // GET /ota — firmware update page. Auth required.
    _async.on("/ota", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        // #102: head / body / foot parts, largest block is the ~10 KB head.
        if (!_checkHeapHeadroom(req, 14000)) return;
        _sendHtmlParts(req, wb_htmlHead("Firmware Update"), wb_buildOtaBody(),
                       wb_htmlFoot("/info"));
    });

    // GET /logs — auto-refreshing log viewer. Auth required.
    _async.on("/logs", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkHeapHeadroom(req, 16000)) return;
        _sendHtmlPage(req, wb_buildLogsPage());
    });

    // GET /settings/body.gz — pre-gzipped PROGMEM blob (task #75).
    // The blob is sent verbatim with Content-Encoding: gzip; the
    // browser decompresses on its side. beginResponse_P streams
    // directly from flash without copying into RAM.
    //
    // IMPORTANT: must be registered BEFORE /settings. AsyncWebServer
    // returns the first matching handler, and its canHandle() does
    // a prefix match when the registered URI has a path. /settings
    // would otherwise greedily match /settings/body.gz too.
    _async.on("/settings/body.gz", HTTP_GET,
        [](AsyncWebServerRequest* req) {
            if (!_checkAuth(req)) return;
            AsyncWebServerResponse* res = req->beginResponse_P(200,
                "text/html",
                (const uint8_t*)SETTINGS_BODY_GZ,
                SETTINGS_BODY_GZ_LEN);
            res->addHeader("Content-Encoding", "gzip");
            res->addHeader("Cache-Control", "public, max-age=300");
            res->addHeader("X-Uncompressed-Bytes",
                String((unsigned long)SETTINGS_BODY_RAW_LEN));
            req->send(res);
        });

    // GET /settings — shell page (small). The browser fetches the
    // ~56 KB body separately from /settings/body.gz so we don't
    // need chunked encoding here.
    _async.on("/settings", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        _sendHtmlPage(req, wb_buildSettingsPage());
    });
}

// =====================================================================
// Form-POST routes (/save, /reset). Field assignment + page-building
// extracted into wb_applySaveForm() / wb_applyResetAndPage() in
// wb_web.cpp; this just dispatches.
//
// NOTE: /api/config/import is NOT in this batch. It accepts a JSON
// body which AsyncWebServer needs to accumulate via a separate
// body-handler signature. Deferred to a follow-on commit so the
// pattern can be designed cleanly rather than retrofitted here.
// =====================================================================

static void _registerFormPostRoutes() {

    // POST /save — config form. wb_applySaveForm() reads ~20 fields
    // via the getter callable. Pass a lambda that reads from the
    // async request's form-encoded body (req->getParam(name, true)
    // — the `true` is `is_post`).
    _async.on("/save", HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkCsrf(req)) return;
        String page = wb_applySaveForm([req](const char* k) -> String {
            if (req->hasParam(k, true)) {
                return req->getParam(k, true)->value();
            }
            return String("");
        });
        req->send(200, "text/html", page);
        webServer.requestReboot();
    });

    // POST /reset — factory reset + reboot.
    _async.on("/reset", HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!_checkCsrf(req)) return;
        req->send(200, "text/html", wb_applyResetAndPage());
        webServer.requestReboot();
    });
}

// =====================================================================
// BLE-passthrough routes — the architectural reason for this whole
// migration. /api/command in particular is the route that 2.7.0's
// chunked-wait pump (step 9c) was working around. Running on
// AsyncTCP gives us a separate-from-main-loop execution context;
// xTaskNotifyWait here doesn't block the main task, doesn't need the
// pump.
//
// Trade-off: blocking AsyncTCP for the BAPI wait queues OTHER async
// requests behind it. AsyncTCP processes requests serially. During
// the migration window this is fine — most clients hit sync on port
// 80; after retiring sync, we'll revisit (deferred-response via SSE
// or req->_tempObject + cross-task wake from BLE drain).
//
// /api/ble-scan and /api/wifi-scan are similar — they block AsyncTCP
// for ~5-8 s but that's the same time the sync server blocks on its
// own task. No regression.
// =====================================================================

static void _registerBleRoutes() {

    // GET /api/ble-scan — kicks off an 8 s BLE scan, returns devices
    // as JSON. Blocking call on AsyncTCP task — extend TWDT so the
    // 5 s default doesn't kill the task mid-scan (manifests in the
    // browser as "TypeError: Failed to fetch" because the connection
    // drops when AsyncTCP panics).
    _async.on("/api/ble-scan", HTTP_GET, [](AsyncWebServerRequest* req) {
        wb_wdt::extendTo(15);
        String body = wb_runBleScan();
        wb_wdt::restore();
        // Single-copy: the body grows with the number of devices in range.
        _sendJson(req, std::move(body));
    });

    // GET /api/wifi-scan — kicks off a WiFi scan (~5 s).
    // Async server always runs in STA mode (started by wb_web_async::
    // begin() only when WiFi is up), so the AP-bypass branch from the
    // sync handler isn't applicable here — always auth-gate.
    // Same TWDT extension as ble-scan above — scanNetworks(false, ...,
    // 400 ms/channel) × 14 channels can hit ~5.6 s, right at the
    // default WDT threshold.
    _async.on("/api/wifi-scan", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        wb_wdt::extendTo(15);
        ScanResult r = wb_runWifiScan();
        wb_wdt::restore();
        req->send(r.status, "application/json", r.body);
    });

    // GET /api/command — the BAPI passthrough. Mirrors the sync
    // handler logic except:
    //   - No `?sync=1` escape hatch (deprecated, sync server still
    //     hosts it for legacy callers).
    //   - No chunked-pump (AsyncTCP task isn't shared with main loop,
    //     so blocking here doesn't starve MQTT/WS).
    //   - Single xTaskNotifyWait with the full waitMs timeout.
    // POST /api/heartbeat — failsafe heartbeat from HTTP controllers (the
    // integration from the Marketplace, or HACS on older Home Assistant;
    // add-on, scripts); same effect as MQTT
    // <base>/cmd/heartbeat. Authenticated like /api/command, no CSRF. Never
    // touches BLE: it only posts to the failsafe's mailbox and returns its
    // state, so it is cheap enough to call every few seconds.
    _async.on("/api/heartbeat", HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        wb_failsafe::noteHeartbeat("http");
        req->send(200, "application/json", wb_failsafe::stateJson());
    });

    _async.on("/api/command", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!_checkAuth(req)) return;
        if (!wallboxBLE.isConnected()) {
            req->send(503, "application/json",
                "{\"error\":\"BLE not connected\"}");
            return;
        }
        if (!tbAllow()) {
            AsyncWebServerResponse* res = req->beginResponse(429,
                "application/json",
                "{\"error\":\"rate_limited\",\"retry\":true}");
            res->addHeader("Retry-After", "1");
            req->send(res);
            return;
        }
        // ?wait=N: 0..8000 default 5000. Same clamp as sync. A larger
        // cap (tried 16000) starves the BLE task long enough to trigger
        // a watchdog panic — keep the cap at 8s.
        int waitMs = 5000;
        if (req->hasParam("wait")) {
            waitMs = req->getParam("wait")->value().toInt();
            if (waitMs < 0) waitMs = 0;
            if (waitMs > 8000) waitMs = 8000;
        }

        // Resolve action -> met + par.
        String action = req->hasParam("action")
            ? req->getParam("action")->value() : String("");
        // Crash-trace breadcrumb: record the action so a panic in
        // command dispatch land tells us which one was in flight.
        {
            String trace = "/api/command?action=" + action;
            wb_health::setBreadcrumbPath(trace.c_str());
        }
        String value = req->hasParam("value")
            ? req->getParam("value")->value() : String("");
        // Who sent it: charge-control actions log the client IP and owner tag,
        // so a repeated command can be traced to a browser, the HA integration
        // or an automation (#68: one tap on Stop arrived as three stops).
        if (action == "start" || action == "stop" || action == "resume") {
            Log.printf("[CMD] %s from %s owner='%s'\n", action.c_str(),
                       req->client()->remoteIP().toString().c_str(),
                       req->hasParam("owner") ? req->getParam("owner")->value().c_str() : "");
        }
        // Idempotent start/stop (#23): skip a start that's already charging, or
        // a stop that's already stopped. Some chargers (e.g. Pulsar Plus USA fw)
        // treat w_cha as a TOGGLE, so a redundant write flips the state the wrong
        // way; skipping also avoids a needless BLE round-trip. Report success —
        // we're already in the requested state.
        // Resolve action -> met + par via the shared planner (#179 — the single
        // copy both handlers use so the mapping / clamps / model logic can't
        // drift). `plan` lives to the end of the lambda; enqueueRequest copies
        // met/par, so plan.met.c_str() is safe below and no per-request String
        // storage / onDisconnect cleanup is needed anymore.
        wb_cmd::Plan plan = wb_cmd::buildCommand(
            action, value,
            req->hasParam("owner") ? req->getParam("owner")->value() : String(""),
            req->hasParam("met")   ? req->getParam("met")->value()   : String(""),
            req->hasParam("par")   ? req->getParam("par")->value()   : String(""));
        if (plan.outcome == wb_cmd::Plan::RESPOND) {
            req->send(plan.statusCode, "application/json", plan.responseJson);
            return;
        }
        // Low-heap guard. This handler blocks the async_tcp task for up to
        // waitMs while BLE answers, so other connections queue behind it, and
        // the reply then needs fresh allocations. The 2026-10-18 panic was one
        // of those failing (~300 bytes, heap exhausted). When free heap is
        // already critical, refuse fast instead: the integration treats a
        // failed BAPI read as "keep the previous value".
        if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < 12288) {
            AsyncWebServerResponse* res = req->beginResponse(503,
                "application/json", "{\"error\":\"heap_pressure\",\"retry\":true}");
            res->addHeader("Retry-After", "3");
            req->send(res);
            return;
        }

        const char* met = plan.met.c_str();
        String par = plan.par;

        // Async path. Enqueue with WAKE_AND_MQTT so a missed wake
        // still publishes to wallbox/response/<met> for polling.
        TaskHandle_t self = xTaskGetCurrentTaskHandle();
        xTaskNotifyStateClear(self);
        uint32_t bapiTimeout = (waitMs > 0)
            ? ((uint32_t)waitMs + 250) : 0;
        uint32_t reqId = wallboxBLE.enqueueRequest(
            met, par.c_str(),
            WallboxBLE::ReplyMode::WAKE_AND_MQTT, self, bapiTimeout);
        if (reqId == 0) {
            AsyncWebServerResponse* res = req->beginResponse(503,
                "application/json", "{\"error\":\"busy\",\"retry\":true}");
            res->addHeader("Retry-After", "1");
            req->send(res);
            return;
        }

        if (waitMs == 0) {
            // Pure async — return 202 + id immediately.
            String body = "{\"id\":" + String(reqId)
                        + ",\"status\":\"pending\"}";
            req->send(202, "application/json", body);
            return;
        }

        // Block AsyncTCP task on the per-request notify. Sliced to
        // 2-second chunks so we can feed the TWDT between slices.
        // The AsyncTCP task is subscribed to the task watchdog (5s
        // default) — a single waitMs up to 8000ms would trip it.
        // esp_task_wdt_reset() is a no-op if this task isn't
        // subscribed, so the call is safe either way.
        //
        // A wake is only a hint: AsyncTCP (3.5+) wakes its own service task,
        // which is this one, with xTaskNotifyGive whenever it queues a
        // network event, so a notify can arrive before our reply does
        // (30 Oct: /api/command answered "pending" in 0.36 s). After every
        // wake, check whether our reply is really there and otherwise keep
        // waiting until the deadline. AsyncTCP loses nothing: its loop
        // drains its queue before it sleeps again.
        uint32_t notified = 0;
        BaseType_t got = pdFALSE;
        String resp;
        const uint32_t deadline = millis() + (uint32_t)waitMs;
        for (;;) {
            int32_t left = (int32_t)(deadline - millis());
            if (left <= 0) break;
            uint32_t slice = left > 2000 ? 2000 : (uint32_t)left;
            if (xTaskNotifyWait(0, ULONG_MAX, &notified, pdMS_TO_TICKS(slice)) == pdTRUE &&
                wallboxBLE.tryFetchResponse(reqId, resp)) {
                got = pdTRUE;
                break;
            }
            esp_task_wdt_reset();
        }
        if (got != pdTRUE && wallboxBLE.tryFetchResponse(reqId, resp)) got = pdTRUE;
        if (got == pdTRUE) {
            if (resp.length()) {
                // Single-copy, shared_ptr pull-based send (same as every other
                // JSON endpoint). The direct req->send(200, type, String) path
                // copies the body into an AsyncBasicResponse AND builds a second
                // full copy in _respond, so a sizable reply (e.g. r_dca) needs
                // two copies live at once on the fragmented internal heap. That
                // transient peak panicked the async task under concurrent
                // /api/status polls (LoadProhibited in String::move, breadcrumb
                // bapi=q:r_dca, 2026-10-18). _sendJson never makes the second
                // copy.
                _sendJson(req, std::move(resp));
                return;
            }
        }
        // Deadline elapsed or notify race lost. Same fallback as sync:
        // BLE task will still complete and publish to MQTT; the caller
        // can poll /api/command_status?id=N.
        String body = "{\"id\":" + String(reqId) + ",\"status\":\"pending\"}";
        req->send(202, "application/json", body);
    });
}

// 3.0 task #78 step G — routes that take a JSON request body.
// AsyncWebServer doesn't surface POST bodies via getParam(); they
// arrive as chunked callbacks (the 5-arg "body handler" overload).
// We accumulate chunks into a request-scoped malloc'd buffer parked
// on req->_tempObject (which AsyncWebServerRequest's destructor
// free()s automatically), then the request handler runs once after
// the body is fully received and dispatches to wb_applyConfigImport.
static void _registerJsonBodyRoutes() {
    // Hard cap on accepted body size. Live config JSON is ~1-2 KB;
    // 8 KB is generous and small enough to fit comfortably in heap
    // alongside the other request state.
    constexpr size_t MAX_IMPORT_BODY = 8 * 1024;

    _async.on("/api/config/import", HTTP_POST,
        // requestHandler — called AFTER body is fully received.
        [](AsyncWebServerRequest* req) {
            if (!_checkAuth(req)) return;
            if (!_checkCsrf(req)) return;
            const char* buf = (const char*)req->_tempObject;
            if (!buf) {
                req->send(400, "application/json",
                    "{\"ok\":false,\"error\":\"missing body\"}");
                return;
            }
            ImportResult r = wb_applyConfigImport(String(buf));
            req->send(r.status, "application/json", r.body);
            if (r.reboot) webServer.requestReboot();
        },
        // uploadHandler — not used; this endpoint is JSON not multipart.
        NULL,
        // bodyHandler — invoked one or more times with body chunks.
        // Allocate the accumulation buffer on the FIRST chunk (when
        // `total` is known and `index` == 0). Reject oversize bodies
        // up front so we don't burn heap accumulating then bail.
        [MAX_IMPORT_BODY](AsyncWebServerRequest* req, uint8_t* data,
                          size_t len, size_t index, size_t total) {
            if (index == 0) {
                if (total == 0 || total > MAX_IMPORT_BODY) {
                    req->_tempObject = nullptr;
                    return;
                }
                char* buf = (char*)malloc(total + 1);
                if (!buf) {
                    req->_tempObject = nullptr;
                    return;
                }
                buf[total] = '\0';
                req->_tempObject = buf;
            }
            char* buf = (char*)req->_tempObject;
            if (buf && (index + len) <= MAX_IMPORT_BODY) {
                memcpy(buf + index, data, len);
            }
        }
    );
}

// =====================================================================
// 3.0 task #78 step I — /api/ota (firmware upload).
//
// Distinct route because AsyncWebServer has a dedicated upload-handler
// signature for multipart/form-data:
//   onUpload(req, filename, index, data, len, final)
// The per-chunk callback runs on AsyncTCP. The request handler (the
// first lambda) runs ONCE AFTER all chunks have been consumed — that
// is where we MUST send the response (sending from inside the upload
// handler is rejected by the library).
//
// We deliberately mirror the sync handler's behaviour byte-for-byte:
//   - auth check at the very first chunk before Update.begin() erases
//   - admission guard (otaInProgress + wb_health::canAcceptOta)
//   - BLE paused for the OTA window (5 min) — radio coex starves WiFi
//   - WDT extended to 60 s — Update.begin() erases the partition
//     synchronously and can take >5 s on a fresh partition
//   - first-byte magic check (ESP32 image starts with 0xE9)
//   - optional X-Firmware-MD5 integrity check
//   - truncation tolerance ±256 bytes for the multipart envelope
//   - response classification: 503+Retry-After for admission rejects,
//     500 for hard failures, 200 + reboot for success
//
// The reboot does NOT call ESP.restart() from the request handler.
// Instead we set webServer.requestReboot() — the main loop will
// observe the flag and ESP.restart() ~2 s later (see
// WBWebServer::loop). That gives AsyncTCP time to flush the 200
// response back to the client before the device dies.
//
// SYNC HANDLER STAYS IN PLACE. While the async route is fresh, the
// sync server still serves /api/ota on port 80; a broken async path
// can't brick the gateway because the user can fall back. Once the
// async OTA is exercised across both botts7+peter-mcc test rigs,
// the port swap can land and the sync handler retires.
// =====================================================================

// File-static OTA progress state. Safe to share across requests
// because the otaInProgress guard ensures only one upload is ever
// in flight. Declared at file scope so both lambdas inside
// _registerOtaRoute can capture them.
static bool   _asyncOtaError        = false;
static bool   _asyncOtaShouldReboot = false;
static size_t _asyncOtaTotalSize    = 0;
// True once THIS upload has actually paused BLE for the flash (past the
// admission checks). Only then may the error path un-pause — so an early
// reject (auth / another-OTA-in-progress / canAcceptOta) that returns BEFORE
// the pause can't cancel a pause it never took (which, for a concurrent upload,
// would un-pause BLE mid-flash of the real one — the panic race the pause
// exists to prevent).
static bool   _otaBlePaused         = false;
// Set by the body handler when a non-multipart (raw) body hits /api/ota.
// A real OTA is multipart/form-data and is dispatched to the upload
// handler; anything reaching the body handler is malformed.
static bool   _asyncOtaRawRejected  = false;

static void _registerOtaRoute() {
    _async.on("/api/ota", HTTP_POST,
        // requestHandler — runs ONCE after the upload completes
        // (or fails). Examines the file-static result vars below and
        // sends the appropriate response.
        [](AsyncWebServerRequest* req) {
            // Raw/malformed POST (no multipart part): the upload handler
            // never ran, so without this the empty-upload path would send
            // a misleading 200 "OK". Return 415 instead. (Reset the flag
            // for the next request.)
            if (_asyncOtaRawRejected) {
                _asyncOtaRawRejected = false;
                req->send(415, "application/json",
                    "{\"error\":\"OTA requires multipart/form-data with a "
                    "'firmware' file part; raw request bodies are rejected\"}");
                return;
            }
            if (_asyncOtaError) {
                // A failed OTA paused BLE (freeing resources for the flash) but
                // the flash never completed — un-pause so BLE reconnects instead
                // of sitting down for the whole pause window. Gated: only if THIS
                // upload actually took the pause (not an early admission reject).
                if (_otaBlePaused) {
                    wallboxBLE.pause(0);
                    _otaBlePaused = false;
                }
                if (otaRetryAfterSec > 0) {
                    AsyncWebServerResponse* res = req->beginResponse(503,
                        "application/json",
                        String("{\"error\":\"") + otaRejectReason
                            + "\",\"retry_after\":"
                            + String(otaRetryAfterSec) + "}");
                    res->addHeader("Retry-After",
                        String(otaRetryAfterSec));
                    req->send(res);
                } else {
                    // Surface the actual flash-layer reason (begin/write/magic/
                    // truncation) so HA shows something actionable instead of a
                    // bare "Upload failed".
                    String why = otaRejectReason.length()
                        ? otaRejectReason : String("upload failed");
                    req->send(500, "text/plain", why);
                }
            } else {
                req->send(200, "text/plain", "OK");
                if (_asyncOtaShouldReboot) {
                    // Defer the actual ESP.restart() to the main loop —
                    // see WBWebServer::loop. ~2 s after the flag is set
                    // the loop calls ESP.restart(), giving AsyncTCP
                    // time to flush this 200.
                    webServer.requestReboot();
                }
            }
        },
        // uploadHandler — per-chunk. State (totalSize, error) lives
        // file-static below; the otaInProgress guard ensures only one
        // OTA is ever in flight so static is safe.
        [](AsyncWebServerRequest* req, String filename,
           size_t index, uint8_t* data, size_t len, bool final) {
            if (index == 0) {
                // ---- START ----
                otaRetryAfterSec = 0;
                otaRejectReason  = String();
                _asyncOtaError = false;
                _asyncOtaShouldReboot = false;
                _asyncOtaTotalSize = 0;
                _otaBlePaused = false;   // set true only once we take the pause

                // SECURITY: auth check BEFORE Update.begin() erases
                // the partition. _checkAuth handles the 401 response;
                // we just need to flag the error so the request
                // handler stays quiet (AsyncWebServer requires the
                // request handler to send something or the connection
                // hangs; we send 500 in the error path below).
                if (!_checkAuth(req)) {
                    _asyncOtaError = true;
                    return;
                }
                if (otaInProgress) {
                    _asyncOtaError    = true;
                    otaRetryAfterSec  = 10;
                    otaRejectReason   = "another OTA already in progress";
                    return;
                }
                String reason;
                if (!wb_health::canAcceptOta(reason)) {
                    _asyncOtaError    = true;
                    otaRetryAfterSec  =
                        (uint16_t)wb_health::otaRetryAfterSeconds();
                    otaRejectReason   = reason;
                    return;
                }

                Log.printf("[OTA-async] Upload start: %s\n",
                    filename.c_str());
                otaInProgress = true;

                wallboxBLE.pause(5 * 60 * 1000);  // 5 min
                _otaBlePaused = true;             // now the error path may un-pause

                size_t expected = (size_t)req->contentLength();
                expectedOtaSize = expected;

                const esp_partition_t* partition =
                    esp_ota_get_next_update_partition(NULL);
                // Size sanity-check BEFORE extending the WDT so an early
                // return here doesn't leak the relaxed timeout (task
                // #106 audit fix).
                if (partition && expected > 0 &&
                        expected > partition->size) {
                    Log.printf("[OTA-async] REJECTED: payload (%u) "
                               "larger than partition (%u)\n",
                               (unsigned)expected,
                               (unsigned)partition->size);
                    _asyncOtaError = true;
                    otaInProgress  = false;
                    return;
                }

                wb_wdt::extendTo(60);  // erase can take >5 s

                bool ok = expected > 0
                    ? Update.begin(expected)
                    : Update.begin(UPDATE_SIZE_UNKNOWN);
                if (!ok) {
                    Log.printf("[OTA-async] Begin failed: %s\n",
                        Update.errorString());
                    otaRejectReason = String("flash begin failed: ")
                        + Update.errorString();
                    // Restore before returning — `final` may not fire to
                    // clean up later. Idempotent if it does.
                    wb_wdt::restore();
                    _asyncOtaError = true;
                    return;
                }
                if (req->hasHeader("X-Firmware-MD5")) {
                    String md5 =
                        req->getHeader("X-Firmware-MD5")->value();
                    md5.trim();
                    md5.toLowerCase();
                    if (md5.length() == 32) {
                        if (Update.setMD5(md5.c_str())) {
                            Log.printf("[OTA-async] Expecting MD5 %s\n",
                                md5.c_str());
                        }
                    }
                }
            }

            if (!_asyncOtaError && len > 0) {
                // ---- WRITE ----
                if (_asyncOtaTotalSize == 0 && len > 0) {
                    if (data[0] != 0xE9) {
                        Log.println("[OTA-async] REJECTED: not ESP32 "
                                    "firmware (magic byte != 0xE9)");
                        otaRejectReason =
                            "not a valid ESP32 firmware image (bad magic byte)";
                        Update.abort();
                        _asyncOtaError = true;
                        return;
                    }
                    Log.println("[OTA-async] Firmware magic byte OK");
                }
                if (Update.write(data, len) != len) {
                    Log.printf("[OTA-async] Write failed: %s\n",
                        Update.errorString());
                    otaRejectReason = String("flash write failed: ")
                        + Update.errorString();
                    _asyncOtaError = true;
                }
                _asyncOtaTotalSize += len;
            }

            if (final) {
                // ---- END ----
                otaInProgress = false;
                wb_wdt::restore();

                if (!_asyncOtaError && expectedOtaSize > 0) {
                    size_t diff = (_asyncOtaTotalSize < expectedOtaSize)
                        ? expectedOtaSize - _asyncOtaTotalSize
                        : _asyncOtaTotalSize - expectedOtaSize;
                    // expectedOtaSize is the request Content-Length. This
                    // handler only ever receives multipart/form-data (HA's
                    // integration + the OTA page both post that way), so the
                    // Content-Length includes the boundary + Content-Disposition
                    // header + trailing boundary — a few hundred bytes that are
                    // NOT written to flash. The old 256-byte tolerance
                    // false-tripped on longer boundaries and aborted valid
                    // uploads, forcing USB re-flashes (gambys, ManuMaxGit). Allow
                    // a generous margin for framing; a real truncation is still
                    // caught by Update.end(true)'s image checksum below.
                    if (diff > 4096) {
                        Log.printf("[OTA-async] TRUNCATED: expected ~%u "
                                   "bytes, got %u — aborting\n",
                                   (unsigned)expectedOtaSize,
                                   (unsigned)_asyncOtaTotalSize);
                        otaRejectReason = "upload truncated (received fewer "
                                          "bytes than expected)";
                        _asyncOtaError = true;
                    }
                }

                if (_asyncOtaError) {
                    Update.abort();
                    if (otaRetryAfterSec > 0) {
                        wb_ota_history::recordOta(millis() / 1000,
                            WB_VERSION, _asyncOtaTotalSize, false,
                            (String("rejected: ") + otaRejectReason).c_str());
                    } else {
                        wb_ota_history::recordOta(millis() / 1000,
                            WB_VERSION, _asyncOtaTotalSize, false,
                            "aborted");
                    }
                } else if (Update.end(true)) {
                    Log.printf("[OTA-async] Success! %u bytes written\n",
                        (unsigned)_asyncOtaTotalSize);
                    // The installed (TO) version is backfilled by recordBoot()
                    // when the new firmware boots — #13 follow-up. See
                    // wb_ota_history.cpp for why we can't read it here.
                    wb_ota_history::recordOta(millis() / 1000,
                        WB_VERSION, _asyncOtaTotalSize, true, "ok");
                    wb_health::markOtaSuccess();
                    _asyncOtaShouldReboot = true;
                } else {
                    Log.printf("[OTA-async] End failed: %s\n",
                        Update.errorString());
                    wb_ota_history::recordOta(millis() / 1000,
                        WB_VERSION, _asyncOtaTotalSize, false,
                        Update.errorString());
                    _asyncOtaError = true;
                }
            }
        },
        // bodyHandler — fires ONLY for non-multipart request bodies. A
        // multipart upload is dispatched to the upload handler above and
        // never reaches here (see ESPAsyncWebServer WebRequest.cpp: a
        // multipart body goes through _parseMultipartPostByte, a raw body
        // through handleBody). So any body landing here is a raw/malformed
        // POST. Flag it on the first chunk; the request handler turns that
        // into a 415. The bytes still stream through harmlessly (they're
        // not buffered), but the firmware Update path never touches them.
        [](AsyncWebServerRequest* req, uint8_t* data, size_t len,
           size_t index, size_t total) {
            (void)req; (void)data; (void)len; (void)total;
            if (index == 0) _asyncOtaRawRejected = true;
        }
    );
}

void begin() {
    _registerReadOnlyRoutes();
    _registerStaticAndPostRoutes();
    _registerHtmlPages();
    _registerFormPostRoutes();
    _registerBleRoutes();
    _registerJsonBodyRoutes();
    _registerOtaRoute();
    // 3.0 task #82: register the AsyncWebSocket handler so /ws lives
    // on the same port (:80) as everything else. wbws::begin() is
    // called from main.cpp's setup() to wire the onEvent callback;
    // here we just plumb the handler into the async webserver before
    // starting it.
    _async.addHandler(&wbws::handler());
    // ESPAsyncWebServer doesn't auto-respond 404 for unregistered
    // routes — without onNotFound() it falls through to a 500. Match
    // the sync server's behavior (the sync WebServer auto-404s).
    _async.onNotFound([](AsyncWebServerRequest* req) {
        req->send(404, "text/plain", "Not Found");
    });
    // Stamp every request's path into the crash breadcrumb, so a panic or a
    // wb_heapwatch heap-low / failed-alloc record names the endpoint in
    // flight, not just the last /api/command. url() is a const ref: no
    // allocation. /api/command overwrites it with its ?action= form.
    _async.addMiddleware([](AsyncWebServerRequest* req, ArMiddlewareNext next) {
        wb_health::setBreadcrumbPath(req->url().c_str());
        next();
    });
    _async.begin();
    Log.println("[Web-async] Listening on :80 (production, post port-swap)");
}

}  // namespace wb_web_async

#else  // !WB_ASYNC_WEB

// Flag OFF: stub. begin() compiles to a no-op return; the async
// library symbols are unreferenced and dead-stripped by the linker.
namespace wb_web_async {
void begin() {}
}

#endif  // WB_ASYNC_WEB
