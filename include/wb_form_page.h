#pragma once
// Shared by the pages that edit the saved settings: /config and /setup (#102).
//
// Each used to be built as one 25 to 27 KB page in RAM. On a classic ESP32 that
// is nearly all the free heap, and while it was being sent WiFi/lwIP could not
// get the 1.5 KB buffers they need, so the gateway dropped off the network.
//
// Now the fixed part (web/<page>_body.html) is gzipped at build time and sent
// straight from flash. Only the saved values are built in RAM: a ~2 KB script
// that sets window.WB_CFG, which the body uses to fill its form
// (web/fill_form.js).

#include <Arduino.h>

namespace wb_form_page {

// Append a "name":value member to a JSON object being built in `out`. Strings
// are escaped so they are also safe inside a <script> block.
void add(String& out, const char* name, const String& v);
void add(String& out, const char* name, bool v);

// Everything between the shared page head and foot: the saved values, plus the
// loader for the body at `bodyUrl`. `extra` holds more WB_CFG members, as built
// by add() (leading comma included).
String shell(const char* bodyUrl, const String& extra = String());

}  // namespace wb_form_page
