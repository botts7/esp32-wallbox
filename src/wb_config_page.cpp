// See wb_config_page.h.
#include "wb_config_page.h"

#include "_gen_config_body_gz.h"  // pre-gzipped web/config_body.html
#include "wb_form_page.h"

namespace wb_config_page {

String shell() { return wb_form_page::shell("/config/body.gz"); }
const uint8_t* bodyGz() { return CONFIG_BODY_GZ; }
size_t bodyGzLen() { return CONFIG_BODY_GZ_LEN; }

}  // namespace wb_config_page
