#pragma once
// Charger reply lag (#109).
//
// Some chargers get stuck sending every BAPI reply K requests late: the reply
// to request N only comes out when request N+K goes in. The stuck replies
// live on the charger side (they survive a gateway power cycle and only a
// charger power cycle clears them), so the gateway can't flush them. Before
// this, every reply looked stale, each request waited its full timeout, the
// request queue filled and all telemetry stopped.
//
// What the gateway does instead:
//  - LagTracker spots a steady offset (several stale replies in a row, all K
//    behind) and says when the link is lagging.
//  - SentRing remembers which method each recent request id was for, so a
//    late reply can be matched to its request.
//  - A late reply to a READ (r_*, g_*, ...) is kept and handed to the next
//    call of the same method AND parameter, so readings arrive a poll late
//    instead of not at all. A late reply to a write is never reused: the
//    charger still ran the write, the caller just doesn't get a reply. A kept
//    reply older than the last write, or than a fresh reply already used for
//    that read, is never handed out.
//  - A charger that is merely SLOW (in step, but answering after the wait
//    ran out) is told apart: its reply turns up between requests, while a
//    stuck charger's only comes out when the next request goes in.
//
// Pure C++ (no Arduino types) so it can be unit-tested on the host.
#include <stdint.h>
#include <string.h>
#include <utility>

