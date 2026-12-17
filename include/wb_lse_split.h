#pragma once
// Live solar / grid split of the car's charging power (discussion #10).
//
// r_lse active_feature.surplus_power is the solar AVAILABLE to the charger:
// what the meter sees going out to the grid plus what the car already draws
// (verified on a Pulsar Plus + meter: car 7.0 kW -> surplus ~8.9 kW, car idle
// -> surplus capped at the export limit). So the car takes solar up to the
// surplus and the grid supplies the rest. Pure math, no Arduino deps, so the
// host test can include it.

namespace wb_lse_split {

struct Split {
    double solarKw;
    double gridKw;
};

// chargingKw = r_lse charging_power, surplusKw = active_feature.surplus_power
// (pass 0 when the charger has no meter / no surplus field: all grid).
inline Split split(double chargingKw, double surplusKw) {
    if (!(chargingKw > 0)) chargingKw = 0;   // also catches NaN
    if (!(surplusKw > 0)) surplusKw = 0;
    if (surplusKw >= chargingKw) return {chargingKw, 0.0};
    return {surplusKw, chargingKw - surplusKw};
}

}  // namespace wb_lse_split
