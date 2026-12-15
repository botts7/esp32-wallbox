#pragma once
// Buffer policy for bapi::ResponseParser: one reserved block is kept across
// commands and every reply is handed out as a right-sized copy. Before, each
// command reserved a fresh 4 KB block and the reply took it away, so classic
// ESP32 gateways did a malloc(4112) per command and fragmented internal heap.
//
// Header-only and templated on the string type so the policy can be
// host-tested with a counting mock (test/host/test_reply_buf.cpp); the
// firmware uses it with Arduino String. Str needs: length(), remove(0),
// reserve(n), default/copy construction and assignment.
#include <stddef.h>

namespace wb_reply_buf {

// Clear the buffer for the next command. Keeps the reserved block; a buffer
// that grew past keepBytes (a big reply such as r_log, or a framing desync)
// is released so a rare large reply doesn't stay pinned.
template <class Str>
inline void reset(Str& buf, size_t keepBytes) {
    if (buf.length() > keepBytes) {
        // Arduino String never shrinks on assignment (`buf = String()` keeps
        // the capacity), so move the block into a temporary that frees it.
        Str dropped(static_cast<Str&&>(buf));
    } else {
        buf.remove(0);      // length 0, capacity kept
    }
    buf.reserve(keepBytes); // no-op while the block is held
}

// Hand out the reply as a right-sized copy and keep the block for the next
// command.
template <class Str>
inline Str take(Str& buf, size_t keepBytes) {
    Str taken(buf);
    reset(buf, keepBytes);
    return taken;
}

}  // namespace wb_reply_buf