namespace wb_reply_lag {

// Stale replies in a row, all at the same offset, before the link counts as
// lagging.
constexpr uint8_t kLagStreak = 3;
// Offsets above this are a previous session's leftovers, not a steady lag.
constexpr int kMaxOffset = 16;
// In lag mode, how long to wait for an exact reply before using a late one.
constexpr uint32_t kLagWaitMs = 800;
// A kept late reply older than this is not handed out.
constexpr uint32_t kMaxLateAgeMs = 60000;
// Lag-mode waits in a row with no reply at all before lag mode is dropped.
constexpr uint8_t kSilentExit = 2;

// FNV-1a of a request parameter, so a late reply is only reused for the same
// read ("r_sch" slot 3 is not slot 4).
inline uint32_t parHash(const char* par) {
    uint32_t h = 2166136261u;
    for (const char* p = par ? par : ""; *p; ++p) { h ^= (uint8_t)*p; h *= 16777619u; }
    return h;
}

// Read-only methods whose late reply can stand in for a fresh one: the reply
// is the same kind of data, just a few seconds older. Anything not listed
// counts as a write (makes earlier kept replies stale), the safe side.
inline bool isReadMethod(const char* met) {
    if (!met || !met[0]) return false;
    if ((met[0] == 'r' || met[0] == 'g') && met[1] == '_') return true;   // r_dat, g_tzn, ...
    if (strncmp(met, "get_", 4) == 0) return true;                       // get_grid_conf, ...
    static const char* const kReads[] = {
        "gnsta", "fw_v_", "read_pin", "ping",
        "gulck", "gwsta", "gwnet", "gmsta", "gmcon", "gpmod",
        "read_gc_params", "gcert_ocpp", "supdp",
    };
    for (const char* r : kReads)
        if (strcmp(met, r) == 0) return true;
    return false;
}

class LagTracker {
public:
    // A reply arrived for request `want` but carried id `got`.
    void onStale(int want, int got) {
        _stale++;
        const int off = want - got;
        if (off <= 0 || off > kMaxOffset) {      // leftovers or garbage
            _streak = 0;
            return;
        }
        if (_active && off != _offset) {          // the offset moved: start over
            _active = false;
            _streak = 1;
            _offset = off;
            return;
        }
        _streak = (off == _offset) ? (uint8_t)(_streak < 255 ? _streak + 1 : 255) : 1;
        _offset = off;
        _silent = 0;
        if (_streak >= kLagStreak && !_active) {
            _active = true;
            _episodes++;
        }
    }
    // A reply arrived with the exact id: the link is in step again.
    void onMatch() {
        _streak = 0;
        _offset = 0;
        _active = false;
        _silent = 0;
    }
    // A lag-mode wait that got no reply at all: a stuck charger always pushes
    // one out per request, so a few silent waits mean it isn't stuck.
    void onSilent() {
        if (!_active) return;
        if (++_silent >= kSilentExit) onMatch();
    }
    // A reply (id `got`) turned up between requests, after the wait for
    // request `prev` gave up and before the next write. If it is prev's own
    // reply the charger is slow but in step. If it is further behind, it is a
    // stuck charger's late reply that just took a while to come out: still lag.
    void onBetween(int prev, int got) {
        if (got == prev) onMatch();
        else onStale(prev, got);
    }
    void reset() { onMatch(); }
    bool active() const { return _active; }
    int offset() const { return _active ? _offset : 0; }
    uint32_t staleTotal() const { return _stale; }
    uint32_t episodes() const { return _episodes; }

private:
    int _offset = 0;
    uint8_t _streak = 0;
    uint8_t _silent = 0;
    bool _active = false;
    uint32_t _stale = 0;
    uint32_t _episodes = 0;
};

// The last N request ids and their methods.
class SentRing {
public:
    static constexpr int N = 24;
    void add(int id, const char* met, uint32_t ph = 0) {
        Slot& s = _s[_next];
        s.id = id;
        s.ph = ph;
        strncpy(s.met, met ? met : "", sizeof(s.met) - 1);
        s.met[sizeof(s.met) - 1] = '\0';
        _next = (_next + 1) % N;
        if (_count < N) _count++;
    }
    // The method sent with `id`, or nullptr when it's not a recent request.
    const char* methodFor(int id, uint32_t* ph = nullptr) const {
        for (int i = 0; i < _count; i++)
            if (_s[i].id == id && _s[i].met[0]) {
                if (ph) *ph = _s[i].ph;
                return _s[i].met;
            }
        return nullptr;
    }
    void clear() { _count = 0; _next = 0; }

private:
    struct Slot { int id = 0; uint32_t ph = 0; char met[12] = {0}; };
    Slot _s[N];
    int _next = 0;
    int _count = 0;
};

// Late replies kept for reuse, one per read (method + parameter). Str is
// Arduino String on the device, std::string in the host test. `now` is millis.
template <typename Str, int N = 6>
class LateStore {
public:
    // Keep `json` (request `id`) as the late reply for met/ph, unless a newer
    // reply for that read was already kept or used, or it predates the last
    // write. Frees expired replies first.
    void keep(const char* met, uint32_t ph, int id, Str&& json, uint32_t now) {
        if (!met || !met[0] || id < 0) return;
        if (id < _lastWriteId) return;
        expire(now);
        int slot = find(met, ph);
        if (slot >= 0) {
            if (id <= _s[slot].floorId) return;                 // older than what we have/used
        } else {
            // No slot: this read's floor may have been evicted. Don't let a
            // reply older than any evicted floor back in.
            if (id <= _evictedFloor) return;
            slot = pickFree();
            set(slot, met, ph);
        }
        Slot& s = _s[slot];
        s.id = id;
        s.floorId = id;
        s.json = std::move(json);
        s.at = now ? now : 1;
        s.full = true;
    }
    // Hand out the kept reply for met/ph (and forget it), if fresh, not older
    // than the last write, and from request `minId` or later.
    bool take(const char* met, uint32_t ph, Str& out, uint32_t now, int minId = 0) {
        const int i = find(met, ph);
        if (i < 0 || !_s[i].full) return false;
        Slot& s = _s[i];
        const bool ok = (now - s.at) <= kMaxLateAgeMs && s.id >= _lastWriteId && s.id >= minId;
        if (ok) out = std::move(s.json);
        s.json = Str();
        s.full = false;
        return ok;
    }
    // An exact reply (request `id`) was used for met/ph: anything older is stale.
    void fresh(const char* met, uint32_t ph, int id) {
        int i = find(met, ph);
        if (i < 0) {
            if (id <= _evictedFloor) return;                    // already covered
            i = pickFree(); set(i, met, ph);
        }
        _s[i].json = Str();
        _s[i].full = false;
        if (id > _s[i].floorId) _s[i].floorId = id;
    }
    // A write went out as request `id`: replies to earlier reads are now stale.
    void wrote(int id) { if (id > _lastWriteId) _lastWriteId = id; }
    void expire(uint32_t now) {
        for (int i = 0; i < N; i++)
            if (_s[i].full && (now - _s[i].at) > kMaxLateAgeMs) { _s[i].json = Str(); _s[i].full = false; }
    }
    void clear() {
        for (int i = 0; i < N; i++) { _s[i] = Slot(); }
        _lastWriteId = 0;
        _evictedFloor = 0;
    }
    int kept() const { int n = 0; for (int i = 0; i < N; i++) n += _s[i].full; return n; }

private:
    struct Slot {
        char met[12] = {0};
        uint32_t ph = 0;
        int id = 0, floorId = 0;
        Str json;
        uint32_t at = 0;
        bool full = false;
        bool used = false;
    };
    Slot _s[N];
    int _lastWriteId = 0;
    int _evictedFloor = 0;   // highest floorId of a slot given to another read
    uint8_t _rr = 0;
    int find(const char* met, uint32_t ph) const {
        for (int i = 0; i < N; i++)
            if (_s[i].used && _s[i].ph == ph && strcmp(_s[i].met, met) == 0) return i;
        return -1;
    }
    int pickFree() {
        for (int i = 0; i < N; i++) if (!_s[i].used) return i;
        for (int i = 0; i < N; i++) if (!_s[i].full) return i;
        _rr = (uint8_t)((_rr + 1) % N);
        return _rr;
    }
    void set(int i, const char* met, uint32_t ph) {
        if (_s[i].used && _s[i].floorId > _evictedFloor) _evictedFloor = _s[i].floorId;
        _s[i] = Slot();
        strncpy(_s[i].met, met, sizeof(_s[i].met) - 1);
        _s[i].ph = ph;
        _s[i].used = true;
    }
};

}  // namespace wb_reply_lag
