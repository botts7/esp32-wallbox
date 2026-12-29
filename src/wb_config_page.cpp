// See wb_config_page.h.
#include "wb_config_page.h"

#include "_gen_config_body_gz.h"  // pre-gzipped web/config_body.html
#include "wb_ble.h"
#include "wb_config.h"
#include "wb_net.h"
#include "wb_web.h"

extern String csrfToken;
void ensureCsrfToken();

namespace wb_config_page {

// JSON string that is also safe inside a <script> block: a saved value holding
// "</script>" must not end it.
static void addString(String& out, const String& v) {
    String e = wb_jsonEsc(v);
    e.replace("<", "\\u003c");
    out += '"';
    out += e;
    out += '"';
}

static void add(String& out, const char* name, const String& v) {
    if (!out.endsWith("{")) out += ',';
    out += '"';
    out += name;
    out += "\":";
    addString(out, v);
}

static void add(String& out, const char* name, bool v) {
    if (!out.endsWith("{")) out += ',';
    out += '"';
    out += name;
    out += v ? "\":true" : "\":false";
}

// Names in "v" are the form field names that wb_applySaveForm() reads. Secrets
// are never sent, only whether one is saved.
static void appendValues(String& out) {
    const WBConfig& cfg = configMgr.get();
    out += "{\"v\":{";
    add(out, "wifi_ssid", cfg.wifiSSID);
    add(out, "mqtt_host", cfg.mqttHost);
    add(out, "mqtt_port", String(cfg.mqttPort));
    add(out, "mqtt_cid", cfg.mqttClientId);
    add(out, "mqtt_user", cfg.mqttUser);
    add(out, "ble_addr", cfg.bleAddr);
    add(out, "auth_en", String(cfg.authEnabled ? "1" : "0"));
    add(out, "auth_user", cfg.authUser);
    add(out, "chg_model", cfg.chargerModel);
    add(out, "ble_svc", cfg.bleService);
    add(out, "ble_chr", cfg.bleChar);
    add(out, "ble_txchr", cfg.bleTxChar);
    add(out, "poll_status", String(cfg.statusPollMs));
    add(out, "poll_rt", String(cfg.realtimePollMs));
    add(out, "rem_lead", String(cfg.reminderLeadMin));
    add(out, "mains_v", String(cfg.mainsVoltage));
    add(out, "ctrl_owner", cfg.controlOwner);
    add(out, "ha_prefix", cfg.haDiscoveryPrefix);
    add(out, "ha_devid", cfg.haDeviceId);
    add(out, "ha_disc", String(cfg.haDiscoveryEnabled ? "1" : "0"));
    add(out, "fs_en", String(cfg.failsafeEnabled ? "1" : "0"));
    add(out, "fs_haoff", String(cfg.failsafeHaOffline ? "1" : "0"));
    add(out, "fs_to", String(cfg.failsafeTimeoutS));
    add(out, "fs_amp", String(cfg.failsafeAmps));
    out += "},\"saved\":{";
    add(out, "wifi_pass", cfg.wifiPass.length() > 0);
    add(out, "mqtt_pass", cfg.mqttPass.length() > 0);
    add(out, "ble_pin", cfg.blePin.length() > 0);
    add(out, "auth_pass", cfg.authPass.length() > 0);
    out += "}";
    const bool netOk = wb_net::isConnected();
    add(out, "net", netOk ? wb_net::localIP().toString()
                          : String(wb_net::isWired() ? "No link" : "No WiFi"));
    add(out, "netOk", netOk);
    add(out, "ble", String(wallboxBLE.stateStr()));
    add(out, "bleOk", wallboxBLE.isConnected());
    out += "}";
}

String shell() {
    ensureCsrfToken();
    String page;
    page.reserve(3072);
    page += "<script>window.WB_CSRF='";
    page += csrfToken;
    page += "';window.WB_CFG=";
    appendValues(page);
    page += ";</script>";
    page += R"HTML(
<div class='loading' id='cfg-stub'><div class='ld-spin'></div>Loading Config...</div>
<div id='cfg-body'></div>
<script>
(function(){var tries=0;function load(){fetch('/config/body.gz',{cache:'no-store'}).then(function(r){if(!r.ok)throw new Error('HTTP '+r.status);return r.text()}).then(function(html){var t=document.getElementById('cfg-body');t.innerHTML=html;t.querySelectorAll('script').forEach(function(o){var s=document.createElement('script');s.textContent=o.textContent;o.parentNode.replaceChild(s,o)});var st=document.getElementById('cfg-stub');if(st)st.remove()}).catch(function(e){if(++tries<4){setTimeout(load,1500*tries);return}var st=document.getElementById('cfg-stub');if(st){st.textContent='Failed to load Config: '+(e.message||e);st.style.color='#ef4444'}})}load()})();
</script>
)HTML";
    return page;
}

const uint8_t* bodyGz() { return CONFIG_BODY_GZ; }
size_t bodyGzLen() { return CONFIG_BODY_GZ_LEN; }

}  // namespace wb_config_page
