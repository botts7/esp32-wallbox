// Host unit test for wb_lse_split (discussion #10: live solar/grid split).
// Compile: g++ -std=c++11 -Iinclude test/host/test_lse_split.cpp -o test_lse_split
#include "wb_lse_split.h"
#include <cassert>
#include <cmath>
#include <cstdio>

static bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

int main() {
    using wb_lse_split::split;

    // Plenty of solar: the car runs fully on solar.
    { auto s = split(7.0, 8.9); assert(near(s.solarKw, 7.0) && near(s.gridKw, 0.0)); }
    // Surplus equal to the draw: all solar, no grid.
    { auto s = split(2.4, 2.4); assert(near(s.solarKw, 2.4) && near(s.gridKw, 0.0)); }
    // Not enough solar: solar up to the surplus, grid makes up the rest.
    { auto s = split(7.0, 2.5); assert(near(s.solarKw, 2.5) && near(s.gridKw, 4.5)); }
    // No surplus (night, or no meter): all grid.
    { auto s = split(3.6, 0.0); assert(near(s.solarKw, 0.0) && near(s.gridKw, 3.6)); }
    // Not charging: nothing flows to the car whatever the surplus.
    { auto s = split(0.0, 4.9); assert(near(s.solarKw, 0.0) && near(s.gridKw, 0.0)); }
    // Junk inputs clamp to zero instead of going negative.
    { auto s = split(-1.0, -2.0); assert(near(s.solarKw, 0.0) && near(s.gridKw, 0.0)); }
    { auto s = split(NAN, 3.0); assert(near(s.solarKw, 0.0) && near(s.gridKw, 0.0)); }
    { auto s = split(3.0, NAN); assert(near(s.solarKw, 0.0) && near(s.gridKw, 3.0)); }

    std::puts("test_lse_split: all passed");
    return 0;
}
