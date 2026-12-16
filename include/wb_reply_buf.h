#pragma once
// Buffer policy for bapi::ResponseParser: one reserved block is kept across
// commands and a normal reply is handed out as a right-sized copy. Before, each
// command reserved a fresh 4 KB block and the reply took it away, so classic
// ESP32 gateways did a malloc(4112) per command and fragmented internal heap.
//
// Header-only and templated on the string type so the policy can be
// host-tested with a counting mock (test/host/test_reply_buf.cpp); the
// firmware uses it with Arduino String. Str needs: length(), remove(0),
// reserve(n), copy construction and a move constructor that takes the
// source's block.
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

// Hand out the reply and keep the block for the next command.
//
// A normal reply (up to keepBytes) is handed out as a right-sized copy, so
// the reserved block stays with the parser. Two cases move the buffer out
// instead, so the reply never needs a second block:
//  - the copy failed: Arduino String returns an empty string with no error
//    when it can't allocate, and clearing buf after that would lose the
//    reply on exactly the tight heap this policy is for;
//  - the reply is bigger than keepBytes (r_log): the big block goes with
//    the reply rather than being copied while it is still held.
// After a move the next command re-reserves keepBytes (here and in reset()).
template <class Str>
inline Str take(Str& buf, size_t keepBytes) {
    if (buf.length() <= keepBytes) {
        Str taken(buf);
        if (taken.length() == buf.length()) {
            buf.remove(0);      // length 0, capacity kept
            return taken;
        }
    }
    Str moved(static_cast<Str&&>(buf));
    buf.reserve(keepBytes);     // may fail on a tight heap; reset() retries
    return moved;
}

}  // namespace wb_reply_buf
