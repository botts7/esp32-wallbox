// Host unit test for wb_car_state.h (plug state before the first poll, #89).
// Build and run:  g++ -std=c++17 -I include test/host/test_car_state.cpp -o t && ./t
#include <cassert>
#include <cstdio>
#include <cstring>
#include "wb_car_state.h"

using namespace wb_car_state;

int main() {
    // No status yet (boot / reconnect): unknown, whatever the code mapping said.
    assert(fromStatus(-1, false) == Plug::Unknown);
    assert(fromStatus(-1, true) == Plug::Unknown);
    assert(!known(fromStatus(-1, false)));
    assert(strcmp(json(fromStatus(-1, false)), "null") == 0);

    // A real status: plugged or unplugged as decided.
    assert(fromStatus(0, false) == Plug::Unplugged);   // st 0 = ready, no car
    assert(fromStatus(194, false) == Plug::Unplugged);
    assert(fromStatus(1, true) == Plug::Plugged);
    assert(fromStatus(4, true) == Plug::Plugged);
    assert(known(fromStatus(0, false)));
    assert(strcmp(json(Plug::Plugged), "true") == 0);
    assert(strcmp(json(Plug::Unplugged), "false") == 0);

    std::puts("test_car_state: all passed");
    return 0;
}
