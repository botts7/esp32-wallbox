// Host unit test for wb_start_stop.h (redundant start / stop check, #23, #112).
// Build and run:  g++ -std=c++17 -I include test/host/test_start_stop.cpp -o t && ./t
#include <cassert>
#include <cstdio>
#include "wb_start_stop.h"

using wb_start_stop::redundant;

int main() {
    // Stop while the car is full / not drawing (st 2): must go through (#112).
    assert(!redundant(false, false, 2, false));
    // Stop while charging: goes through.
    assert(!redundant(false, true, 1, false));
    // A stop while paused would resume a MAX, so it stays dropped.
    assert(redundant(false, false, 4, false));
    // No car, queued by schedule / Eco-Smart, no status yet: nothing to stop.
    assert(redundant(false, false, 0, false));
    assert(redundant(false, false, 18, false));
    assert(redundant(false, false, -1, false));

    // Original Pulsar: st 2 is idle, already stopped.
    assert(redundant(false, false, 2, true));
    assert(!redundant(false, true, 1, true));

    // Starts are unchanged: dropped only while charging.
    assert(redundant(true, true, 1, false));
    assert(!redundant(true, false, 2, false));
    assert(!redundant(true, false, 4, false));
    assert(!redundant(true, false, 2, true));

    std::puts("test_start_stop: all passed");
    return 0;
}
