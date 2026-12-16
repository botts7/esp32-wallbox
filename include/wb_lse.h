#pragma once
// r_lse (live-session feed) clean-up, applied to EVERY r_lse payload the
// gateway publishes: the periodic cache (MQTT r_lse topic + WS feed) and the
// /api/command passthrough that also lands on response/r_lse.
//
//  - strips r.user_id (the Wallbox account id) so it never reaches MQTT, the
//    WS feed or a cache consumer;
//  - adds r.solar_power / r.grid_power (kW), the live solar / grid split of
//    the car's draw (wb_lse_split.h, discussion #10).
//
// Before this, the passthrough published the raw reply, so response/r_lse
// alternated between the cleaned cache (with the split) and the raw reply
// (without it, and with user_id).

#include <Arduino.h>
#include <ArduinoJson.h>
#include "wb_lse_split.h"

namespace wb_lse {

// Strip user_id and add the split in place on a parsed r_lse document.
inline void cleanDoc(JsonDocument& d) {
    if (!d["r"].is<JsonObject>()) return;
    JsonObject r = d["r"];
    r.remove("user_id");
    JsonVariantConst cp = r["charging_power"];
    if (!cp.is<double>()) return;
    // No surplus field (no meter) counts as 0: all grid.
    JsonVariantConst sp = r["active_feature"]["surplus_power"];
    wb_lse_split::Split s = wb_lse_split::split(
        cp.as<double>(), sp.is<double>() ? sp.as<double>() : 0.0);
    r["solar_power"] = round(s.solarKw * 1000.0) / 1000.0;
    r["grid_power"]  = round(s.gridKw * 1000.0) / 1000.0;
}

// Same, on a serialized payload. Returns false (json untouched) when it does
// not parse, so the caller can decide whether to drop it.
inline bool cleanJson(String& json) {
    JsonDocument d;
    if (deserializeJson(d, json) != DeserializationError::Ok) return false;
    cleanDoc(d);
    String out;
    serializeJson(d, out);
    json = std::move(out);
    return true;
}

}  // namespace wb_lse
