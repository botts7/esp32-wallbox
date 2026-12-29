// See wb_setup_page.h.
#include "wb_setup_page.h"

#include "_gen_setup_body_gz.h"  // pre-gzipped web/setup_body.html
#include "wb_config.h"
#include "wb_form_page.h"

namespace wb_setup_page {

// 3.0: human-readable mapping of esp-wifi disconnect reason codes for
// the captive-portal "your last attempt failed" banner. Reason codes
// come from wifi_err_reason_t in esp_wifi_types.h. Only the cases a
// home-user will plausibly hit are spelled out; everything else falls
// through to a generic "code N" message so the user has SOMETHING
// concrete to share when asking for help.
static String wifiReasonExplain(uint8_t r) {
    switch (r) {
        case 2:    // AUTH_EXPIRE
        case 15:   // 4WAY_HANDSHAKE_TIMEOUT
        case 202:  // AUTH_FAIL
        case 204:  // HANDSHAKE_TIMEOUT
            return "The Wi-Fi password looks wrong. Double-check it (case-sensitive). "
                   "If your router's name has spaces or special characters, type the SSID by hand instead of using Scan.";
        case 201:  // NO_AP_FOUND
            return "Could not find your network. Either the SSID was mistyped, "
                   "or your router is on the 5 GHz band only — the gateway only sees 2.4 GHz networks.";
        case 5:    // ASSOC_TOOMANY
            return "Your router refused the connection (too many clients, or this MAC may be on a deny list).";
        case 13:   // INVALID_PMKID / IE_INVALID
        case 14:   // CHALLENGE_FAIL
            return "Authentication negotiation failed. If your router uses WPA3-only, switch it to WPA2/WPA3 mixed mode — the gateway is WPA2.";
        case 1:    // UNSPECIFIED (or our synthetic "never got there")
            return "The gateway couldn't reach your network. Likely causes: SSID mistyped, router on 5 GHz only, or out of range.";
        default:
            return "Connection failed for an uncommon reason. See the per-boot diagnostics in /info for the full picture.";
    }
}

// The prior boot's WiFi failure (if any), shown at the top of the wizard so the
// user knows what went wrong before retyping credentials.
String shell() {
    String extra;
    const uint8_t reason = configMgr.lastWifiFailReason();
    if (reason > 0) {
        extra = ",\"fail\":{";
        wb_form_page::add(extra, "ssid", configMgr.lastWifiFailSsid());
        wb_form_page::add(extra, "why", wifiReasonExplain(reason));
        wb_form_page::add(extra, "code", String((unsigned)reason));
        extra += "}";
    }
    return wb_form_page::shell("/setup/body.gz", extra);
}

const uint8_t* bodyGz() { return SETUP_BODY_GZ; }
size_t bodyGzLen() { return SETUP_BODY_GZ_LEN; }

}  // namespace wb_setup_page
