// Host unit test for wb_reply_lag.h (charger reply lag, #109).
// Build and run:  g++ -std=c++17 -I include test/host/test_reply_lag.cpp -o t && ./t
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include "wb_reply_lag.h"

using namespace wb_reply_lag;

int main() {
    // Read methods may reuse a late reply; writes never.
    assert(isReadMethod("r_dat"));
    assert(isReadMethod("r_sta"));
    assert(isReadMethod("g_tzn"));
    assert(isReadMethod("gnsta"));
    assert(isReadMethod("fw_v_"));
    assert(isReadMethod("read_pin"));
    assert(!isReadMethod("w_cha"));
    assert(!isReadMethod("w_mxI"));
    assert(!isReadMethod("Wtime"));
    assert(!isReadMethod("rbt"));
    assert(!isReadMethod(""));
    assert(!isReadMethod(nullptr));

    // The #109 log: three behind, steady. Lagging after 3 in a row.
    LagTracker t;
    t.onStale(13, 10);
    assert(!t.active());
    t.onStale(14, 11);
    assert(!t.active());
    t.onStale(15, 12);
    assert(t.active() && t.offset() == 3 && t.episodes() == 1);
    t.onStale(16, 13);
    assert(t.active() && t.episodes() == 1);

    // An exact reply ends it.
    t.onMatch();
    assert(!t.active() && t.offset() == 0);

    // A previous session's leftovers (5303 vs 1) never count, nor reset to lag.
    LagTracker u;
    u.onStale(1, 5303);
    u.onStale(2, 5304);
    u.onStale(3, 5305);
    assert(!u.active());
    // then the steady 3-behind run from the same log
    u.onStale(4, 1);
    u.onStale(5, 2);
    assert(!u.active());
    u.onStale(6, 3);
    assert(u.active() && u.offset() == 3);
    assert(u.staleTotal() == 6);

    // A changing offset (a one-off late reply) doesn't count as lag.
    LagTracker v;
    v.onStale(10, 9);
    v.onStale(12, 10);
    v.onStale(13, 12);
    assert(!v.active());

    // SentRing: methods by id, oldest entries roll off.
    SentRing r;
    r.add(10, "gnsta");
    r.add(11, "Wtime");
    r.add(12, "r_lse");
    r.add(13, "r_dat");
    assert(strcmp(r.methodFor(13), "r_dat") == 0);
    assert(strcmp(r.methodFor(11), "Wtime") == 0);
    assert(r.methodFor(99) == nullptr);
    for (int i = 100; i < 100 + SentRing::N; i++) r.add(i, "r_sta");
    assert(r.methodFor(10) == nullptr);
    assert(strcmp(r.methodFor(100), "r_sta") == 0);
    r.clear();
    assert(r.methodFor(100) == nullptr);

    // Leaving lag mode: the offset moving, silent waits, a reply between requests.
    LagTracker w;
    for (int i = 0; i < 3; i++) w.onStale(10 + i, 7 + i);
    assert(w.active());
    w.onStale(13, 12);                         // now 1 behind: a slow charger, not stuck
    assert(!w.active());
    for (int i = 0; i < 3; i++) w.onStale(20 + i, 17 + i);
    assert(w.active());
    w.onSilent();
    assert(w.active());
    w.onSilent();                              // kSilentExit waits with no reply at all
    assert(!w.active());
    for (int i = 0; i < 3; i++) w.onStale(30 + i, 27 + i);
    assert(w.active());
    w.onBetween();
    assert(!w.active());
    w.onSilent();                              // no effect outside lag mode
    assert(!w.active());

    // Parameter hash: same read only.
    assert(parHash("3") != parHash("4"));
    assert(parHash("null") == parHash("null"));
    assert(parHash(nullptr) == parHash(""));

    // SentRing keeps the parameter hash.
    SentRing pr;
    pr.add(7, "r_sch", parHash("3"));
    uint32_t got = 0;
    assert(strcmp(pr.methodFor(7, &got), "r_sch") == 0 && got == parHash("3"));

    // LateStore.
    using S = std::string;
    const uint32_t P = parHash("null");
    LateStore<S> st;
    S out;
    st.keep("r_dat", P, 10, S("ten"), 1000);
    assert(st.take("r_dat", P, out, 2000) && out == "ten");
    assert(!st.take("r_dat", P, out, 2000));                    // handed out once
    // Another slot's reply is not this slot's.
    st.keep("r_sch", parHash("3"), 11, S("slot3"), 1000);
    assert(!st.take("r_sch", parHash("4"), out, 1000));
    assert(st.take("r_sch", parHash("3"), out, 1000) && out == "slot3");
    // Newer wins; an older late reply after a newer one is ignored.
    st.keep("r_sta", P, 20, S("20"), 1000);
    st.keep("r_sta", P, 18, S("18"), 1000);
    assert(st.take("r_sta", P, out, 1000) && out == "20");
    // After a fresh exact reply (id 25), an older late one (23) is never kept.
    st.fresh("r_sta", P, 25);
    st.keep("r_sta", P, 23, S("23"), 1000);
    assert(!st.take("r_sta", P, out, 1000));
    st.keep("r_sta", P, 26, S("26"), 1000);
    assert(st.take("r_sta", P, out, 1000) && out == "26");
    // A write makes earlier read replies stale, kept or not.
    st.keep("r_lck", P, 30, S("before"), 1000);
    st.wrote(31);
    assert(!st.take("r_lck", P, out, 1000));
    st.keep("r_lck", P, 30, S("before"), 1000);
    assert(!st.take("r_lck", P, out, 1000));
    st.keep("r_lck", P, 32, S("after"), 1000);
    assert(st.take("r_lck", P, out, 1000) && out == "after");
    // Expired replies are not handed out, and are freed.
    st.keep("r_lse", P, 40, S("old"), 1000);
    assert(st.kept() == 1);
    st.expire(1000 + kMaxLateAgeMs + 1);
    assert(st.kept() == 0);
    st.keep("r_lse", P, 41, S("x"), 1000);
    assert(!st.take("r_lse", P, out, 1000 + kMaxLateAgeMs + 1));
    // More reads than slots: no crash, newest kept.
    LateStore<S, 2> small;
    small.keep("r_a", P, 1, S("a"), 1);
    small.keep("r_b", P, 2, S("b"), 1);
    small.keep("r_c", P, 3, S("c"), 1);
    assert(small.take("r_c", P, out, 1) && out == "c");
    // clear() forgets everything, including the last write.
    st.clear();
    st.keep("r_dat", P, 1, S("one"), 5);
    assert(st.take("r_dat", P, out, 5) && out == "one");

    printf("test_reply_lag: all passed\n");
    return 0;
}
