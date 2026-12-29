#pragma once
// The /setup wizard: see wb_form_page.h. Fixed body: web/setup_body.html.

#include <Arduino.h>

namespace wb_setup_page {

String shell();           // between the shared page head and foot
const uint8_t* bodyGz();  // the gzipped body, in flash
size_t bodyGzLen();

}  // namespace wb_setup_page
