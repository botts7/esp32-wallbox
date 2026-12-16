#include "bapi.h"
#include "wb_reply_buf.h"

namespace bapi {

// ---- BAPI framing ----
// Wire format: b"EaE" + 1-byte length + payload + 1-byte checksum
// If payload >= 256 bytes: b"EaE" + 0x00 + ascii_length + 0x00 + payload + checksum

static uint8_t calcChecksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; i++) sum += data[i];
    return sum & 0xFF;
}

String frame(const String& json_payload) {
    size_t plen = json_payload.length();
    String out;
    // Pre-reserve so the += chain doesn't realloc — frame() is on
    // the BAPI write path which is hot under sustained polling.
    // Worst case: 3-byte EaE + 4-byte ASCII length frame + payload +
    // 1-byte checksum. payload typically < 256 bytes; reserve gives
    // headroom for the longer s_sch / s_ecos write payloads.
    out.reserve(plen + 16);

    // EaE prefix
    out += 'E';
    out += 'a';
    out += 'E';

    if (plen < 256) {
        out += (char)plen;
    } else {
        out += (char)0;
        out += String(plen);
        out += (char)0;
    }

    out += json_payload;

    // Checksum over everything before this byte
    uint8_t cs = calcChecksum((const uint8_t*)out.c_str(), out.length());
    out += (char)cs;

    return out;
}

String buildCmd(const char* met, const char* par, int id) {
    // Build minimal JSON: {"met":"xxx","par":yyy,"id":n}
    // Pre-reserve to avoid the realloc chain across 6 += operations.
    // 128 bytes covers every BAPI command with comfortable headroom;
    // even s_sch with a full schedule body fits.
    String json;
    json.reserve(128);
    json += "{\"met\":\"";
    json += met;
    json += "\",\"par\":";
    json += par;  // already JSON (null, 32, {"pin":"1234"}, etc.)
    json += ",\"id\":";
    json += String(id);
    json += "}";
    return json;
}

// ---- Response parser ----
// Responses are raw JSON (no EaE framing). May arrive in multiple
// BLE notifications (20-byte MTU chunks).

void ResponseParser::reset() {
    // Keep the 4 KB accumulation block across commands (wb_reply_buf.h):
    // feed()'s `_buf += c` chain then never reallocates on the NimBLE host
    // task for a normal reply, and there is no per-command malloc(4112) to
    // fragment internal heap on classic ESP32. A buffer that grew past
    // kReserveBytes (r_log, or a desync up to kMaxBufBytes) is released.
    wb_reply_buf::reset(_buf, kReserveBytes);
    _braceDepth = 0;
    _inString = false;
    _escape = false;
}

String ResponseParser::takeBuffer() {
    // Right-sized copy of the reply (usually a few hundred bytes), so the
    // parser keeps its 4 KB block; moved out instead if the copy can't be
    // allocated or the reply is bigger than the block (wb_reply_buf.h).
    _braceDepth = 0;
    _inString = false;
    _escape = false;
    return wb_reply_buf::take(_buf, kReserveBytes);
}

bool ResponseParser::feed(const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        char c = (char)data[i];

        // Framing-desync backstop. The buffer only clears when a complete
        // brace-balanced object arrives or the next command calls reset(). A
        // single stray/dropped byte on a marginal link — a leading '}' (drives
        // depth negative so it can never return to 0), or an unbalanced '"'
        // (sticks _inString so braces stop counting) — would otherwise make
        // every subsequent byte accumulate forever, exhausting internal heap.
        // This is far more likely on the Plus/BGX path where responses stream
        // as async notifications. No real BAPI response approaches this size
        // (r_log, the largest, is a few KB), so exceeding it means we have lost
        // sync: drop what we have and resync from the next '{'. Bytes up to the
        // next object start are discarded, which is the correct recovery.
        if (_buf.length() >= kMaxBufBytes) {
            reset();
            if (c != '{') continue;  // wait for a fresh object start
        }

        _buf += c;

        if (_escape) {
            _escape = false;
            continue;
        }
        if (c == '\\' && _inString) {
            _escape = true;
            continue;
        }
        if (c == '"') {
            _inString = !_inString;
            continue;
        }
        if (_inString) continue;

        if (c == '{') _braceDepth++;
        else if (c == '}') {
            _braceDepth--;
            if (_braceDepth == 0 && _buf.length() > 0) {
                return true;  // complete JSON object
            }
            // A '}' with no matching '{' means we started mid-frame (a dropped
            // opening packet). Depth can never climb back to 0, so every later
            // byte would accumulate forever. Resync: discard and wait for the
            // next object start rather than growing without bound.
            if (_braceDepth < 0) reset();
        }
    }
    return false;
}

int ResponseParser::responseId() const {
    JsonDocument doc;
    if (deserializeJson(doc, _buf) != DeserializationError::Ok) return -1;
    return doc["id"] | -1;
}

bool ResponseParser::isError() const {
    JsonDocument doc;
    if (deserializeJson(doc, _buf) != DeserializationError::Ok) return false;
    return doc.containsKey("error");
}

} // namespace bapi
