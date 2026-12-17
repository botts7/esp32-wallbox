// Host unit test for wb_reply_buf (BLE response parser buffer policy).
// Compile: g++ -std=c++11 -Iinclude test/host/test_reply_buf.cpp -o test_reply_buf
#include "wb_reply_buf.h"
#include <cassert>
#include <cstdio>
#include <string>

// Minimal stand-in for Arduino String (arduino-esp32 WString) that records its
// capacity and heap allocations: a copy gets a right-sized block, assignment
// never shrinks the target, and the move constructor steals the source's
// block, leaving the source empty with no capacity. failNext makes the next
// copy fail the way WString does when it can't allocate: an empty string and
// no error.
struct MockStr {
    static int allocs;
    static bool failNext;
    std::string s;
    size_t cap = 0;

    MockStr() {}
    MockStr(const MockStr& o) {
        if (failNext) { failNext = false; return; }   // OOM: empty, no error
        s = o.s; grow(o.s.size());
    }
    MockStr(MockStr&& o) : s(o.s), cap(o.cap) { o.s.clear(); o.cap = 0; }
    MockStr& operator=(const MockStr& o) { s = o.s; grow(o.s.size()); return *this; }
    MockStr& operator=(MockStr&& o) { s = o.s; grow(o.s.size()); o.s.clear(); return *this; }
    size_t length() const { return s.size(); }
    void remove(size_t index) { if (index < s.size()) s.resize(index); }
    bool reserve(size_t n) { grow(n); return true; }
    void append(const std::string& x) { grow(s.size() + x.size()); s += x; }
private:
    void grow(size_t n) { if (n > cap) { cap = n; allocs++; } }
};
int MockStr::allocs = 0;
bool MockStr::failNext = false;

static const size_t kKeep = 4096;

int main() {
    // 1. Capacity is kept across commands: one block, no malloc per command.
    {
        MockStr buf;
        wb_reply_buf::reset(buf, kKeep);
        assert(buf.cap == kKeep && buf.length() == 0);
        const int allocsAfterFirst = MockStr::allocs;
        for (int i = 0; i < 100; i++) {
            buf.append("{\"jsonrpc\":\"2.0\",\"id\":1,\"r\":{\"cur\":16}}");
            MockStr reply = wb_reply_buf::take(buf, kKeep);
            (void)reply;
            wb_reply_buf::reset(buf, kKeep);
            assert(buf.cap == kKeep && buf.length() == 0);
        }
        // Only the 100 right-sized reply copies allocated; the 4 KB block didn't move.
        assert(MockStr::allocs - allocsAfterFirst == 100);
    }

    // 2. takeBuffer() returns a right-sized copy with the full reply.
    {
        MockStr buf;
        wb_reply_buf::reset(buf, kKeep);
        const std::string json = "{\"r\":{\"cur\":16,\"st\":194}}";
        buf.append(json);
        MockStr reply = wb_reply_buf::take(buf, kKeep);
        assert(reply.s == json);
        assert(reply.cap == json.size());      // not 4 KB
        assert(buf.length() == 0 && buf.cap == kKeep);
    }

    // 3. A buffer that grew past the reserve (r_log, desync) is released and
    //    the next reset re-reserves just the normal block.
    {
        MockStr buf;
        wb_reply_buf::reset(buf, kKeep);
        buf.append(std::string(10000, 'x'));    // grew past kKeep
        assert(buf.cap >= 10000);
        wb_reply_buf::reset(buf, kKeep);        // e.g. kMaxBufBytes backstop
        assert(buf.length() == 0 && buf.cap == kKeep);   // big block freed, not kept

        // Guard against the trap this policy avoids: plain assignment of an
        // empty string keeps the capacity, it doesn't free.
        {
            MockStr t; t.append(std::string(9000, 'q'));
            t = MockStr();
            assert(t.cap >= 9000);
        }

        // A big reply moves out with its block: no second 6 KB block while
        // the first is held, then just the normal 4 KB block is re-reserved.
        buf.append(std::string(6000, 'y'));
        const size_t bigCap = buf.cap;
        const int allocsBefore = MockStr::allocs;
        MockStr big = wb_reply_buf::take(buf, kKeep);
        assert(big.length() == 6000 && big.cap == bigCap);
        assert(MockStr::allocs - allocsBefore == 1);     // only the re-reserve
        assert(buf.length() == 0 && buf.cap == kKeep);   // big block not pinned
    }

    // 4. A reply exactly at the reserve keeps the block.
    {
        MockStr buf;
        wb_reply_buf::reset(buf, kKeep);
        buf.append(std::string(kKeep, 'z'));
        MockStr r = wb_reply_buf::take(buf, kKeep);
        assert(r.length() == kKeep && buf.cap == kKeep);
    }

    // 5. The copy fails (tight heap): the reply is moved out, not lost, and
    //    the block is re-reserved for the next command.
    {
        MockStr buf;
        wb_reply_buf::reset(buf, kKeep);
        const std::string json = "{\"r\":{\"cur\":16,\"st\":194}}";
        buf.append(json);
        MockStr::failNext = true;
        MockStr reply = wb_reply_buf::take(buf, kKeep);
        assert(!MockStr::failNext);              // the copy was attempted
        assert(reply.s == json);                 // reply kept
        assert(reply.cap == kKeep);              // it took the parser's block
        assert(buf.length() == 0 && buf.cap == kKeep);
    }

    // 6. An empty buffer hands out an empty reply and keeps the block.
    {
        MockStr buf;
        wb_reply_buf::reset(buf, kKeep);
        MockStr r = wb_reply_buf::take(buf, kKeep);
        assert(r.length() == 0 && buf.cap == kKeep);
    }

    std::printf("test_reply_buf: all passed\n");
    return 0;
}
