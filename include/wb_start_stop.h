#pragma once

// Quick "nothing to do" check for start / stop commands, on the last polled
// status, before anything is queued (#23, #112).
//
// It only drops commands that clearly change nothing. Anything it lets through
// is still checked against a FRESH status right before it is sent
// (wb_stop_guard.h), so when in doubt this should say "not redundant".
//
// Status 2 is an open session where the car isn't drawing (often because it is
// full). It isn't charging, but it isn't stopped either: a stop pauses it
// (st 4, measured on a Pulsar MAX). Dropping that stop left evcc asking for it
// forever (#112). On the original (Zentri) Pulsar st 2 means "connected, idle",
// which is already stopped.
//
// Pure, Arduino-free, so it's host-tested (test/host/test_start_stop.cpp).

namespace wb_start_stop {

constexpr int kStWaitingForCar = 2;

// `st` is the last polled status code (-1 when there is none yet), `charging`
// is WallboxBLE::isCharging().
constexpr bool redundant(bool wantStart, bool charging, int st, bool legacyPulsar) {
    return wantStart ? charging
                     : (!charging && (legacyPulsar || st != kStWaitingForCar));
}

}  // namespace wb_start_stop
