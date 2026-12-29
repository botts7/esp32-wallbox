#pragma once
// The /config page (#102).
//
// It used to be built as one ~25 KB page in RAM. On a classic ESP32 that is
// nearly all the free heap, and while it was being sent WiFi/lwIP could not get
// the 1.5 KB buffers they need, so the gateway dropped off the network.
//
// Now the fixed part (web/config_body.html) is gzipped at build time and sent
// straight from flash at /config/body.gz. Only the saved values are built in
// RAM: a ~2 KB script in the page shell that sets window.WB_CFG, which the body
// uses to fill the form.

#include <Arduino.h>

namespace wb_config_page {

// Everything between the shared page head and foot: the values and the loader.
String shell();

// The gzipped body, in flash.
const uint8_t* bodyGz();
size_t bodyGzLen();

}  // namespace wb_config_page
