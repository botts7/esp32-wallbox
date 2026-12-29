# Changelog

All notable changes to this project.

Format based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Changed
- **The dashboard's Energy Flow card says "Spare solar" when the car isn't
  charging.** The number is the solar left over after the house, which is all
  the charger's meter can see, so it can be 0 while the panels are generating.
  While charging it still says "Solar", the solar going into the car.

### Fixed (opening /config on a classic ESP32, #102)
- **The Config page needs about 14 KB less memory.** It was built as one 25 KB
  page in RAM, which on a classic ESP32 is nearly all that is free, so WiFi ran
  out of buffers and the gateway dropped off the network. The fixed part of the
  page is now sent compressed from flash and only your saved settings are built
  in RAM. Save stays disabled until the settings have loaded.
- **The setup wizard is sent the same way.** It was a 27 KB page that needed a
  30 KB free block, so a classic ESP32 could sit on "Gateway busy" instead of
  opening it. It also no longer changes a "Custom" charger model to Pulsar MAX
  when you save.
- **The "Gateway busy" page now reloads by itself.** Its script never ran, so it
  sat there until you refreshed. It also waits until there is room for the whole
  page, so it can't reload in a loop.
- The shared script and stylesheet are sent straight from flash instead of being
  copied into RAM first.

### Fixed (stop ignored when the car is full, #112)
- **A stop now works when the car is plugged in but not drawing** (status 2,
  "Waiting for car demand", usually because it is full). The gateway treated
  "not charging" as "already stopped" and dropped the command, so the charger
  never paused and evcc kept repeating "charger out of sync". The stop now goes
  through and the charger pauses. A stop to an already paused charger is still
  skipped, because on a MAX it would resume charging.
- The log no longer fills with "response map evicting" lines after MQTT
  commands. They were harmless: stored replies that nothing reads.

### Fixed (charger replies running late, #109)
- **Readings keep flowing when the charger's replies run late.** Some chargers
  get stuck sending every reply a few requests late (the reply to one request
  only comes out when a later one goes in). The stuck replies live in the
  charger, survive a gateway restart, and only a charger power cycle clears
  them. Before, every reply looked stale, each request waited its full
  timeout, the request queue filled and all telemetry stopped.
- The gateway now spots a steady lag (3 stale replies in a row, all the same
  number behind), stops waiting out the full timeout, and hands each late
  reply to a read (`r_dat`, `r_sta`, `r_lse`, ...) to the next request for
  the same thing, so readings arrive one poll late instead of not at all.
  Late replies to writes are never reused: the charger still carries out the
  write, but the caller gets no reply.
- Starts and stops never decide on a late reply. Before a `w_cha` the
  gateway reads the charger's state as it is now: while lagging it keeps
  reading until the reply to its own read comes out (a few requests, a
  second or two). A reply from before a pause in the app could otherwise
  make a paused MAX look charging, and the stop would turn it back on. The
  check that a charge really stopped (not a one-off blip) works the same way.
- The log says when the lag starts and ends, with a summary once a minute
  instead of a line per request. `/api/status` reports `ble_reply_lag` (0 = in
  step) and `/api/diag/runtime` adds `ble_stale_replies`, `ble_late_used` and
  `ble_lag_episodes`.

### Security
- **The setup and config pages no longer include your saved passwords.**
  `/config` and `/setup` open without a login (they are where you set one up),
  and they used to fill the WiFi, MQTT and admin password fields, and the
  charger's Bluetooth passcode, with the saved values, so anyone who could reach
  the gateway could read them from the page source. The fields now stay empty
  and say "Saved. Leave blank to keep it"; leaving one blank keeps the saved
  value. The MQTT password, admin password and Bluetooth passcode have a
  "Remove the saved..." box to clear them. A blank WiFi password with a
  different network name is still saved as blank (open networks). If you
  haven't set an admin password, setting one is recommended.

### Fixed (classic ESP32 hangs when opening /config or /ota, #102)
- **/config and /ota are sent in parts** (page head, body and foot), so they no
  longer need one ~24 KB block of memory. The /config page had grown past its
  24 KB buffer; on a classic ESP32-WROOM a failed allocation mid-send stalled
  the response forever, pinned the memory, starved WiFi (no ping, no MQTT) and
  left the gateway hung until power-cycled, with no watchdog reset.
- **A stalled web response is now dropped** after 15 seconds without progress,
  freeing its memory.
- **The "Gateway busy" page waits for the memory the page actually needs**
  instead of a fixed 40 KB, which a classic ESP32 rarely has, so it reloads on
  its own again.
- **Low-memory recovery:** if free memory stays under 10 KB for 30 seconds, the
  gateway reboots instead of staying unreachable.
- **Fragmented memory is caught too.** A classic ESP32 could hang with plenty
  of free memory but no free block over about 2 KB, so a page could not start
  sending, while the free-memory check never tripped. Pages are now checked
  again after they're built: if there isn't room left to start sending one,
  it's freed and "Gateway busy" is shown instead. And if the largest free block
  stays under 4 KB for 30 seconds, the gateway reboots.
- **Recovery when WiFi says connected but nothing gets through.** A classic
  ESP32 could end up with WiFi reporting connected and the gateway otherwise
  running, but no network traffic at all (no ping, MQTT stuck reconnecting)
  until power-cycled; the WiFi watchdog only acted on a reported disconnect.
  The gateway now pings the router every 30 seconds. If neither the router nor
  MQTT has answered for 2 minutes while WiFi says connected, it restarts WiFi;
  if that doesn't bring traffic back within 4 minutes, it reboots. A router
  that never answers ping is not held against the gateway: then only MQTT
  counts, after 5 minutes, and it only restarts WiFi (no reboot), since a long
  broker outage looks the same. `/api/health` shows `net_ping_ok`, `net_ok_age_s`,
  `net_dead_episodes` and `net_dead_restarts`.
- Thanks @joyride1176 for the report and the measurements.

### Fixed (crash on a WiFi reconnect, #107)
- **mDNS is no longer torn down and restarted on every WiFi reconnect.** The
  mDNS component already follows WiFi itself, and restarting it from the
  reconnect path could race its own task and crash the gateway
  (LoadProhibited in `_mdns_remove_scheduled_answer`). On WiFi it now starts
  once and is left running; Ethernet (W5500) still rebinds on every new
  address. Tested with 40 forced WiFi drops on an ESP32-S3: no crash, WiFi
  back in 7 to 12 s each time, and `.local` still answering.

### Fixed (Pulsar MAX start re-pauses the session, #105)
- **A start on a paused MAX now charges first time.** The pause-aware start
  sends `s_cmode` to clear the pause and then `w_cha 1`, but the stop guard
  read `r_dat` before the charger had acted on `s_cmode`, still saw it
  paused, and sent `w_cha 1`, which a MAX treats as a toggle and paused the
  session again. After a pause-clearing `s_cmode` the start now re-reads
  `r_dat` every second, for up to 6 s, until the charger leaves the paused
  state: if it resumed, `w_cha 1` is skipped; if Eco-Smart re-queued it,
  `w_cha 1` still goes out so a forced start holds. Tested on a Pulsar MAX
  with MQTT `cmd/charging` stop then start.

### Added (heartbeat failsafe)
- **Optional failsafe that lowers the charger to a safe current when the
  controller goes silent.** For setups where Home Assistant (or another
  controller) does the household load balancing: if it stops (restart, crash,
  broker down, the gateway losing WiFi), the last setpoint would otherwise stay
  on the charger indefinitely and can trip the main breaker. Off by default;
  turn it on in `/config` → Heartbeat Failsafe.
- **Heartbeat** over MQTT (`<base>/cmd/heartbeat`, any payload) or HTTP
  (`POST /api/heartbeat`, authenticated like `/api/command`). No heartbeat for
  the timeout (default 180 s, 60-3600, also counted from boot) trips the
  failsafe; the next heartbeat clears it, at once for the clamp (a current set
  right after a heartbeat isn't held back). Publish the MQTT heartbeat
  non-retained: a retained one replays on every reconnect.
- **While tripped** the gateway sends the failsafe current (default 8 A, 6-32)
  over BLE, re-sends it every 30 s while the charger reports more (so a missed
  write, a BLE reconnect or a change from the Wallbox app is undone; a charger
  that doesn't report its current, such as the Copper SB, gets it once per
  trip), and lowers every current write that goes through the gateway: web UI,
  `/api/command` (`current` and raw `bapi`), MQTT `cmd/current` and the raw
  `/bapi` topic, plus the max current of schedule writes (`s_sch`/`w_sch`,
  including MQTT `cmd/schedule`; the charger stores the capped value), all
  through one shared clamp in the BLE send path. It only
  ever lowers the current and never starts, stops, pauses or resumes charging.
  Works without WiFi/MQTT: it reads the charger's current from the BLE cache.
- **Trip on HA offline** (separate option, off by default): also trip on
  `<ha prefix>/status` = `offline`, which happens on every clean HA restart.
- **State** in `/api/status` (`failsafe` object), in the `/api/heartbeat` reply
  and on the retained `<base>/failsafe` topic, with three HA discovery entities
  (Failsafe Active, Failsafe Reason, Failsafe Heartbeat Age) while enabled.
  Heartbeat Age stays unavailable until the first heartbeat. A gateway that
  never enabled the failsafe publishes no discovery for it; turning it off
  removes the three entities once.
- The state machine and the clamp are plain C++ with a host unit test
  (`test/host/test_failsafe.cpp`).

### Added (live solar / grid split of the car's charging power, discussion #10)
- **Solar Charging Power and Grid Charging Power** sensors (MQTT), and
  `solar_power` / `grid_power` (kW) in the `r_lse` feed. On a charger with a
  meter, `surplus_power` is the solar available to the charger, so solar into
  the car is the smaller of the charging power and the surplus, and grid is
  the rest. Without a meter it all counts as grid. Verified on a Pulsar Plus
  with a meter.
- **The Wallbox account id (`user_id`) is no longer published** in the `r_lse`
  feed (MQTT, live feed or `/api/command` replies). The command passthrough
  used to publish the raw reply, so `response/r_lse` also flickered between
  values with and without the split.
- **Dashboard Energy Flow** shows solar and grid into the car while charging,
  and "Unplugged" when no car is connected.

### Fixed (heap fragmentation from the BLE response parser on classic ESP32)
- **The response parser reuses one 4 KB buffer** instead of reserving a fresh
  4 KB block for every BAPI command and handing it out with each reply. On a
  classic ESP32-WROOM the per-command `malloc(4112)` fragmented internal heap
  until the largest free block stayed just under 4 KB: thousands of failed
  allocations a day, then the buffer grew byte by byte on the BLE task.
  Replies are now right-sized copies (a few hundred bytes). A reply bigger
  than 4 KB (`r_log`), or one whose copy can't be allocated (Arduino `String`
  returns an empty string on a failed copy), is moved out with its buffer
  instead, so it is never lost and never needs a second block; a buffer that
  grew past 4 KB without a reply (a desync) is released. The policy is in
  `include/wb_reply_buf.h` with a host test (`test/host/test_reply_buf.cpp`).

### Fixed (gateway stays offline after a WiFi drop until power-cycled, #95)
- **The WiFi watchdog now runs while the gateway is disconnected.** The main
  loop returned early when WiFi was down, before reaching the watchdog, so the
  reconnect, the 3 minute WiFi stack restart and the 10 minute reboot never
  ran after a drop at runtime. Recovery was left to the ESP32 driver, which
  can get stuck after a mesh blip (reported on a TP-Link Deco by @route66por).
- **Outage time is measured from the disconnect**, not from the last time the
  gateway got an IP, and clamped so a disconnect stamped just after the
  watchdog read the clock can no longer trigger an instant reboot.
- Tested on device: a 5 minute outage recovered on its own with no reboot; a
  12 minute outage rebooted at 10 minutes and came straight back.

## [3.2.24] - 2026-11-29

### Fixed (car connected reads off after a gateway reboot, #89)
- **`car_connected` is unknown until the first status poll**, instead of off.
  Straight after a boot or BLE reconnect there is no `r_dat` yet, so the
  gateway reported the car as unplugged for about 20 s, which could trip
  automations that trigger on unplugging. Now `/api/status` reports
  `car_connected: null` until the charger answers, MQTT keeps its retained
  value instead of publishing OFF, and the plug-in reminder (and the
  dashboard's plug banner) waits for a real "unplugged" reading. Reported by
  @Selveste1.

### Fixed (BLE / WiFi scan JSON escaping and MAC input, #88)
- **`/api/ble-scan` and `/api/wifi-scan` always return valid JSON.** Nearby BLE
  devices or WiFi networks advertising control characters (such as `0x10`),
  quotes, backslashes, or invalid UTF-8 bytes are now sanitized through
  `wb_jsonEsc` instead of breaking `JSON.parse()` for the whole scan list.
- **Manual BLE address editing on `/config` and `/setup`:** switched the BLE
  Address field from `oninput` to `onchange` auto-formatting so typing,
  pasting, or backspacing over an existing MAC address is no longer blocked or
  fighting the cursor.

### Fixed (BLE stream resync and stop guard, #89)
- **A late BLE reply can no longer shift commands off by one or poison status.**
  `_sendCommandDirect` now checks the reply's JSON `id` against the request `id`
  when present, discarding stale replies from earlier timed-out commands. As a
  second guard, `_pollStatus` and `_pollRealtime` refuse to overwrite cached
  state with frames missing `r.st` / `charger_status` / `lock_status` (and
  reconnect BLE after 3 invalid `r_dat` polls in a row), and `wb_stop_guard`
  treats a non-status `r_dat` frame as unreadable rather than "not charging".

### Added / Changed (reboot clarity, #89)
- **MQTT "Reboot Gateway" button** (`reboot_gateway`, works even while BLE is
  down) added alongside **Reboot Charger**.
- Web dashboard's charger reboot button relabelled from "Reboot" to
  **Reboot Charger** so it isn't confused with Config's gateway reboot.

### Fixed (charger clock sync)
- **The hourly charger clock sync (Wtime) backs off when the charger never
  answers it.** Some chargers don't reply (a Copper SB on a Zentri radio,
  #89, and a Pulsar MAX on 6.11.x), so each try held the Bluetooth link for a
  4 s timeout every hour and on every reconnect. After 3 unanswered tries in
  a row it syncs once a day and no longer forces a try on reconnect; any
  reply (an empty `{"r":null}` counts) restores the hourly sync.

### Docs
- Copper SB (Zentri radio, fw 6.7.38) moved to working in README and
  COMPATIBILITY.md (#89), with reads, start/stop/resume, and current control
  confirmed (and a note that active OCPP overrides BLE `w_cha` start/stop).

### Fixed (Sessions page, #79 follow-ups)
- **The daily list shows more than the newest 10 days.** A "Show more days"
  button adds more, and "Load older sessions" now shows the days it loaded
  (before, only the heatmap and CSV changed, so it looked as if nothing happened).
- **Unplug time.** Each session shows its charging time and when the car was
  unplugged (`r_log` stop, what the Wallbox portal shows as End). The CSV has
  separate "Charging end" and "Unplugged" columns.
  Charging end is never later than Unplugged (start plus charging time could
  round a minute past it).
- **All time** falls back to the total of the loaded sessions (marked *) when
  the charger has no lifetime meter, as on the original Pulsar.
- **CSV:** a session with no energy or time gets 0, not a blank.
- Sessions cached by the previous page are read again once (to pick up the
  unplug time).

### Fixed (lock)
- **Lock and unlock from HA, MQTT or the web UI work on chargers that ignore
  them (#47).** Every lock and unlock is now checked against `r_lck`:
  - A Pulsar MAX ignores `w_lck 0` (unlock), with auto-lock on or off; what
    unlocks it is auto-lock going from on to off. If an unlock didn't take, the
    gateway switches auto-lock on and straight back to your own setting.
  - Pulsar Plus 6.7.43 ignores `w_lck 1` (lock) while auto-lock is off, and
    turning auto-lock off unlocks it. If a lock didn't take, the gateway turns
    auto-lock on (5 min), locks, and keeps auto-lock on only while it stays
    locked. Unlocking puts your auto-lock setting back. An unlock from the app
    or RFID is noticed in the status poll and your setting is put back too, so
    the charger doesn't re-lock itself. This survives a gateway restart.
  - The original Pulsar is unchanged.

### Fixed (schedules)
- **`Next Scheduled Charge` and `plug_reminder` no longer land a day out near
  local midnight (#81).** A schedule's `start` is stored in UTC but its `days`
  are the charger's local weekday, and the gateway matched them against the
  UTC weekday: a "Wednesday 00:01" schedule in CET (23:01 UTC on Tuesday)
  showed as Thursday, a day early west of UTC. The gateway now maps the
  charger's timezone (`g_tzn`) to a POSIX TZ string from a bundled table (486
  zones and aliases, generated from tzdata by `scripts/gen_tz_table.py`, about
  13 KB of flash) and checks the weekday in local time, DST included. A zone
  missing from the table keeps the old UTC behaviour.
### Fixed (after 3.2.24-rc.1)
- **The Sessions page shows the charger's own history (#79).** `r_log` takes a
  slot, not the session number: session n is in slot `(n - 1) % size`, where
  size comes from `r_ses`. The page asked by session number, which on a Pulsar
  MAX returns the next session's record (and an empty one for the newest), so
  the newest probe failed and the page fell back to the gateway's own charge
  log. On the original Pulsar (a ring of 512 slots) it failed the same way. The
  page now reads by slot, falls back to the session number for a charger that
  takes it, and stops "Load older sessions" at the oldest slot the charger
  keeps. The CSV export covers all of it. Found by @stevenvanrossen-commits.
  Sessions cached by the old page are dropped once.

### Fixed (charge control on a Pulsar MAX, measured 27-28 Oct)
- **Starts and stops can no longer toggle the session.** On a Pulsar MAX a stop
  sent to a paused session restarts it, and a start sent while it's waiting for
  the car pauses it. Every start/stop (HTTP, MQTT, raw BAPI) is now checked
  against a fresh charger status first: a stop only goes to a started session,
  a start never to one that's already started, and a repeat within 15 s (stop)
  or 20 s (start) is dropped. The original Pulsar, whose status codes differ,
  keeps only the time windows.
- **Resume / hand-back ends a waiting session first.** The charger rejects the
  hand-back while waiting for the car, so a guarded stop goes first, with a
  short settle before the hand-back.
- **Start while paused clears the pause first, then starts.** The old order
  handed control to Eco-Smart after the start, which re-queued it at night.

### Fixed (stability)
- **No more crash when a dashboard tab drops its live connection.** The web
  server library (ESPAsyncWebServer 3.6.0) freed the same network connection
  twice when a `/ws` client disconnected, corrupting memory; the gateway then
  panicked, sometimes hours later and somewhere unrelated. Reproduced on demand
  (three crashes in 40 s while opening and dropping `/ws` connections) and
  fixed by moving to ESPAsyncWebServer 3.12.1 and AsyncTCP 3.5.0. The same
  test then ran 40 minutes (over 5,000 connections) with no reboot.
- **`/api/command` waits for its own reply.** With the newer library the BAPI
  wait could wake early and answer `202 pending` instead of the charger's
  reply; it now keeps waiting until the reply is in or the timeout passes.
- **Changing the charging current no longer counts as a manual override.**
  Only start, stop and resume are recorded as `last_command_by` now, so a
  current change from Home Assistant or an automation doesn't make the Charge
  Assistant stand down for 30 minutes.
- **A stalled connection to the MQTT broker no longer freezes the gateway for
  80 to 190 seconds (#74).** Each publish into a stalled socket blocked for
  about 10 s, and one pass sends 8 or more, so the web UI, WebSocket and OTA
  froze with it. The first write that can't get out now closes the
  connection, the rest of the pass fails at once, and MQTT reconnects within
  seconds. The log shows `[MQTT] write stalled ...` each time.
- **The login lockout works.** After 5 wrong passwords the web UI should lock
  for 30 s, but the counter was reset on every request, so it never locked.
  A request with no credentials (a browser's first try, before it asks) no
  longer counts as a failure either. Start, stop and resume over HTTP now log
  who sent them.

### Added
- **W5500 Ethernet gateways can update from Home Assistant.** Releases now attach
  `wallbox-gateway-<tag>-esp32s3-eth.bin` (plus the matching `.elf` for coredump
  symbolisation), so the integration's Update entity finds an asset for
  `board="esp32s3-eth"` instead of reporting "No firmware asset". CI also
  uploads a `firmware-esp32s3-eth` artifact for testers (#65).
  - **One manual update first:** gateways on v3.2.23 or an older Ethernet build
    reject HA and web-UI OTA (their admission check still looks at WiFi, fixed
    in #63). Push this release's `-esp32s3-eth.bin` once over espota
    (`espota.py -i <gateway IP> -a <OTA password> -f wallbox-gateway-<tag>-esp32s3-eth.bin`)
    or flash it over USB; HA OTA works from then on. Do **not** use
    `pio run -e ota`: that env builds the WiFi `esp32s3` image, which never
    starts the W5500 and strands a wired-only gateway.
  - Boards with a non-stock W5500 pin map must build from their own PlatformIO
    env (see `platformio.ini`) so HA never offers them the stock-pin image.
- **Pulsar chargers with the Zentri radio are detected automatically (#74).**
  Some Pulsar Plus units (6.7.x) use the same Zentri TruConnect Bluetooth radio
  as the original Pulsar. They used to fail with "Service UUID not found" until
  the Zentri UUIDs were typed into Custom mode. The gateway now tries every
  known radio when the configured one isn't there, and saves the right one.
- **Heap evidence that survives a crash.** `/api/health` now reports
  `alloc_fail` (failed memory allocations: size, free memory, the request and
  BAPI command in flight) and `heap_low` (the lowest free memory, with the same
  context). After a crash both are kept in that boot's history entry, so the
  cause of a low-memory crash can be read without a serial console (#72).

- **Periodic reads a charger doesn't support are skipped.** After 3 error
  replies in a row a read is skipped (retried every 30 minutes, relearned on
  every reconnect). The original Pulsar rejects 8 of them every cycle, each a
  multi-packet exchange over its small Bluetooth MTU. `/api/status`
  `bapi_unsupported` lists what's skipped.

### Fixed
- **Schedules and current controls follow 40 A and 48 A chargers (#80).** The
  schedule editor capped at 32 A, and the dashboard's slider started at 32 A,
  until the charger's own limit had been read. The gateway now saves the
  charger's ceiling and loads it at boot, reports it as `max_current_ceiling`
  in `/api/status`, and the schedule editor and dashboard use it.
- **WiFi joins the strongest access point for your network name**, not the
  first one it finds. On a mesh network a gateway could sit on a far node
  (-92 dBm with another at -51 dBm a metre away). Applies at boot and whenever
  the gateway restarts its WiFi; connecting takes about 1 to 2 s longer.
- **Original Pulsar: schedules are read from slots 0 to 3 only**, the four it
  has, instead of asking for more and getting an error reply every refresh.
- **Reads the charger doesn't support are answered without Bluetooth.** Reads
  from the dashboard or the HA integration (through `/api/command`) bypassed
  the unsupported-read tracker. A read rejected three times is now answered
  "not supported by this charger" straight away, retried every 30 minutes.
- **Dashboard after a reload:** the lock card showed "--" and the current
  slider allowed 32 A on a 16 A charger until the charger next changed. The
  page now keeps the last realtime record and fetches it once on load.
- **A Pulsar Plus on the Zentri radio was treated as an original Pulsar.**
  Car-connected used the original Pulsar's status codes (likely why a re-plug
  wasn't detected, #74), and the dashboard and HA integration used the original
  Pulsar's status names and schedule handling. These now follow the charger
  itself (an original Pulsar reports no project in `fw_v_`). `/api/status`
  `zentri` now means "original Pulsar"; the new `zentri_radio` reports the
  Bluetooth module.
- **Original Pulsar: lock state stays current (#68).** It was only read once at
  connect, because the charger doesn't support the realtime read that refreshes
  it everywhere else. It's now polled with `r_lck`, so the dashboard, the MQTT
  lock sensor and switch, and the HA integration all follow lock and unlock.
- **A plugged-in car no longer shows as unplugged when an OCPP backend changes
  the schedule (#74).** Status 15 (OCPP Finishing: session over, cable still
  in) now counts as plugged in.
- **The boot log no longer prints the OTA password** (which is the web login
  password when one is set). It now says how the password is formed.
- **Original Pulsar: current controls use the charger's real limit.** It
  reports no `max_available_current`, so everything assumed 32 A (a 16 A
  original Pulsar included). The gateway now reads its limit with `r_fsI` on
  connect, as the Wallbox app does, and reports it in the usual field, so the
  HA slider, the Charge Assistant and the dashboard follow it.
- **Original Pulsar: status 4 shows as "Paused"** (a paused session), not
  "Starting".
- **Original Pulsar: stop and lock (#68).** Stop now sends `w_cha` par 0 (par 2
  was rejected with error 5), and lock/unlock carry the charger's `usid`, which
  it requires. Found with an HCI snoop of the Wallbox app by @stevenvanrossen-commits.
- **`/api/command` refuses BAPI calls with a quick 503 when free memory is
  critically low**, instead of blocking the web server on a Bluetooth wait (#72).
- **Web installer works again.** It loaded its manifest from the GitHub
  release, which browsers block (no CORS header), so every browser install
  failed. It now loads from the installer site itself, refreshed on each
  release (#75).

## [3.2.23] - 2026-09-16

### Fixed
- **MQTT stop had no effect on a Pulsar Plus with a custom model configuration.**
  The MQTT charging handler chose the stop parameter from the *statically
  configured* model (`configMgr.isPlusFamily()`), so a custom model string that
  isn't exactly "plus" made it send `par=2` (MAX hard-stop) to a Plus — which the
  Plus ACKs but ignores, so charging continued. The Web UI / integration path
  already used the charger's *runtime* `chg_project` self-report
  (`isPlusCommandFamily()`) and stopped correctly. The MQTT stop (and the
  resume_schedule defensive stop) now use the same runtime detector, so the stop
  parameter matches the actual charger regardless of the configured model. No
  change for normally-configured chargers. Reported and diagnosed by jncanches.

## [3.2.22] - 2026-09-15

### Fixed
- **"Next Scheduled Charge" no longer logs `Invalid state message ''` every
  60s** when no schedule is programmed. Its MQTT discovery template rendered an
  empty string when `next_scheduled_charge` was null, and a `device_class:
  timestamp` sensor rejects `''`, so HA logged the warning on every gateway-info
  publish (#47). The template now renders `None` (which HA maps to `unknown`)
  when there is no schedule, matching the null-handling idiom already used
  elsewhere. HTTP/integration users were unaffected (that sensor returns Python
  `None` natively).

## [3.2.21] - 2026-09-14

### Fixed
- **Charging switch/status no longer flickers off on a transient charger blip.**
  Plus chargers occasionally return a single "Waiting for Car" / "Paused" status
  mid-charge (a pilot/CP blip or the car's charging negotiation dropping for a
  moment). Because status is polled every 10 s, that one anomalous read flapped
  the charging switch and status sensor off for a full 10 s and back
  (ollitaipale #47: 21/35 drops, every one a clean multiple of the 10 s poll).
  When the status flips Charging → not-charging, the gateway now re-reads once
  immediately: if the confirmation says Charging, the blip was transient and the
  last-good status is kept (no flicker); a failed/empty confirmation also keeps
  last-good (a dropped read is never treated as a stop); a confirmed not-charging
  is real and reported as before. User-issued stops go through the command path
  and are unaffected.

## [3.2.20] - 2026-09-14

### Fixed
- **Starting charging now works when the charger is schedule/Eco-Smart paused.**
  A bare `w_cha` start left the schedule-override flag set, so the charger
  re-paused itself within ~10 s (looked like the charging switch "flapping"
  off). Now, when the charger is paused (`control_mode == 1`), a start also
  clears the override (`s_cmode {mode:0}`), so "turn charging on" actually
  charges — the same start-then-Resume pairing users did by hand. A normal
  (not-paused) start is unchanged.
- **Resume Schedule is now idempotent — re-sending it can't interrupt an active
  charge.** `resume` sent a defensive Stop (par 2 on the MAX) before its
  `s_cmode {mode:0}`; if an automation re-affirmed an already-charging session
  (e.g. every 15 min on a price refresh), that Stop interrupted charging for
  ~10 s. `resume` now no-ops when nothing is actually paused, so redundant
  presses are harmless. Both fixes apply to the HTTP/integration and MQTT
  command paths. Reported and analysed by @ollitaipale-cyber (#47).

## [3.2.19] - 2026-09-12

### Fixed
- **BLE response parser could grow its buffer without bound after a framing
  desync, exhausting internal heap.** `ResponseParser::feed()` appends every
  received byte and only completes (and clears) when the JSON brace depth
  returns to 0. A single stray or dropped byte on a marginal link — a leading
  `}` (drives brace depth negative, so it can never return to 0) or an
  unbalanced `"` (sticks the in-string flag so braces stop counting) —
  permanently desynced the parser, so every subsequent byte accumulated until
  the next command reset. On the Pulsar Plus / Copper / Quasar (BGX13P) path,
  where responses stream as asynchronous notifications, this could run the
  internal heap down until new connections could not be allocated and
  `/api/status` stalled (entities flap unavailable roughly every 15 minutes).
  The parser now caps the buffer at 16 KB (far above the largest real response)
  and resyncs from the next object start, and resets immediately if brace depth
  goes negative. Well-formed single- and multi-packet responses are unaffected.
  Applies to all charger models (one shared parser); the Plus family was the
  most exposed. Diagnosed from a user's Pulsar Plus gateway showing a ~4 KB
  heap-min and 6 s `/api/status` stalls on a 15-minute cadence.

## [3.2.18] - 2026-09-11

### Fixed
- **Many concurrent web-page loads can no longer exhaust internal heap and wedge
  the gateway.** Each dashboard / `/info` / `/sessions` page is a ~13 KB HTML
  shell held in memory until its async send completes. Several open at once (a
  couple of wall panels or browser tabs auto-refreshing, on top of the Home
  Assistant pollers) piled up shell buffers and could collapse the internal-DRAM
  heap, timing out the critical `/api/status` read (entities flap unavailable)
  or, in the extreme, hanging the whole stack. Concurrent big-page responses are
  now hard-capped (at most 3 in flight); excess get an immediate 503 +
  Retry-After, so the small `/api` endpoints always have memory to be served.
  Also re-added the heap-headroom guard to `/`, `/info` and `/sessions` — #103
  removed it on the mistaken assumption they were ~2 KB shells; they are ~13 KB.
  A per-request heap check alone proved too leaky under a burst (many requests
  pass the check before any of their allocations register), hence the hard cap.

## [3.2.17] - 2026-09-09

### Fixed
- **Charge-log history no longer resets when the ring fills up.** The ring is
  persisted as a single NVS string, and `nvs_set_str` values are limited to
  ~4000 bytes, so once the log grew past ~58 intervals the serialised blob
  exceeded the limit, the write failed, and (with the pre-v3.2.16 remove-first
  `store()`) the whole history was wiped, resetting to a handful of entries.
  `appendInterval` now trims the oldest entries by **serialised size** (keeping
  the blob comfortably under the NVS limit), not just by count, so the ring
  self-limits (~54 intervals) and can never overflow-and-wipe. Combined with the
  v3.2.16 `store()` hardening (overwrite-in-place so a failed write preserves the
  previous ring), charge history is now durable. `MAX_INTERVALS` is now just a
  ceiling; the byte budget is the real cap.

## [3.2.16] - 2026-09-09

### Fixed
- **Entities periodically flapping to `unavailable` under Home Assistant
  polling (internal-heap exhaustion).** The HA-polled JSON endpoints were the
  one path never given the v3.0.4 (#103) heap relief that the HTML pages got:
  every `/api/*` response was built into a String and then copied whole into an
  `AsyncBasicResponse` (two full copies live at once), and `/api/charge_log`
  additionally duplicated the entire NVS ring into a second `JsonDocument`
  before serializing. Under the integration's 5-8 concurrent polls every 10 s,
  on a gateway with a full 96-entry charge-log ring, that transient could
  collapse the internal-DRAM largest free block so a concurrent `/api/status`
  couldn't allocate and hung to the client's 4 s timeout — every entity went
  unavailable for that cycle (~15 min cadence, emergent). This is internal DRAM,
  so PSRAM boards are **not** immune (confirmed on an 8 MB-PSRAM board dipping to
  ~5 KB heap-min). Fixes: a chunked `shared_ptr` JSON sender (no second copy),
  a heap-headroom guard that makes the heavy secondary endpoints return 503 +
  Retry-After under pressure (the integration keeps its last value and the
  device stays available) while `/api/status` is always served, and
  `charge_log` now serialises its ring in place instead of duplicating it.
- **Charge-log `store()` data-loss window closed.** It removed the NVS key
  before rewriting, so a failed write left the ring empty. It now overwrites in
  place (the previous ring survives a failed write) and only falls back to
  remove-and-retry if the in-place write can't fit. nvs2 health is logged on
  boot.

## [3.2.15] - 2026-09-08

### Added
- **Per-phase grid power (L1/L2/L3) on the dashboard (#51 follow-up).** The
  House Power cell now shows the per-phase split beneath it, so Power Boost
  balancing is visible. Data-driven: only shown when the meter reports L2/L3
  voltage (a genuine 3-phase meter); single-phase chargers are unchanged. The
  values were already fetched (House Power sums them), just not displayed.
- **BAPI status code 19 is labelled "Connected (No Current)"** in the web-UI and
  the MQTT `charger_status` template, instead of falling through to "Code 19".
  It's the cable-connected-but-not-yet-drawing precursor state, confirmed by two
  users (hass-wallbox-gateway #9). Mirrors the integration's status map.

## [3.2.14] - 2026-09-07

### Fixed
- **"Grid Energy" sensor read exactly 10× too high (#52).** The `grid_energy`
  MQTT discovery template divided `r_sta.grid` by 100 (the 10-Wh-unit convention
  its siblings `en`/`gen` use), but `r_sta.grid` is actually in plain Wh, so the
  cumulative Grid Energy sensor reported 10× the real value (an impossible
  ~70 kW average during a normal single-phase charge). Confirmed on two chargers
  via matched-timestamp history — a Pulsar Plus (6.7.41) and a MAX Pro both had
  `grid_energy` tracking exactly 10.0× the `grid_energy_session` sensor. Now
  divides by 1000. Universal (not charger-specific). The HACS integration
  already exposes only the session-based `grid_energy_session`, so it was
  unaffected. Reported by Dennyhim321. The per-session `grid_energy_session`
  sensor was always correct and is unchanged.

## [3.2.13] - 2026-09-04

### Fixed
- **Schedule writes now work on pre-6.11 Pulsar Plus firmware (e.g. 6.7.41,
  #50).** That firmware predates the `s_sch` method and rejected every schedule
  write with "No dispatch method found", even though the official app writes
  schedules fine. The gateway now falls back to the legacy packed `w_sch` on
  that error, with the format decoded on-device (thanks to @AJKoster):
  `sid(2) + startHHMM + stopHHMM + days(3)`, where days is a zero-padded
  Sunday-first bitmask (Sun=1…Sat=64) and start/stop are HHMM UTC. Also on this
  path: schedule times wait for the charger timezone to load before converting
  (no offset mismatch); the enabled flag is inferred from the day mask when the
  firmware omits it from `r_schs` (schedules no longer all show "Off"); and new
  schedules are allocated from slot 1 (slot 0 is not usable on this firmware and
  caused garbled times + overwrites). Add/edit/delete now work end-to-end.

### Added
- **Command source logging (#26).** Every state-changing `/api/command` is now
  logged as `[CMD] <action> (met=… par=…) via HTTP <client-ip>`, mirroring the
  MQTT path's `[MQTT] Received: <topic> = <payload>`. Reads are skipped so status
  polls don't flood the log. Makes a stray external write (e.g. an HA automation
  publishing a stop) traceable to its source.

## [3.2.12] - 2026-09-02

### Fixed
- **Authenticated writes on PIN-protected chargers no longer silently
  no-op (#47).** `read_pin` returns the charger's own Bluetooth passcode, but
  the gateway only authenticated when a passcode had been manually configured
  in its settings. With none configured it logged "Charger has PIN but none
  configured" and skipped auth entirely. Unauthenticated, the charger silently
  no-ops every authenticated write (lock/unlock, schedule writes, set-current)
  and returns `{"r":null}` with no state change, which looked like "MQTT/HTTP
  write commands are ignored" while reads (which need no auth) kept working.
  The gateway now adopts the charger-reported passcode on connect when none is
  configured, authenticates with it, and persists it, so writes work from the
  first boot with no manual step or reconnect. Only runs when no passcode is
  set, so a manually-configured PIN is unaffected. Root-caused on-device by
  Dennyhim321 (Pulsar Plus prj08, firmware 6.7.41).

## [3.2.11] - 2026-09-02

### Fixed
- **Dashboard "House Power" now sums all three phases (#51).** The front-page
  House Power stat cell was bound to `r_dca.p1` (phase 1 only), while the
  power-flow diagram and the Home Assistant `house_power` entity already summed
  `p1+p2+p3`. On a single-phase unit the two matched; on a 3-phase meter (e.g. a
  Carlo Gavazzi EM340 behind a Pulsar Plus) the headline number showed only L1.
  The cell now shows the sum, matching the diagram and HA. Reported by
  ollitaipale-cyber and spacemonkey780. The per-phase `grid_power_l1/l2/l3` HA
  entities are unchanged and remain correct as individual phase values.

## [3.2.10] - 2026-08-31

### Fixed
- **Schedule days and next-charge are now computed in the charger's local
  timezone.** Firmware anchored schedules on the UTC weekday, so a Sunday
  00:00 schedule displayed (and the next-charge computed) as Monday. Days and
  the next scheduled charge are now resolved against the charger's local
  timezone across the gateway dashboard and the HA-facing fields.
- **Plug-in reminder recomputed in local time; `rem_lead` exposed** on
  `/api/status` so the Add-on and Integration can render a first-paint-correct
  local reminder instead of the UTC-derived value.
- **"Schedule Paused / manual override" no longer driven by green energy.**
  Both the MQTT `schedule_paused` entity and the gateway dashboard banner used
  `r_dat.gen` (a green-energy flag on MAX Pro) instead of the real control-mode
  signal, so the banner appeared while the official app showed active solar
  charging. Both now key off `control_mode`.

## [3.2.9] - 2026-08-21

### Fixed
- **`/api/status.board` now reports the real target when flashed via the `ota`
  env.** `WB_BOARD` was set to the PlatformIO env name, so a gateway flashed with
  `pio run -e ota -t upload` reported `board="ota"` — which the HA Update entity
  couldn't match to a release asset (`-ota.bin` doesn't exist). The `ota` env is
  only an espota upload convenience that extends `esp32s3`, so it now reports
  `esp32s3`. (The integration also gained a fallback for already-flashed
  gateways — see hass-wallbox-gateway v0.33.1.)
- **Releases now attach a classic ESP32-WROOM (`esp32dev`) OTA binary.** The
  build workflow already compiled `esp32dev` (#154) but only kept it as a CI
  artifact, so WROOM gateways (`board="esp32dev"`) had no release asset to OTA
  from Home Assistant. Releases now ship `wallbox-gateway-<tag>-esp32dev.bin`
  alongside the esp32s3 one.

## [3.2.8] - 2026-08-19

### Fixed
- **Dynamic Power Sharing toggle no longer corrupts the power-sharing config
  (#181).** The `s_psh` BAPI command is a whole-record replace, but the MQTT
  switch handler sent only `{"dyps":<0|1>}` — so every toggle silently zeroed
  the omitted `mcpp`/`minI`/`nchg` fields (e.g. min current 6 A → 0, chargers-
  in-group 1 → 0), and with `nchg` zeroed the charger even rejected the `dyps`
  change itself. The gateway now caches the companion fields from each `g_psh`
  poll and replays the full record on a toggle (the same read-modify-write it
  already does for Eco-Smart). Verified live on a Pulsar MAX: the min-current
  and group-count fields now survive a toggle. Note: enabling `dyps` still
  requires a multi-charger group (`nchg` ≥ 2) — that gate is charger-side, so on
  a single-charger install the switch is inert but no longer destructive.
- **Bound the MQTT reconnect so a broker/network outage can't stall the main
  loop (#4).** During an outage (e.g. an overnight router reboot) the sync MQTT
  client's connect could block the loop ~15 s per attempt — surfacing as a
  loop-max spike to tens of seconds (powerform-controls reported ~100 s around
  4–5am). The gateway now pre-establishes the TCP socket itself with a **bounded
  4 s connect timeout** and a **cached (10-min) broker-IP resolve** (so a
  transient outage skips DNS on the hot path), and caps the CONNACK read at 5 s
  (`setSocketTimeout`). A single reconnect attempt can no longer block the loop
  more than a few seconds. Self-healing behaviour and reconnect backoff are
  unchanged; it was already cosmetic (the gateway recovered), but the loop is
  now protected against the stall. Validated live (blackhole + hostname broker).

## [3.2.7] - 2026-08-18

### Added
- **Classic ESP32-WROOM build target (`esp32dev`, #154).** The gateway now
  builds for the common/cheaper classic ESP32-WROOM-32 module, not just the
  ESP32-S3. `platformio.ini` is refactored to a shared `[common]` base with
  per-board envs (`esp32s3` keeps the USB-CDC-on-boot flag; `esp32dev` omits it
  — classic ESP32 serial is UART0). The 4 MB flash fits `partitions_ota.csv`
  exactly (~20% app headroom); `chip_temp` has no usable die sensor on classic
  ESP32 and was already gated off, so the Gateway Temperature entity just reads
  unavailable there. Build with `pio run -e esp32dev`.
- **Bigger OTA app slots on the ESP32-S3 (8 MB partition table).** The S3 (8 MB
  flash) now uses `partitions_8mb.csv` with **3 MB** OTA app slots (was 1.875 MB
  — the app went from 74% → 46% of its slot) plus a 256 KB coredump, so there's
  room for the app to grow. The WROOM keeps the tight 4 MB table. A partition-
  table change can't be applied over OTA, so existing S3 installs keep the old
  slots until a USB re-flash; only new USB installs get the bigger ones.
- **Longer on-board charge history on the S3** (`MAX_INTERVALS` 24 → 96), so the
  month cost/savings sensors (#151) don't undercount a busy month by dropping
  older charge bursts from the ring. The WROOM keeps 24 to conserve RAM.

### Changed
- **Charge-log moved to its own `nvs2` partition.** It previously shared the
  20 KB default `nvs` with settings, and a growing ring could crowd that
  partition until writes silently failed and the ring stranded at its last-
  fitting size (the #166 symptom). `nvs2` (64 KB, allocated but until now
  unused) is formatted on first boot and the existing history is migrated into
  it once — so settings and the charge-log no longer compete for space.
- **De-duplicated the `/api/command` request handlers (#179).** The command
  mapping was copy-pasted across the sync (`wb_web.cpp`) and async
  (`wb_web_async.cpp`) servers, so every fix had to be made twice or silently
  no-op on one path. Both now call a single shared `wb_cmd::buildCommand()`.
  Internal refactor — no behaviour change.

### Fixed
- **Quieter MQTT logging / no empty publishes (#31).** The gateway published
  empty-payload MQTT responses (which logged as noise and could confuse
  subscribers); those are now suppressed at the source, and the `ble_rssi`
  sensor template defaults a missing value to 0 instead of erroring.

## [3.2.6] - 2026-08-16

### Fixed
- **Recover from a transient boot-time WiFi failure instead of stranding in AP
  mode (#182).** If a configured WiFi failed to associate at boot (router slow
  to come up after a power blip, AP congestion), the gateway dropped into AP
  setup mode and stayed there until a manual power cycle. It now arms a bounded
  retry-reboot (3 attempts, 5 min apart) so a transient failure self-heals, and
  — because AP fallback leaves the STA interface up — reboots for a clean start
  the moment the link comes back on its own. After the retry budget it parks in
  AP for reconfiguration rather than reboot-looping. A client on the AP defers
  the reboot so reconfiguration is never interrupted. Runtime WiFi drops are
  untouched (still handled by the existing reconnect watchdog). Validated on
  hardware with a forced boot-fail: AP fallback → asynchronous heal → clean
  reboot, recovered in ~20 s.

## [3.2.5] - 2026-08-16

### Fixed
- **Eco-Smart "Solar + Grid" now actually blends grid power (#38).** The mode
  was sent to the charger as `esm=2`, which is not a value in Wallbox's own
  eco_smart API — the charger silently ignored it and behaved like Full Green,
  never importing grid. The documented enum is `esm 0 = Eco (solar + grid)`,
  `esm 1 = Full Green (solar only)`; the master on/off is the separate `ese`
  flag. All surfaces now map "Solar + Grid" → `esm 0`, "Full Green" → `esm 1`,
  "Off" → `ese 0`, and read the state back through `ese`/`esm` so the selected
  mode round-trips. Fixed in the MQTT `eco_mode` handler, the published state,
  and the web UI (mode picker + diagnostics).
- **Max charging current is no longer capped at 32 A (#39).** The setpoint was
  hard-limited to 32 A, so a 40 A charger (e.g. a USA Pulsar Plus set to a 40 A
  hardware limit) couldn't be driven above 32 A from the gateway, web UI, or
  Home Assistant. The ceiling now follows the charger's own
  `max_available_current`, falling back to 32 A when the charger doesn't report
  one (no change for those). Applied to both `/api/command` handlers, the
  dashboard slider, and the HA "Max Charging Current" number (its max updates
  via a discovery re-arm when the charger's ceiling becomes known).

## [3.2.4] - 2026-08-09

Fixes for a Pulsar Plus that speaks the Max-family (single-char) BLE stack —
e.g. units on the u-blox NINA-B22 (reported on the HA forum for
`prj08-pulsar-plus-pm3`).

### Fixed
- **Stop charging works on a Pulsar Plus that rides the Max BLE stack.** The
  `w_cha` stop parameter now follows the charger's own product (`chg_project` →
  Plus `par=0` / Max `par=2`), not the BLE transport family the auto-switch
  adopts. A Pulsar Plus is a Plus (`par=0`) even when it presents the Max
  single-char service. Applied to both `/api/command` handlers (the async one
  the gateway serves had been missed).
- **Lock state tracks live.** The discrete lock state is refreshed from the
  periodic `r_sta` poll instead of being read once at connect, so the HA "Lock
  state" entity no longer freezes after a lock/unlock, and the gateway web
  dashboard updates it over the WebSocket too (r_sta is now broadcast).
- **HA device card shows the true product** from `chg_project` (e.g. "Pulsar
  Plus"), not the BLE transport family.

### Changed
- The Stop action logs its decision (`chg_project` / model / `w_cha par`) to
  aid future charger-specific debugging.

### Fixed
- **Eco-Smart "Off" is now reachable from Home Assistant and the web UI (#29).**
  Selecting "Off" used to bounce back to the previous mode. Two causes: the
  gateway published the raw `esm` mode, but the charger leaves `esm` pegged at
  its last value when disabled (only `ese` clears) — so a disabled feature read
  back as a phantom "Solar + Grid"; and the disabling write sent `esm:0`+`ese:0`
  in one shot, which the charger ignores. Now the reported mode is gated on the
  master-enable flag (`ese ? esm : 0`), and disabling does a two-step write
  (clear the mode with the flag on, then drop the flag). Applied to both the
  MQTT/HA path and the gateway's own Eco-Smart web form. Thanks to @xtux77 for
  the diagnosis and fix (PR #30).

## [3.2.2] - 2026-07-31

Reliability + integration polish on top of 3.2.1.

### Fixed
- **Rare interrupt-watchdog reboot eliminated.** A very infrequent reboot
  (interrupt-watchdog, no coredump) always traced to the `r_lse` BLE read, whose
  round-trip can spike to ~1s on marginal links. The gateway polled `r_lse` every
  cycle; it now polls it at most once every 30s, which keeps the sensor fresh
  while removing the exposure window that tripped the watchdog. Confirmed on
  hardware — the build ran ~69h crash-free where prior builds failed within
  ~3–24h (all crashes on this exact `r_lse` path).
- **WiFi recovery after a brief outage.** The escalating WiFi watchdog did its
  full-stack restart only *once* per outage and rebooted only after 30 min — so
  a short AP blip that wedged the WiFi stack could leave the gateway offline for
  the full 30 minutes. The stack restart now **repeats every 3 minutes** while
  down (a second/third off-on clears wedges the first doesn't), and the
  last-resort reboot moved to **10 minutes**. Worst case ~10 min offline, not 30.
- **Halo LED could not be set from Home Assistant.** The MQTT halo command
  forwarded the raw select value to the charger instead of the JSON object it
  expects, so it was silently ignored. It now builds the correct
  `{bright,mode,time_s}` payload (preserving the charger's current mode/standby),
  and the halo *state* is read from the charger's real config rather than a
  placeholder.

### Added
- **`eco_smart` capability** in `/api/status` — the Home Assistant Add-on uses it
  to precisely grey out the resume-eco / solar-charging pickers on chargers that
  don't support Eco-Smart (previously inferred from an unrelated proxy).
- **NimBLE error decoding** in the BLE log — disconnect/GATT/pairing error codes
  now print human-readable names (e.g. "remote-terminated") instead of bare
  numbers, across the HCI / ATT / SMP / host-error ranges.
- **INT-watchdog crash breadcrumb** — the reboot-surviving crash breadcrumb now
  records `max_write_ms` / `last_loop_ms` / BLE phase, so a rare
  interrupt-watchdog reboot (which leaves no coredump on this IDF) can be
  attributed to a BLE-write stall after the fact.

## [3.2.1] - 2026-07-23

Stability release. Fixes the recurring MQTT-related crash/reboot, the `/logs`
Download hang, and adds crash-diagnostics tooling that made the crash fixes
possible.

### Fixed
- **Gateway could crash and reboot around MQTT (re)connect** — the dominant
  cause of the intermittent reboots some users saw. Two independent faults,
  both now fixed:
  - The BLE task was driving `MQTT.loop()` (via a yield callback) *concurrently*
    with the main loop's `MQTT.loop()`. PubSubClient / WiFiClient / lwip aren't
    thread-safe, so two tasks reading the socket corrupted an lwip buffer and
    asserted. The yield callback is removed — since BLE runs on its own task,
    the main loop already services MQTT continuously.
  - MQTT reconnect could dereference a NULL/torn-down socket after a WiFi blip
    (`PubSubClient::connect` trusting a stale `connected()`). Reconnect now waits
    for `WiFi.status()==WL_CONNECTED` and forces a fresh socket first.
- **`/logs` page could hang when using Download.** The Download button linked
  straight to `/api/logs`, firing a second ~16 KB request that raced the page's
  3-second auto-refresh poll for the async server's connection slots — under the
  resulting heap pressure some responses came back empty and the page stalled.
  Download now builds the file client-side (a Blob from the log the page already
  shows), so it makes no server request, can't contend, and is instant. The
  `/api/logs` endpoint is unchanged for external monitors.

### Added
- **Crash-diagnostics tooling.** Releases now attach `firmware.elf` so a
  coredump can be symbolised against the exact build. BLE operation timings
  (`ble_write_max_ms` / `ble_rt_max_ms`) are exposed on `/api/diag/runtime`, and
  the crash breadcrumb records the in-flight BLE phase — together these turned an
  un-diagnosable reboot into a named root cause.

### Known issues
- A **rare** interrupt-watchdog reboot (roughly once every few days) remains
  under investigation. It does not leave a usable coredump. The frequent
  MQTT-related crashes fixed above were the dominant cause of reboots.

## [3.2.0] - 2026-07-18

Promotes **3.2.0-rc.4** to stable, plus the post-rc.4 diagnostics and robustness
fixes below. See the `3.2.0-rc.*` and `3.2.0-beta.*` sections for the full
pre-release history.

### Added
- **Crash diagnostics (coredump).** A dedicated coredump partition captures a
  full ELF core on any panic / task-watchdog reset. `/api/coredump/summary`
  reports the crashing task, program counter and backtrace over HTTP — no serial
  cable and no ELF needed; `/api/coredump` downloads the raw core (auth-gated,
  since it is a raw RAM image). *Requires a one-time USB re-flash to add the
  partition; existing OTA installs are unaffected and simply do not capture
  cores until re-flashed.*
- Direct link to the GitHub releases / changelog from the /info Firmware
  section. *(peter-mcc, #13)*

### Fixed
- **Gateway MQTT/status payload could become invalid JSON**, which HA logged as
  `Invalid state message '' from wallbox/…/response/gateway` (the gateway sensors
  briefly went unavailable until the next clean publish). The `/api/status` and
  MQTT gateway payloads are hand-built via string concatenation, so a
  device-reported string with a stray quote / backslash / control char (a partial
  BLE read, or an unusual WiFi SSID) — or `chip_temp` coming back `NaN` from the
  ESP32 temp sensor — produced malformed JSON. Device strings are now JSON-escaped
  (`wb_jsonEsc`) in both builders, and `chip_temp` emits `null` on a NaN/inf read.
  (Latent robustness bug, not an rc.4 regression.)
- **OTA history showed the version you upgraded _from_, not the one it
  installed** — an rc.4 upload displayed as "beta.14". The installed version is
  now backfilled when the new firmware boots, so the row reads `beta.14 → rc.4`.
  *(peter-mcc, #13)*
- **OTA history had silently stopped recording** on some gateways: a full /
  fragmented NVS made the write fail with no error, leaving a stale list. The
  store now frees the key before rewriting so the write lands, and logs a
  failure instead of losing it quietly (same silent-fail class as the earlier
  charge-log fix).
- **Task-watchdog could be left unable to reboot the device** after an OTA: the
  watchdog timeout is extended during the flash-erase, but `restore()` put back
  the timeout without its panic flag — so for the rest of that uptime a later
  wedge would hang instead of recovering. `restore()` now restores the panic
  flag too.

## [3.2.0-rc.4]

### Fixed
- **MQTT publish ring filled and dropped forever (then panicked) when MQTT was
  disabled / no broker configured (#25).** The BLE task queued every on-demand
  `/api/command` passthrough response (r_lse, r_not, g_alo…) for MQTT publish even
  with MQTT off — so HACS-integration-only setups logged `pending MQTT pub ring
  full, dropping met=…` on every poll indefinitely, with the sustained ring churn
  the likely panic trigger. Responses are now queued for MQTT only when MQTT is
  actually connected (the wake path + caches still return them, so nothing is
  lost). Reported by geertvanvaerenbergh.
- **Charge-log stopped recording since late June — two root causes, both fixed.**
  1. *Detection*: capture opened a burst only when `cp` (charge power) exceeded
     0.10 kW, so Eco-Smart **solar** sessions (where `cp` reads ~0 while energy
     flows) recorded nothing. Detection now also fires on metered session energy
     (`r_dat.en`) rising, and burst energy is the metered Δen when available
     (falls back to the cp integral for chargers without `en`, e.g. Zentri).
  2. *Persistence*: `store()` silently ignored NVS write failures, and growing
     the interval blob in place fails on a near-full NVS partition — so closed
     bursts were logged but never saved (the ring sat stuck at a fixed count).
     Now frees the old value before writing (so the write only needs room for the
     new blob) and logs any write failure. **Verified on hardware: bursts now
     persist.**
- **Charge-log green (solar) attribution was always 0 on MAX/Plus.** It derived
  the green fraction from `r_dat.gen`, which is the sticky schedule/eco *override
  flag* on those models, not green energy. Green Wh now comes from the
  authoritative per-session `r_lse.green_energy`. (Fixes solar being costed at the
  grid rate.)
- **BLE response race → panic on marginal links.** The NimBLE notify callback
  (host task) mutated the response parser/buffer with no lock against
  `_sendCommandDirect` (BLE task) resetting it — a late/duplicate notification
  racing the next command's `reset()`/`move()` corrupted the String buffer. A new
  `_parserMutex` serialises the two. (The recurring `task-watchdog`/`panic`
  reboots.)
- **MQTT `resume_schedule` could fault a *paused* charger (error 114).** It sent a
  hard Stop unconditionally; a Stop while merely paused/waiting can fault the
  charger. Now gated on `isCharging()`, matching the web/async paths.
- **`den` (V2H discharge) energy was scaled ÷1000 over MQTT vs ÷100 in the HACS
  integration — a 10× disagreement.** Aligned to the `r_dat.en` sibling
  convention (÷100). (Quasar-only; unverified on hardware.)
- **Removed the bogus MQTT "Green Energy" sensor** (published `r_dat.gen/100` —
  the override flag as kWh). The authoritative per-session green sensor (r_lse)
  remains; the stale entity is cleaned up on connect.
- **New `schedule_paused` flag in `/api/status`** — the authoritative "manual
  override active" signal (schedules/Eco-Smart suspended). Computed from
  `r_lse.control_mode == 1` (model-agnostic), falling back to `r_dat.gen != 0`
  only for chargers without r_lse (Zentri/original Pulsar, where `gen` genuinely
  is the override flag). This replaces the surfaces' broken `gen != 0` guesses:
  on the MAX Pro `gen` is accumulated *green energy*, so the dashboard/add-on
  banner false-triggered during solar and never cleared on Resume. Integration +
  Add-on now read this single field.
- **Gateway Temperature is `null` on hardware without a real internal sensor.**
  `temperatureRead()` returns a fixed/garbage value on the classic ESP32 (WROOM —
  the future esp32dev target), so `/api/status` + the MQTT gateway payload now emit
  `chip_temp: null` there (via a shared `wb_chipTempJson()`), and the MQTT template
  renders empty → HA shows the sensor *unavailable* instead of a misleading number.
  ESP32-S3/S2/C3/C6 are unchanged (real reading).
- **`car_connected` mis-read on Zentri/original Pulsar.** It applied the MAX 0–18
  status-code set to Zentri's different enum; now uses the Zentri set when
  `_isZentri`.
- **Zentri keepalive reconnect loop.** Keepalive picked `ping` vs `r_dat` from
  `isPlus()`, which is false for a runtime-detected Zentri — so a Zentri that
  lacks `ping` reconnected every 30 s. Now gated on `isPlus() || _isZentri`.
- **`/api/command?action=current` was unclamped on the web paths.** Now clamped to
  6–32 A (matching MQTT/integration).

### Changed
- Integration steady-state polling shaped to protect the gateway BLE pipeline
  (see the HACS integration changelog): live reads every cycle, rarely-changing
  config reads on a slow cadence — removing a ~9-concurrent-BAPI burst every 10 s
  that contributed to the watchdog reboots.

### Added
- `docs/CHARGER_QUIRKS.md` — consolidated per-model quirk/diff catalog (MAX / Plus
  / Copper / Quasar / Zentri) covering protocol, field scales/enums, green source,
  and control commands, plus a ranked list of known per-model issues.

## [3.2.0-rc.3]

### Fixed
- **Gateway Temperature MQTT sensor was stuck at 0 °C.** `chip_temp` was added to
  `/api/status` (HTTP) but not to the separate MQTT gateway payload
  (`publishGatewayInfo`), so the discovery entity read a missing field → 0. Now
  published on both. (Found in the pre-stable code review.)
- **OTA: a rejected/duplicate upload could un-pause BLE mid-flash of the real
  one.** The error path's BLE un-pause fired on *any* OTA error, including
  admission rejects (auth / "another OTA in progress" / capacity) that return
  *before* BLE is paused — so a second concurrent OTA POST could cancel the
  in-flight upload's pause and reintroduce the OTA panic race. The un-pause is
  now gated on this upload having actually taken the pause.
- **Charge-log recovery is now idempotent.** A crash in the split-second between
  the two NVS writes on burst close (append interval → clear pending state)
  could double-append the same interval on the next boot. Recovery now skips a
  burst that already matches the newest stored interval (usid+start).

## [3.2.0-rc.2]

### Fixed
- **Charge-log no longer loses a charge that's interrupted mid-burst.** The
  in-progress burst lived only in RAM, so a reboot / OTA mid-charge — or an
  r_dat feed stall that never delivered the "cp dropped" close-sample — silently
  dropped the whole charge (it's only written on close). The open burst is now
  persisted to NVS periodically and **recovered on the next boot**, and a stalled
  open burst is **auto-closed on a timeout** so it can't sit open forever or be
  lost. (Root-caused from a gateway whose log went silent across a reboot-heavy
  OTA window; #166.)

### Added
- **Gateway die temperature** (`chip_temp`) — the ESP32-S3 internal temperature
  is now in `/api/status` and exposed as an MQTT diagnostic sensor ("Gateway
  Temperature"), so thermal issues (hot enclosure/garage) are visible instead of
  guessed (#162).

### Changed
- **BLE error logs now decode the NimBLE code** — e.g. `err 0x07 ENOTCONN (link
  dropped mid-op)` instead of a bare hex — on the secureConnection / encryption /
  disconnect paths, so pasted logs are self-diagnosing (#161).

## [3.2.0-rc.1]

Release candidate for **3.2.0**. Rolls up the 3.2.0-beta line; if this soaks
clean it promotes to the 3.2.0 stable release.

### Added
- **Per-phase EM340 / Power-Boost meter diagnostics.** New MQTT sensors for
  per-phase mains voltage (`Mains Voltage L2/L3`) and house current
  (`House Current L2/L3`), complementing the existing per-phase Grid Power
  L1/L2/L3 — so a 3-phase meter now exposes full per-phase voltage, current and
  power. Diagnostic-category, auto-hidden when no meter is fitted; L2/L3 read 0
  on single-phase. (Community contribution — thanks @hannesjanno, #22.)

### Fixed
- **A failed OTA no longer leaves BLE stuck off + gives HA a real reason.** OTA
  pauses BLE (to free resources for the flash); if the flash then failed, the
  error path never un-paused it, so BLE sat disconnected for the whole 5-min
  pause window — making a transient flash hiccup look like a dead gateway. The
  OTA-error path now un-pauses BLE immediately, so it reconnects and a retry
  works. And the gateway's generic `500 "Upload failed"` now carries the
  **actual flash-layer reason** (`flash begin failed: …`, `flash write
  failed: …`, bad magic byte, or truncated), which the HA integration surfaces —
  so an OTA error is diagnosable instead of opaque.

## [3.2.0-beta.14]

### Changed
- **`r_lse` read holds one fewer copy of its payload (heap hardening, #13).**
  The live-session energy read (`r_lse` — the largest periodic BAPI) freed its
  raw response only *after* building the sanitized copy, briefly holding three
  copies at once. It now frees the raw response right after parsing, so the
  handler peaks at two copies — easing heap-fragmentation pressure at long
  uptime. Defensive: a rare panic (#13) was traced to this read path on a
  strong, stable link, pointing at heap pressure rather than a link issue; this
  is cheap insurance, not a confirmed root cause.

### Fixed
- **OTA no longer false-rejects a valid upload as "truncated."** The size check
  compared the firmware bytes written against the request `Content-Length` —
  which, for a multipart upload (how HA's integration and the OTA page both
  post), includes the boundary + `Content-Disposition` header + trailing
  boundary (a few hundred bytes that are *not* written to flash). On longer
  boundaries this tripped the 256-byte tolerance and aborted a **complete**
  image, forcing USB re-flashes. The tolerance now clears multipart framing;
  `Update.end()`'s image checksum remains the real integrity guard. Verified on
  hardware: an upload the old check rejected now flashes cleanly. *(gambys,
  ManuMaxGit)*
- **Start / Stop are now idempotent.** A "start" while already charging, or a
  "stop" while already stopped, is now **skipped** instead of re-sent. Some
  chargers (e.g. Pulsar Plus USA firmware) treat the `w_cha` command as a
  **toggle**, so a redundant write flipped the state the *wrong* way — setting
  the charging switch to "on" from HomeKit/HA while it was already on turned it
  off. The gateway now checks the current charging state and no-ops a redundant
  command, so the switch behaves correctly on every surface (HA, HomeKit,
  dashboard, MQTT). *(quintani, #23)*
- **"Last Charge Burst" MQTT sensor no longer spams the HA log.** It was
  published with `state_class: measurement`, which HA rejects for the `energy`
  device class. It's a per-burst snapshot (not a cumulative total), so it now
  carries no `state_class`. (The per-session green/grid energy sensors were
  already `total_increasing`.)
- **Release binaries no longer report `-dirty`.** The pre-gzipped web-page
  headers (`include/_gen_*_body_gz.h`) regenerate on every build, so
  `git describe --dirty` marked *every* release binary `-dirty` — which was
  confusing when comparing versions (e.g. a downloaded beta.13 logging as
  `beta.13-dirty`). The version script now ignores those generated files when
  deciding dirtiness, so a clean release checkout reports an exact version
  (e.g. `v3.2.0-beta.14`). A real source edit still marks `-dirty`. *(peter-mcc, #13)*

## [3.2.0-beta.13]

### Fixed
- **Copper SB (and any Ethernet charger): network status rendering.** In Info →
  Tools, **WiFi Status** showed `[object Object]` when the charger returns
  `gwsta` as an object (Copper Business firmware) — it now renders the fields.
  And **Network Status** (`gnsta`) only showed the first interface, so
  **Ethernet was dropped** on chargers reporting both Wi-Fi and Ethernet — it now
  lists every interface (headed by its `type`). Pulsar chargers (numeric
  `gwsta`, single interface) render exactly as before. *(thanks ManuMaxGit, #20)*

## [3.2.0-beta.12]

### Added

- **Build target exposed as `/api/status.board`** (e.g. `esp32s3`). The HA
  integration's firmware Update entity reads this to fetch the release binary
  matching the gateway's board, so one-click OTA-from-HA always installs the
  right image. Falls back to `esp32s3` on older firmware that doesn't emit it.

## [3.2.0-beta.11]

### Fixed

- **Status was blank over HTTP when MQTT wasn't connected (#20).** The bridge that
  copies the BLE status cache into the web cache (`webServer.updateCache()`) and
  broadcasts it over the WebSocket ran **only inside `if (mqtt.isConnected())`**.
  So on any gateway where MQTT wasn't connected — no broker configured, blank
  host, or an unreachable broker — `/api/charger` served `null` to **both the
  dashboard and the HACS integration**, even though BLE polling was working
  perfectly. The web-cache + WebSocket updates now run **unconditionally**; only
  the MQTT publishes stay gated. Integration/Add-on-only setups (no MQTT) now get
  live status. Also: the gateway no longer attempts MQTT at all when the broker
  host is blank.
- **WiFi self-recovers from a wedged stack after long uptime (#13).** A soft
  `WiFi.reconnect()` couldn't recover a locked-up WiFi stack (peter-mcc: dropped
  at ~79 h uptime and stayed down until a manual power-cycle). Added an escalating
  watchdog: after 5 min continuously disconnected the gateway restarts the whole
  WiFi stack (off/on + `begin`), and after 30 min it reboots — so it recovers on
  its own instead of needing a power-cycle. A healthy link is never touched.
- **MQTT stops hammering an unreachable broker (#20).** When the broker can't be
  reached (`rc=-2`), reconnect attempts now back off exponentially (5 s → 60 s)
  instead of retrying every 5 s forever — which was wasting the main loop and
  overflowing the publish ring. (If you use the Integration/Add-on, just turn
  MQTT off in Settings and it goes quiet entirely.)
- **Status/realtime poll retries once on a marginal BLE link (#20).** On a weak
  link (e.g. an antenna-less ESP32-S3 through the charger enclosure) the periodic
  `r_dat`/`r_sta` read could drop while an occasional read still got through,
  leaving the cached status empty for the whole session — the dashboard/HA grid
  then showed `--` even though the charger was reachable. Each poll now retries
  once on an empty read. (Root-cause still pending a serial log; this is cheap
  insurance that helps any marginal link.)
- **Multiple gateways no longer collide in Home Assistant.** MQTT topics are now
  namespaced per gateway (`wallbox/<ha_device_id>/…` instead of a shared
  `wallbox/status`). With two chargers this was making one charger's values
  cycle into the other's HA entities (e.g. "Max Charging Current" flip-flopping
  between the two chargers every few seconds). Entities re-point automatically
  on update — single-gateway installs keep working unchanged. (andypnz)
- **Dashboard status "Paused" was misleading.** Wallbox status 4 covers both an
  active Schedule/Solar override (`r_dat.gen != 0`) and a plain stopped/idle
  session (`gen == 0`). The dashboard now shows **"Connected — not charging"**
  for the idle case and reserves "Paused" for a real override — matching the HA
  integration + Add-on so all surfaces agree.

### Changed

- **Default HA Device ID is now MAC-unique** (`wallbox_pulsar_<mac6>`) instead of
  a fixed `wallbox_pulsar_max`, so two out-of-the-box gateways get distinct HA
  entity IDs. Existing installs keep their saved ID (only a fresh/wiped flash
  picks up the new default). Multi-charger users should still give each gateway a
  memorable **HA Device ID** in Settings.

### Added

- **`gw_fw` in `/api/status`** — the gateway firmware version, so the HA Add-on
  and Integration can warn when the firmware is too old for the fields they read
  (instead of silently showing blanks).

- **`POST /api/reboot_gateway`** — auth-only gateway reboot (no CSRF), so the
  stateless HA integration / Add-on can reboot the gateway. POST (not GET) so a
  stray browser request can't trigger it; the CSRF-gated `/api/reboot` stays for
  the web UI. Registered on both the sync and async servers.
- **`POST /api/control_owner`** — set the charge-control owner over HTTP
  (`owner=wallbox_schedule|integration|addon|none`). Auth-only (no CSRF), like
  `/api/command`, so the Home Assistant integration / Add-on can set it without
  opening the gateway's own Settings page. Persists to NVS immediately (no
  reboot), so the selection survives a power cycle.

## [3.0.4] - 2026-06-17

Patch release — heap-pressure relief on the largest web pages (#103).

### Changed

- **`/info`, `/dashboard` and `/sessions` no longer build a large HTML String
  per request.** Each page's body is now precompressed (gzip) into PROGMEM at
  build time and served from `/<page>/body.gz` (`Content-Encoding: gzip`); the
  page itself is a tiny shell that fetches and injects it. This removes the
  20–40 KB contiguous allocation those pages needed on every load — which,
  under concurrent BLE/MQTT activity, could drive the heap toward the danger
  zone (a gateway was observed at a ~15 KB heap-min watermark on 3.0.x). The
  realistic heap-min watermark now sits at ~43 KB. `/settings` already used
  this approach since 2.8.0; this extends it to the other three large pages.
  Pages are served `Cache-Control: no-store` and the service worker is
  network-only, so there's no post-OTA stale-page risk.

## [3.0.3] - 2026-06-17

Patch release — fixes two Home Assistant MQTT-discovery issues reported in #14.

### Fixed

- **Timezone list now covers all major IANA zones.** The charger-time
  timezone select only offered 16 curated zones, so many regions (e.g.
  `Europe/Amsterdam`) couldn't be selected at all. Expanded to ~75 IANA
  zones and made the discovery option count self-sizing so it can't silently
  truncate again. (#14)
- **Session-energy sensors no longer error in Home Assistant.**
  `green_energy_session` and `grid_energy_session` were published with
  `state_class: measurement`, which HA rejects for an `energy` device class
  (the entities showed as unavailable/errored). Changed to
  `total_increasing`. (#14)

## [3.0.2] - 2026-06-17

Patch release — fixes a post-OTA stale-page problem that could make a fixed
gateway look broken (e.g. schedule delete appearing to fail because the
browser was running pre-update JS).

### Fixed

- **HTML pages are no longer cached.** They were served with no
  `Cache-Control`, so the browser / installed PWA / service worker cached
  them and kept serving stale JS after an OTA — a gateway already updated to
  the fixed firmware would still run the old code (most visibly, the old
  broken schedule delete). Pages now send `Cache-Control: no-store`.
- **Stale open tabs auto-reload after an OTA.** The page compares its
  baked-in firmware version against the gateway's live version (on focus +
  every 60 s) and reloads if they differ, so an already-open tab picks up
  new firmware without a manual hard-refresh. (No-ops on matching firmware.)
- **Schedule-delete feedback.** Delete no longer optimistically drops the
  row (which made a failed/timed-out delete look like it half-worked). The
  row stays until the charger confirms; success/error/timeout each show a
  clear toast and reload to the true state, with a specific "charger busy,
  try again" message on timeout.

## [3.0.1] - 2026-06-16

Patch release: schedule delete finally works, a real one-click web
installer, plus robustness + diagnostics fixes on top of 3.0.0.

### Fixed

- **Schedule delete.** Deleting a schedule now uses the charger's native
  `clr_sch` with `{"sid":[N]}` (the `sid` key takes an array) instead of the
  old clear-all-then-rewrite, which silently failed on charger fw 6.11.x.
  Single delete and delete-all both work; verified on hardware.
- **Web installer.** Replaced the inline README install button (GitHub
  strips the script, so it never rendered) with a hosted GitHub Pages
  installer, and serve the manifest + firmware same-origin to fix a CORS
  "Failed to download manifest" error. ESP32-S3 boards only.
- **Boot overlay** no longer gated on the BLE-to-charger link, so a gateway
  that's up on WiFi but out of charger range no longer looks dead.
- **/api/ota** rejects raw (non-multipart) POSTs with 415 instead of a
  misleading 200.
- **BLE UUID config-mismatch** backs off hard so the web UI stays
  responsive instead of fail-looping.
- Cross-boot event attribution: boot-settle flag + per-boot id so
  early-boot reconnect events stop looking like faults.

### Added

- **One-click Compatibility Report** (Info → Tools): a read-only probe that
  captures the charger's BAPI method support + BLE GATT layout into a
  paste-ready block, so new charger models can be mapped without the
  hardware in hand.
- **r_lse live-session sensors** over MQTT: per-session solar vs grid kWh
  split, surplus power, active feature, control mode (5 discovery entities).
- **/info diagnostics:** heap min-ever watermark + largest free block.
- Optimistic schedule UI with debounced reconcile (faster saves, avoids 429
  bursts).

## [3.0.0] - 2026-06-12

The platform release. Three changes worth a major-version bump:

1. **AsyncWebServer everywhere.** The whole HTTP surface migrated
   from the bundled Arduino `WebServer` to `mathieucarbou/ESPAsyncWebServer@3.6.0`
   over ten staged steps (A–J). The sync server has been fully
   retired in STA mode; AP mode still uses the sync path as a
   bring-up fallback.
2. **WebSocket pushes for live state.** No more 1 Hz HTTP polling
   from the dashboard. The browser receives `r_sta`, `r_dca`, settings
   merges, and BLE health pushes over `ws://host/ws` (attached to the
   same listener as HTTP — no separate TCP port).
3. **First-class HA integration story.** Companion HA Add-on
   (dashboard + OTA upload) and native HA Integration (sensors +
   controls) ship alongside this firmware as their own repos. MQTT
   discovery continues to work unchanged for users who already have a
   broker — the new paths are for everyone else.

### Added

- **Async HTTP layer** built on ESPAsyncWebServer + AsyncTCP.
  `WB_ASYNC_WEB` build flag was the staging switch during migration;
  both paths build clean, async is the default in `feature/3.0`.
- **AsyncWebSocket push channel** at `ws://host/ws`. Frame envelope
  is `{"t":"<type>","d":<payload>}`. Types: `status` (r_sta),
  `meter` (r_dca), `settings` (merged poll), `ble`
  (`{state, rssi, last_activity_s}`).
- **New `/api/command` query parameters** to control sync vs async
  for BAPI calls (`?wait=N`, `?wait=0` for pure async, `?sync=1`
  for legacy blocking behaviour). Pairs with the existing
  `/api/command_status?id=N` poll endpoint from 2.7.0.
- **Power-flow card** on the dashboard. Animated Grid → Charger → EV
  flow with battery indicator and current-direction arrows. Matches
  the Wallbox app's visual language.
- **One-tap pause/play per schedule row.** Toggle a single schedule
  without opening the editor.
- **Hourly Wtime auto-sync.** Gateway pushes the charger's clock from
  its own NTP source every hour, so the charger never drifts more
  than ~60 minutes from real time.
- **Proactive BLE pairing on connect.** Reduces the "first command
  fails on cold connect" window.
- **First-time setup wizard at `/setup`.** A 4-step linear flow
  (WiFi -> MQTT -> Charger BLE -> Web Security) replaces the one
  long form for first-time onboarding. Each step has Skip,
  pre-fills from current config when re-running, and ends in a
  single submit to the existing `/save` handler. AP-mode root
  redirects here so captive-portal users land in the guided flow.
- **Tabbed `/config` and `/info` pages.** Same idiom as `/settings`
  — five tabs on `/config` (WiFi / MQTT / Charger BLE / Security /
  Advanced), three on `/info` (Overview / Diagnostics / Tools).
  Active tab persists in localStorage. Long single-page scrolling
  replaced with focused sections.
- **WiFi-join failure feedback.** When a save+reboot lands a wrong
  password (or hits a 5 GHz-only / WPA3-only router), the gateway
  records the disconnect reason to NVS and the setup wizard shows
  a banner on the next AP-mode boot explaining what likely went
  wrong (auth fail, SSID not found, handshake timeout). Cleared
  on the first successful WiFi join.
- **Schedule-paused indicator + Resume button.** New MQTT
  `binary_sensor.schedule_paused` (entity #57) plus a paired
  `button.resume_schedule` (entity #58), and an amber banner on
  `/dashboard` with an inline Resume button. Backed by `r_dat.gen`
  for the read (0 = armed, non-zero = paused) and `s_cmode` with
  `{"mode":0}` for the write. Independent of charging state: a
  manually started charge while the schedule is paused keeps the
  indicator on, matching the Wallbox app exactly. New
  `/api/command?action=resume` endpoint maps to the same call so
  HA automations + the dashboard share one code path.

### Fixed

- **`/info` and `/sessions` served an empty body (0 bytes).** The two
  largest pages (~34 KB) silently returned `Content-Length: 0`:
  `req->send(code, type, String)` copies the whole body into the
  response's own buffer, so two ~40 KB blocks had to be live at once,
  and the second allocation failed on the fragmented heap. Pages
  ≤ 32 KB were unaffected, which is why it hid until a full page
  sweep. Now served via a pull-based filler (`_sendHtmlPage`) that
  hands the built `String` to a `shared_ptr` and `memcpy`s slices on
  demand — no second copy. Applied to all seven HTML page builders.

### Stability (rc1 → rc8)

The release-candidate series hardened the async foundations under
sustained load. Validated at 68 h continuous uptime on a Pulsar Plus
(1 sub-second MQTT reconnect, 0 WiFi, 0 BLE, 0 main-task stalls);
live charge / pause / resume confirmed to mirror the official app.

- **BAPI response ownership refactor.** Responses move through the
  drain path as `shared_ptr<String>` — no copies between the BLE and
  web/MQTT tasks.
- **Pre-rendered MQTT discovery payloads** into a shared buffer — no
  per-publish reallocation flood on the discovery burst.
- **Cross-task mutex** around the cached status/realtime JSON so the
  web and BLE tasks can't read a half-written buffer.
- **WDT-restore leak fixed** in the OTA sync early-return paths.
- **AsyncTCP task high-water mark** surfaced in `/api/diag/runtime`.

- **Schedule writes** were silently broken since v2.1.0 — the BAPI
  shape diverged from what newer firmware expects. Now uses `s_sch`
  with integer `start`/`stop`, the `par.schedules[]` wrapper, and
  the bit-array `days` field. Schedules created from the dashboard
  round-trip correctly.
- **`s_alo` and `s_ecos` BAPI write shapes** for fw 6.11.x. Auto-lock
  now uses the bare-integer seconds shape; Eco-Smart uses the
  `{ese, esm, esp}` object shape with `esp` preserved across mode
  changes.
- **Charger-timezone conversion** in `saveSch`/`loadSchedules`. The
  old `Date.toLocaleString` round-trip mis-applied the offset on DST
  boundaries; replaced with `Intl.DateTimeFormat.formatToParts()`
  driven `tzOffsetMinutes`/`localToUtc`/`utcToLocal` helpers.
- **`[object Object]` toast** on schedule save failure — the BAPI
  error envelope is a structured object, not a string. `toast()`
  hardened to render the `.message` field with a JSON fallback for
  unknown shapes.
- **`/style.css` and `/app.js` 404s** after the port swap (task #78
  step J). Both routes had been missed in the step C migration —
  hotfix extracted the literals into shared `wb_getStyleCssLiteral()`
  / `wb_getAppJsLiteral()` accessors callable from both async and
  sync handlers.
- **WebSocket port collisions** during migration. The legacy
  links2004 server briefly ran on `:81` (collided with sync HTTP
  after the swap), then `:82`, then migrated to AsyncWebSocket on
  `:80/ws`.
- **Schedule save/delete robustness** — `delSch`'s clear-then-write
  loop now aborts on `clr_sch` errors instead of forging ahead and
  writing into an unknown schedule slot. Edit-mode no longer
  duplicates the slot id.
- **`WB_ASYNC_WEB=0` default broke STA-mode HTTP entirely.** When
  the sync server was retired in STA mode (this same release), the
  default build flag still left the async server compiled out —
  net effect: a fresh-clone build of 3.0 served NO HTTP on STA
  after the first save+reboot. Default flipped to `1`. Anyone
  needing the legacy sync-only build can still pass
  `-D WB_ASYNC_WEB=0` at the CLI.
- **MQTT discovery `object_id` deprecated.** HA Core 2026.4
  removed `object_id` from the MQTT discovery schema in favour of
  `default_entity_id` (which must include the platform prefix).
  All six publish helpers updated. Existing user entities aren't
  renamed on upgrade — `default_entity_id` only sets the default
  at first registration.
- **CSRF mismatch broke first-time captive-portal save.** Persisted
  CSRF tokens are good for STA-mode browser sessions but bricked
  AP-mode setup: a crash-reboot mid-provisioning regenerated the
  token while the user's form kept the old one, silently 403'ing
  the save. CSRF check now skipped when `wifiSSID` is empty
  (= AP-mode setup), which is safe since the AP is WPA2-protected.
- **BLE-scan + WiFi-scan TWDT panic** when called from the async
  server. Both scans block ~5-8 s on the AsyncTCP task; the
  default 5 s task watchdog fired mid-scan, dropped the
  connection, and the browser surfaced `TypeError: Failed to
  fetch`. Both endpoints now extend the watchdog to 15 s for the
  scan window, restored on completion.
- **Dashboard power-flow + sensor stale-cache after BLE drops.**
  Cached values from a prior charging session would keep driving
  the flow animation indefinitely after BLE disconnected, and the
  numeric tiles (Status, kW, A, V, W) would freeze at last-known.
  `P()` polling + WS `ble` push + `updateBleHealth` polling all
  now call a `_clearLive()` helper that resets every BAPI-sourced
  span and wipes the localStorage rehydration sources.

### Changed

- **Sync `WebServer` retired in STA mode.** `beginSTA()` no longer
  starts it; `loop()` only pumps `http.handleClient()` while in AP
  mode (provisioning). Async serves everything else.
- **Schedule load handler** uses the longer 20 s retry timeout on
  the second attempt (up from 15 s on the first), since the BLE
  task can be saturated in the seconds immediately after a write.
- Table-driven HA MQTT discovery moved from the per-call hand-rolled
  topic builders to the topic table introduced in task #77.

### Removed

- `links2004/WebSockets@^2.4.1` dependency — replaced by
  `AsyncWebSocket` inside ESPAsyncWebServer. One fewer TCP listener,
  one fewer library to track for security advisories.

### Compatibility

- ESP32-S3 only. No Arduino-IDE board variant changes.
- Companion repos:
  [`wallbox-gateway-ha-addon`](https://github.com/botts7/wallbox-gateway-ha-addon)
  v0.2.0 and
  [`hass-wallbox-gateway`](https://github.com/botts7/hass-wallbox-gateway)
  v0.2.0 ship as part of this milestone.

## [2.7.0] - 2026-06-06

The main-loop blocker pass. HA automations no longer freeze
anything when they toggle the charger; web requests still preserve
their byte-for-byte sync response shape but no longer starve MQTT
or WebSockets while a BAPI roundtrip is in flight.

Concretely: every HA-driven command (start/stop, current, lock,
schedule, eco/halo/power-boost) used to occupy the main task for
~400-800 ms during the BAPI write. Under HA's burst patterns
(autodiscover, multiple automations firing in sequence) this
compounded into multi-second windows where the UI lagged and the
WebSocket push paused. The 2.7.0 work pushes all of that off the
main task into a dedicated BLE request queue + response map, and
the web handler's wait loop now pumps MQTT + WS in 50 ms ticks.

### Added

- **New `/api/command` query parameters** for callers that want
  explicit control over the sync/async trade-off:
  - `?wait=N` — short-wait deadline in milliseconds, 0..8000,
    default 5000. The web handler waits up to N ms for the BAPI
    response, then either returns 200 + body (synchronous shape)
    or 202 + `{"id":N,"status":"pending"}` (poll via
    `/api/command_status`).
  - `?wait=0` — pure async. Returns 202 immediately with the
    request id; the BLE task processes in the background.
  - `?sync=1` — escape hatch preserving the pre-2.7.0 blocking
    behavior (with a tighter inflight cap of 1 to keep legacy
    callers from doubling up). For any caller that depends on
    the exact byte-for-byte response shape.
- **New `/api/command_status?id=N` endpoint** — poll for a
  previously-enqueued async response:
  - `200` + body — response landed
  - `202` + `{"id":N,"status":"pending"}` — still in flight or
    evicted from the small RAM map but might still be tracked
  - `410 Gone` — `id` is from the future (never issued by this
    gateway boot), retry-discouraged
  - `400` — missing or zero `id`
- **Test harnesses** (`tests/`):
  - `api_command_async.py` — 13 unit tests covering the new
    contract, baseline sync latency, queue plumbing, 410 path.
  - `edge_cases.py` — 13 tests for parallel correlation, URL
    edge cases (negative/huge/garbage `?wait`, oversize `par`),
    token bucket + queue overflow recovery.
  - `longevity.py` — 4 tests for memory stability over 90 s soak,
    WebSocket resilience under HTTP burst, MQTT command storm.
  - `hardening.py` — reusable soak/burst harness with a charger
    monitor thread that polls `r_dat` and validates the EVSE
    stays healthy throughout.
  - `ui_surface.py` — 18 probes mirroring every BAPI fetch the
    web UI's JS makes.

### Changed

- **WiFi reconnect is event-driven, not polled.** The pre-2.7.0
  `checkWiFi()` ran every 30 s on the main loop and called
  `WiFi.reconnect()` synchronously whenever the link was down.
  That sync call could block the main task for several seconds
  during driver scan / auth / DHCP. New module `wb_net` registers
  `WiFi.onEvent()` handlers (on the driver's event task —
  flags-only, no real work) and a `wb_net::tick()` on the main
  loop drains the deferred work: mDNS rebind, diag report
  Disconnect/Reconnect, and the explicit `WiFi.reconnect()` call
  ONLY when the driver's own auto-reconnect has clearly given up
  (≥ 60 s since last GOT_IP) and a 1/2/5/15/60 s backoff window
  has elapsed. Most transient flaps recover via the driver's
  auto-reconnect before our 60 s gate elapses; the explicit
  reconnect never fires. Measured: `loop_max_ms` baseline dropped
  from 1500-2000 ms to ~17 ms post-OTA on the maintainer's MAX.
- **WiFi reconnect counter exposed** at `/info` → Connection
  Diagnostics → Reconnect counters, parallel to BLE and MQTT.
  Also surfaced in `/api/diag/disconnects` for HA dashboards.
  The 30 s loop_max_ms grace window already extended by
  reportReconnect() now covers WiFi too — an explicit
  `WiFi.reconnect()` call won't trigger the tripwire.
- **MQTT command path is fully non-blocking.** `_handleCommand`
  in `wb_mqtt.cpp` now enqueues every BAPI write
  (start_stop, current, lock, autolock, eco/schedule/power_boost/
  halo, native HA entity handlers) on a FreeRTOS queue and
  returns immediately. The raw `wallbox/bapi` passthrough uses
  `MQTT_PUBLISH` reply mode so its response still lands on
  `wallbox/response/<met>` for any existing subscribers. No
  observable behavior change to HA — just no main-loop occupancy.
- **Web request handler pumps MQTT + WebSocket every 50 ms** while
  waiting for a BAPI response. Pre-9c, a 5 s `?wait` would freeze
  the WebSocketsServer's accept loop (browsers saw
  `ERR_CONNECTION_RESET` on the first WS handshake every page
  load) and pause PubSubClient. The chunked pump keeps both
  responsive throughout the wait. Re-entrancy verified safe: MQTT
  callbacks post-Step-8 only enqueue, never re-enter
  `sendCommand`; the WebServer is never re-entered (we're already
  inside `handleClient()`).
- **`loop_max_ms` warning thresholds** in /info → Connection
  Diagnostics now reflect 2.7.0 reality. ≤ 2000 ms is default
  color (normal operation), 2000-8000 ms is amber (wait path
  exercised), > 8000 ms is red + ⚠ (above clamp — genuinely
  abnormal). Also fixes a left-to-right ternary bug that made the
  red branch unreachable.

### Fixed

- **`_nextReqId` race condition** (HIGH, caught by pre-release
  audit). `enqueueRequest` runs from both the main task (web
  handler) AND the BLE task (MQTT callback fires inside
  `sendCommand`'s `onYield`). Plain `_nextReqId++` would race
  and issue duplicate ids, corrupting the response map. Replaced
  with `__atomic_fetch_add(&_nextReqId, 1, __ATOMIC_RELAXED)`;
  loops on the result to skip the 0 sentinel under wrap-around.
- **`?wait=0` BAPI early-timeout regression** (caught by new
  parallel-correlation tests). Step 9d computed
  `bapiTimeout = waitMs + 250`, so pure-async callers gave BAPI
  only 250 ms to respond — under any real charger roundtrip.
  Empty responses were filtered out by `_storeResponse`, so
  `/api/command_status` polled forever. Fixed: `bapiTimeout = 0`
  (BLE-task default 5 s) for the `waitMs == 0` case.
- **WS dropping under HTTP load** (visible symptom of the missing
  chunked pump). Fixed by step 9c above.

### Known constraints

- The web `/api/command` path can still occupy the main task for
  up to `?wait` (default 5 s) on a slow BAPI call. The chunked
  pump keeps MQTT and WS responsive during that window, but the
  main loop's own iteration time grows by the same amount.
  Truly non-blocking web would require migrating to
  ESPAsyncWebServer — already on the 3.x roadmap.
- The 8 s `?wait` upper clamp means BAPI calls that legitimately
  take > 8 s (rare; only `gupdc` cloud check observed in this
  range) will return 202 even with `?wait=12000`. The JS clients
  fall back to "Couldn't read X state" rendering, which is the
  same path as a real BAPI error and matches pre-2.7.0 UX.

## [2.6.1] - 2026-06-06

Quick fix for @mvanlijden's [#11](https://github.com/botts7/esp32-wallbox/issues/11):
a Pulsar MAX on FW 6.11.26 looped forever on "Service not found"
because at that firmware Wallbox migrated MAX to the dual-char
protocol that previously only shipped on Plus/Copper/Quasar.
Hardware-correct chargerModel="max" no longer implies the older
single-char BLE protocol on newer firmware.

### Fixed

- **Auto-detect protocol-family mismatch on BLE connect.** When the
  configured-model service UUID isn't found in the GATT topology
  but the OTHER family's service IS present, the gateway now
  adopts the correct protocol in memory, persists the new model
  + UUIDs to NVS, and continues the connect inline. A loud log
  block tells the user what happened. Handles both directions
  (MAX→Plus for FW ≥ 6.11.26, Plus→MAX if someone mis-set the
  dropdown the other way). No disconnect/reconnect cycle — the
  fall-through path picks up the corrected UUIDs immediately.

  Live-verified on the maintainer's MAX by deliberately
  misconfiguring chargerModel to "plus" and watching the gateway
  auto-switch back on the next boot's connect attempt.

## [2.6.0] - 2026-06-03

Architectural fix for the main-loop wedge @peter-mcc reported on 2.5.1:
his `loop_max_ms` metric showed 80 000 ms overnight, root-caused to
the HA-discovery burst hitting a stalled MQTT broker and compounding
~60 sync TCP writes in series.

### Fixed

- **HA discovery is now bounded to one publish per main-loop
  iteration.** `WallboxMQTT::sendDiscovery()` now ARMS a state
  machine and returns immediately; a new `tickDiscovery()` called
  from the main loop publishes one entity per tick. Under a healthy
  broker the burst still completes in ~600 ms wall-clock (the
  existing `delay(10)` per loop iter × 57 ticks); under a wedged
  broker the per-loop cost is now bounded to **one socket timeout**
  (~1 s) instead of compounding to tens of seconds.
- **MQTT socket timeout dropped from 5 s default to 1 s.** Combined
  with one-per-tick, worst-case `loop_max_ms` during a broker outage
  is now ~1100 ms instead of 80 000 ms. Marginal links may see a
  publish fail that would previously have succeeded; both discovery
  (idempotent retained) and state publishes (next BLE-cache advance
  re-publishes) self-heal.

### Changed

- **HA Device page reorganised**: ~12 debug entities (Loop Max ms,
  Heap Free, Reentry Tripwire, etc.) now carry
  `entity_category: diagnostic` so HA collapses them into a separate
  section instead of mixing with user-facing sensors. peter-mcc
  2.5.1 feedback on metric clutter.
- **Dropped "Status Code (raw)" sensor** (was exposing
  `r_sta.charger_status` as a raw int with an undocumented enum).
  The friendly "Charger Status" sensor from PR #7 is the canonical
  user-facing value. Migration: `sendDiscovery()` publishes an empty
  retained payload to the old discovery topic so existing HA
  installs delete the stale entity.

### Live-validation on the maintainer's Pulsar MAX

- `loop_max_ms` post-burst: **29 ms** (was 80 000 ms on 2.5.1
  worst-case, ~500 ms typical)
- All 56 entities populate in HA within ~1 s under a healthy broker
- `Charger Firmware` flips from gateway-fw fallback to charger app
  FW (6.11.16) within ~1 s of BLE init completing — confirms the
  state machine re-arms correctly on `discoveryStale`
- Toggle paths (Auto Lock, Charging, Lock) round-trip cleanly
- Diagnostic-category entities render in their own HA section

### Architecture note

This is the third "move blocking work off the main loop" change on
this branch. rc16 moved BLE polling onto a FreeRTOS task. 2.4.3
gated `loop_max_ms` during reconnect windows. 2.6.0 lifts the HA
discovery burst out of the main loop's hot path. Remaining
main-loop blockers identified by the 2.5.1 audit and deferred:

- `WiFi.reconnect()` blocking 15-30 s on a stuck AP
- `/api/command` BLE-passthrough blocking up to 5 s

These are smaller and more targeted; queued for future releases if
real-world wedges keep landing on them.

## [2.5.1] - 2026-06-02

Root-cause fix following @peter-mcc's 2.5.0 feedback. He reported
needing to press "Clear counters" three times after upgrading before
it took effect.

### Fixed

- **CSRF token now persists in NVS across reboots.** Previously the
  token regenerated each boot (random-seeded at first `ensureCsrfToken()`
  call), so a `/info` page held open across an OTA still held the OLD
  token in `window.WB_CSRF` — every state-changing fetch from that
  stale page silently 403'd with no UI feedback. Looked like the
  button was broken. Persisting the token means the browser's cached
  copy stays valid post-reboot. No client-side recovery dance needed,
  no toast, no auto-reload — the stale-token problem can't happen.
  Factory reset explicitly wipes the `wbcsrf` NVS namespace so a
  reset device generates a fresh token instead of inheriting the
  previous installation's.
- Tight-race guard on first-boot token generation: two concurrent
  `ensureCsrfToken()` calls during the brief window before NVS holds
  a token could previously generate different tokens and leave the
  RAM copy out of sync with the persisted one. Now gated by a single
  `csrfTokenReady` flag.

### Threat-model note

CSRF tokens are double-submit tokens, not session secrets. A
long-lived per-device random 128-bit hex value is fine — it's only
ever readable from an already-authenticated session (it's embedded
in pages rendered behind `checkAuth()`). The previous boot-rotation
gave no real security benefit and caused the UX bug above.

## [2.5.0] - 2026-06-02

Three community PRs from **@benvanmierloo** that fix real HA-side
behaviour bugs, plus follow-ups for findings @peter-mcc surfaced on
2.4.3. All verified live on the maintainer's Pulsar MAX.

### 🙏 Community contributions

- **Decode local BLE status enum instead of cloud codes**
  ([#7](https://github.com/botts7/esp32-wallbox/pull/7) by
  @benvanmierloo). The 2.4.x status table was a mix of cloud
  `status_id` codes (`161`/`178-180`/`189-194`/`209-210`/…) and a
  partial local-enum set. The local BLE protocol (`r_dat.st`)
  actually returns a clean 0-18 enum on both MAX and Plus per
  jagheterfredrik/wallbox-ble. The two clash at several codes,
  worst at `st=6`: locally it means LOCKED, in the cloud table it
  meant ERROR. A locked charger was rendering as "Error" + "car
  unplugged" in HA. This release adopts the local 0-18 enum
  everywhere — Charger Status sensor, dashboard, notification
  triggers, car-connected logic. The maintainer's MAX with Eco
  Smart enabled now correctly reads "Queued (Eco-Smart)" (st=18)
  instead of the previous "Waiting for Schedule".

- **Render HA charging/lock as real toggles, not assumed-state
  buttons** ([#8](https://github.com/botts7/esp32-wallbox/pull/8)
  by @benvanmierloo). The Charging and Charger Lock MQTT switches
  rendered as a pair of on/off buttons because HA's state never
  resolved — `payload_on`/`payload_off` were the command strings
  (`start`/`stop`, `lock`/`unlock`), but the value_template emits
  `"1"`/`"0"` which matched neither. Added explicit `state_on`/
  `state_off` to discovery so HA matches the template output and
  renders proper sliding toggles.

- **Auto Lock controls actually work**
  ([#9](https://github.com/botts7/esp32-wallbox/pull/9) by
  @benvanmierloo). Three connected fixes:
    - `g_alo` returns the timeout as a bare scalar (`{"r":60}`,
      `0` = off). The 2.4.x poll mis-parsed it as an object, so
      the Auto Lock switch stuck OFF and the timeout always
      showed a default.
    - `s_alo` also expects a bare scalar — HA was sending an
      object, so writes were silently ignored. Now sends the
      scalar; toggling ON restores the last-seen timeout
      instead of resetting to a default.
    - The HA Auto Lock Timeout is now expressed in **minutes**
      (1-60) to match the Wallbox app, converted to seconds at
      the BAPI boundary. Rendered as an exact-value input box
      instead of a 60-step slider.

  Manual port to the BLE-task architecture (the PR was written
  against the rc15-era main.cpp polling — periodic settings
  reads now live on `_pollSettings()` inside the BLE FreeRTOS
  task).

### Added

- **Persistent boot record in OTA history**. `wb_health::markHealthy()`
  now writes a `kind: "boot"` entry to the OTA-history NVS ring,
  capturing the version that successfully reached healthy state.
  Pairs with the existing `kind: "ota"` upload events (written by
  the *previous* firmware at upload time) to give `/info` a complete
  chronological "what got installed AND which versions actually
  booted" story. The renderer shows boot entries with a blue arrow,
  upload events with the existing green/red dot. @peter-mcc 2.4.3
  follow-up: he reported the OTA history was "missing 2.4.2" — the
  upload event recorded by the old firmware was always there, but
  there was no record confirming 2.4.2 successfully booted; the new
  half closes that gap.

### Changed

- **OTA history capacity bumped 5 → 20.** Same NVS-backed ring,
  same write semantics. The 5-entry limit rolled past Peter's
  2.4.2 entry after a couple of subsequent OTAs; 20 entries cover
  a typical month of upgrade activity without bloating NVS
  (~2 KB max).
- **"Clear counters" button on `/info` also resets `loop_max_ms`.**
  Previously the tripwire stuck at its boot-time max until reboot,
  leaving no recourse for a one-off outlier. The button now zeroes
  both `g_loopMaxMs` and the in-flight loop-gate deadline alongside
  the BLE/MQTT reconnect counters.

### Fixed

- **HA discovery device block consolidated** under
  `populateDeviceBlock()` for all 6 helpers (sensor / switch /
  number / button / select / car-connected binary_sensor). Before
  2.4.2 the helpers had drifted — only the sensor one carried
  `sw_version`, others were missing `connections`. HA's
  merge-by-identifiers semantics meant the device-page metadata
  flickered based on payload arrival order. 2.4.2 already
  consolidated; 2.5.0 re-verifies after the PR #7 / #8 / #9
  integration that every entity type still emits the same complete
  block.

### Eliminated, then re-verified as charger behaviour

An "optimistic publish" path was briefly added then **reverted**
during 2.5.0 development. Live testing revealed that the visible
toggle "bounce" was the Wallbox charger acting unilaterally — it
auto-releases the socket lock after ~7 s when no active session
needs it, and it keeps st=18 (Queue Eco-Smart) when Eco-Smart is
gating charging regardless of how many manual Start commands you
fire. Painting over those state transitions optimistically would
mean lying to the user about what the charger is actually doing.
The repoll path that confirms reality within ~500 ms after a
write was kept — bounce window collapsed to fast accurate feedback.

### Migration

If you're upgrading from 2.4.3 via OTA, your existing OTA history
ring will retain its older entries (the new code reads them
backwards-compatibly through the `from` field). New entries will
use the richer `kind`/`version` schema. No action required.

## [2.4.3] - 2026-06-02

Tightens the `loop_max_ms` tripwire so it stops false-positiving on
sync MQTT/BLE reconnect blocking. Surfaced by @peter-mcc shortly after
2.4.2 shipped.

### Fixed

- **`loop_max_ms` saturated by MQTT reconnect blocking.** When the
  MQTT broker briefly goes away — an HA add-on reload, a router
  hiccup — sync `PubSubClient::connect()` blocks the gateway's main
  task for ~15 s per attempt while it retries. The tripwire
  faithfully measured that as a 30-40 s loop gap, but it wasn't the
  kind of *unprovoked* runtime wedge the metric was built to catch.
  Once the value saturated, any real wedge underneath was invisible.
- New `wb_diag::extendLoopMaxGate(graceMs)` API. Called automatically
  from `reportReconnect()` (the existing single-source-of-truth for
  tracked reconnect events) — every successful BLE or MQTT reconnect
  pushes a 30 s grace window forward. The main loop's gap tracker
  consults `loopMaxGateActive(now)` and skips recording during that
  window.
- Overlapping reconnects only extend the window, never shorten it.
  The gate auto-clears on expiry so the next event re-arms cleanly.

### Layered filters now stacked on `loop_max_ms`

What lands in the metric after **all three** filters fire is a
genuine unprovoked wedge worth investigating:

1. First 60 s of uptime (boot-phase MQTT discovery flood — 2.4.1)
2. 30 s after any tracked BLE/MQTT reconnect (this release)
3. The trivial "first-iteration timestamp is meaningless" check

### Live-validation

Confirmed on the maintainer's MAX by stopping and restarting the
Mosquitto broker:

  Before: loop_max_ms = 31 ms, mqtt_reconnects = 0
  After:  loop_max_ms = 265 ms, mqtt_reconnects = 1, longest 10 s

Without the gate that 10 s outage would have produced 10 000+ ms.
With the gate it surfaces as 265 ms — comfortably under the 500 ms
yellow threshold. Heap, BLE, and 2.4.2 fields all intact through and
after the test.

## [2.4.2] - 2026-06-01

Follow-up release driven by @peter-mcc's testing of 2.4.1 on his
Pulsar Plus. Two real bugs and a quiet drift between the discovery
helpers — all fixed live on the maintainer's MAX before tagging.

### Fixed

- **Total Charging Sessions sensor was reading the wrong field.** 2.4.1
  surfaced `r_ses.size` which is actually the log-buffer capacity
  sentinel (99 999 on MAX, missing on Plus) — not a lifetime count.
  Switched to `r_ses.last` (verified 233 on the maintainer's MAX);
  kept `size` as a fallback but only when in a plausible range so the
  sentinel can't sneak in. When neither field yields a real value
  (some Plus firmwares), `chg_sessions` publishes JSON `null` so the
  HA sensor goes unavailable instead of sticking at 0 or -1 forever.
- **HA Device-page firmware label was hardcoded.** 2.4.1 wrote
  `dev["sw_version"] = "6.11.16"` in the discovery device block, so
  every Pulsar — Plus, Quasar, Copper, anything that isn't a MAX —
  showed `6.11.16` in HA even though the per-entity Charger Firmware
  sensor was correct. Now driven by `wallboxBLE.chargerAppFirmware()`
  with a `WB_VERSION` fallback until `fw_v_` has been read. BLE init
  raises a one-shot `_discoveryStale` flag the first time the value
  populates, and the main loop triggers `wallboxMQTT.sendDiscovery()`
  once to update HA in place.

### Changed

- **Single source of truth for the HA discovery device block.** Six
  discovery helpers (entity / switch / number / button / select / the
  inline car-connected binary_sensor) each built the device block
  inline and had drifted — only the entity helper carried `sw_version`,
  the others didn't. Consolidated into `populateDeviceBlock()`. Every
  payload now carries the same complete block:
    - `identifiers`, `name`, `manufacturer`, `model`, `sw_version`
    - `connections: [["mac", <wifimac>]]` so the HA Device page header
      shows the gateway's MAC alongside the firmware label
    - `configuration_url: http://<gw-ip>/` so the HA Device page header
      gets a "Visit" button deep-linking to the gateway dashboard

### Migration notes

If you're upgrading from 2.4.1 and your HA Device page still says
"Connected via Unnamed device" or shows stale entities (the
`chg_net_rssi` sensor from the dev build), the cleanest reset is to
delete the Wallbox device in HA (Settings → Devices → device → Delete)
and reboot the gateway via `/info` → Reboot Gateway. The fresh
discovery payloads will rebuild the device with everything correct;
HA stops linking it under the MQTT broker hub once the device block
carries a full `connections` array.

## [2.4.1] - 2026-05-31

### Added

- **Charger firmware + project identity.** New `fw_v_` BAPI read at BLE init
  pulls the charger's app firmware and project string (e.g. `prj15-pulsar-max`).
  Surfaced on `/info` (new "Firmware" section under Charger Details) and as a
  separate **Charger Firmware** entity in Home Assistant — previously only the
  BLE module's firmware was visible, which routinely got mistaken for the
  charger's app version.
- **Model auto-detection.** `inferredModel()` maps the charger's project
  string to a friendly name (Pulsar MAX / Plus / Copper SB / Quasar / Quasar 2).
- **Total charging sessions counter.** Reads `r_ses` once per BLE connection,
  exposes as `chg_sessions` on `/api/status`, ships a `total_increasing`
  sensor to HA, and renders as a badge next to the Charging Sessions page
  header.
- **Power Boost (ICP) limit.** `r_hsh` BAPI read; surfaced as `chg_power_boost`
  and an HA sensor with `A` unit.
- **Discrete lock state.** `r_lck` returns 0=unlocked / 1=locked; published as
  a `binary_sensor` with `device_class: lock`.
- **Charger-side network detail.** `gnsta` BAPI read; the charger's own
  WiFi SSID / IP / RSSI are now exposed alongside the gateway's network
  in a "Charger Network" section on `/info`.
- **Gateway WiFi panel.** `/info` Charger Details card now also shows the
  ESP32's own SSID / IP / RSSI in a "Gateway WiFi" section.
- **Loop-wedge tripwire (`loop_max_ms`).** Tracks the longest gap between
  consecutive main `loop()` iterations since boot. Healthy values are under
  ~200 ms in steady state; multi-second values indicate a wedge of the kind
  observed during long HTTP responses in earlier RCs. Surfaced on
  `/api/health`, MQTT, and the new "Runtime Health" card in `/info`'s
  Diagnostics view.

### Changed — OTA hardening

- **503 + Retry-After on admission rejection.** The OTA upload path no
  longer responds with a generic 500 when admission denies an upload — it
  emits a proper `503` with `Retry-After` indicating when to retry (the
  exact uptime crossover, plus a small cushion).
- **Browser auto-retry on 503.** `/ota` page's upload script parses
  `Retry-After`, runs a live countdown, and automatically re-fires the
  upload once. Eliminates the manual re-click that previously followed
  every just-after-reboot OTA attempt.
- **Relaxed admission window after first successful OTA.** A device that
  has completed one OTA + reached healthy state on the new firmware
  flips a NVS-backed `ota_proven` flag. Subsequent admission checks drop
  the minimum uptime threshold from 60 s to 15 s.
- **RAII watchdog scope (`wb_watchdog` module).** Backport of the
  ESPHome PR #16138 pattern. `wb_wdt::extendTo(60)` / `wb_wdt::restore()`
  guarantee the Task WDT is restored to its default 5 s timeout even
  when the OTA path early-returns on error — previously a failed OTA
  could leave the WDT permanently relaxed.
- **Optional MD5 verification.** When clients (curl, HA OTA scripts) send
  an `X-Firmware-MD5` header, the Update library streams the hash
  alongside the partition writes and refuses to commit on mismatch.
  Browser uploads continue to skip this to avoid the multi-second
  hash step on 1.5 MB files.
- **`ota_proven` and `ota_min_uptime` exposed on `/api/health`** so
  testers can confirm the relaxed admission window engaged without
  scraping logs.

### Documentation

- **`RELEASING.md`** documents the four pre-release gates introduced
  after the rc23/24/25 cycle: fresh-install smoke, browser OTA, stress +
  tripwires, and read-only BAPI probe. A tagged non-RC release must pass
  all four.

### Background / Why

A run of release candidates (rc23 → rc25) shipped fixes that passed the
maintainer's curl-based tests but failed when @peter-mcc actually exercised
them in a browser. 2.4.1 closes the surface gap: every new diagnostic,
every OTA path, and every charger-side exposure was validated end-to-end on
a live Pulsar MAX before tagging.

## [2.3.0] - 2026-05-22

### 🙏 Community contributions

- **BLE SMP pairing for Wallbox firmware ≥ 6.11.26** — newer charger firmware
  requires an encrypted BLE link before allowing CCCD writes (notification
  subscription). The gateway now tries the plain `registerForNotify` first
  (backwards-compatible with older firmware) and falls back to SMP passkey
  pairing using the configured BAPI PIN if rejected. Tested on FW 6.11.16 (no
  fallback needed) — anyone on 6.11.26+ should now be able to use the gateway.
  Thanks to **[@benvanmierloo](https://github.com/benvanmierloo)** for the
  contribution! ([#1](https://github.com/botts7/esp32-wallbox/pull/1))
- **Telnet log server on port 23** — all `Serial` output is now also streamed
  to up to two LAN telnet clients (`telnet wallbox-gw.local`). Service is
  advertised via mDNS. Zero overhead when no client is connected. Also by
  **[@benvanmierloo](https://github.com/benvanmierloo)**.

### Added

- **Solar savings** on the `/sessions` stats tiles. Week / Month cost tiles now
  show an additional ☀ "saved $X" line — the dollar value of solar (green) kWh
  vs what grid would have cost at your tariff. Configurable green rate (default
  $0 = "free" solar; set to your feed-in tariff to see opportunity cost).
- **Notifications panel** (Settings → Charger → 🔔 Notifications) — detects
  that the gateway runs on plain HTTP (no Notification API access) and shows a
  ready-to-paste Home Assistant automation snippet that gives proper push
  notifications via the HA Companion app, using our existing
  `sensor.wallbox_pulsar_max_status` entity.

### Fixed

- **Page reveal** now triggers on `DOMContentLoaded` instead of `window.load` —
  much faster perceived load when the gateway is busy talking to a weak BLE
  link (was waiting on every CSS/JS asset before showing anything).

## [2.2.0] - 2026-05-19

### Added
- **Cost tracking** with time-of-use tariffs. Local tariff editor in Settings → Charger → 💰 Charging Cost. Configure base $/kWh, optional solar (green) rate, and any number of TOU periods (name, rate, day-of-week chips, from/to hours). Top-down match; first tier wins. Stored in `localStorage`. Costs displayed on `/sessions` as Week/Month tiles, $ per day, $ per session (in expanded view), and a new Cost column in CSV export.
- **WebSocket live dashboard** on `:81/`. Server pushes `status` / `meter` / `settings` / `ble` updates as they happen — no polling. Dashboard tiles update in real time. Falls back to HTTP polling automatically.
- **Cache-first rendering** — dashboard tiles paint last-known values from `localStorage` immediately, before any network activity.
- **Charger notifications** surfaced on dashboard — red bell tile + click-through modal with timestamps.
- **BLE health banner** with five tiers (disconnected / very-weak / unresponsive / weak / struggling) using both RSSI and "seconds since last reply".
- New `/api/status` field: `ble_last_activity_s`.

### Fixed
- **All 6 settings panels** (Auto Lock, OCPP, Eco Smart, Timezone, Phase Switch, Halo LED) refuse to render their form if they couldn't read the current state from the charger. Previously fell back to default values that could silently overwrite real config when Saved.
- **Schedule list** distinguishes "empty" (charger has none) from "couldn't load" (BLE blip → Retry button). Was showing "No schedules. Tap + Add New." in both cases.
- **Dashboard `undefined` / `NaN` tiles** — Status / Charging Power / Charging Current / Session Energy / Max Current would render garbage when a field was missing in the WS push payload. Root cause: handler wasn't unwrapping the `{id, r:{…}}` BAPI envelope. Fix: unwrap + per-field numeric guards. If a value isn't a number, keep the last-known value instead of overwriting with junk.
- BLE health/notification polling skips when BLE state is not `connected` — stops the per-minute hammer on a dead link.

## [2.1.2] - 2026-05-19

### Fixed
- Schedule times were ±1 hour off when the user's timezone DST status differed from the hardcoded `Jan 1, 2024` reference date used in `utcToLocal` / `localToUtc`. Both conversion functions now use today's date so the offset is correct year-round (matters most for southern-hemisphere users after their DST ends in April).

## [2.1.1] - 2026-04-26

### Added
- Light / Dark / Auto **theme toggle** (Settings → Charger → 🎨 Theme). Auto follows the OS preference; manual choice persists in localStorage.
- **CSV export** of cached session history (Sessions page → 📥 Export CSV).
- **Clickable heatmap cells** — tap a cell to see every session that delivered energy in that day×hour.
- **Backdrop-blur** on the drilldown modal.

## [2.1.0] - 2026-04-26

### Added
- **/sessions page redesign**: stats tiles (All-time, This Week, This Month) at top, with localStorage-cached session log so revisits are instant.
- **Daily Charging** view groups sessions by day with totals. Click any day to expand and see every individual sub-session (useful for solar/eco-smart charging that pauses/restarts many times).
- **Load older sessions** button paginates through the charger's full history (delta-fetches only new sids on revisit).
- **Schedule CRUD**: per-row Edit and Delete buttons, "+ Add New" form with auto-assigned sid, list refreshes after each operation.
- **Phase Switch panel**: Settings → Settings tab now opens an editable panel (was read-only).
- **Halo LED panel**: Settings → Charger tab — Standby on/off, brightness slider, standby timeout. Matches the official app.
- **Eco Smart panel** now fetches and pre-fills current state (mode + solar power target) and saves both.
- **Release BLE for App** button: temporarily disconnects the gateway from the charger so the official Wallbox app can BLE-connect. Live amber countdown banner with 5-min default. Auto-resumes.
- **Schedule list shows individual sids** and renders edit/delete icons per schedule.
- **Session start–end times** displayed in CHARGER_TZ (no more browser-local drift).

### Fixed
- **FOUC** (flash of unstyled content): body now hidden until `window.load`. Inline html/body background prevents white flash.
- **Heatmap distributes kWh across hours** instead of dumping the whole session into the start hour. 5-min granularity.
- **Heatmap mobile overflow**: now scrolls horizontally inside its card.
- **Heatmap "stuck at 30/30"**: `CHARGER_TZ` was undefined on the `/sessions` page, causing `buildHeatmap` to throw before writing the session list. Now defined on every page that needs it.
- **Session list sorted by timestamp desc** so today's sessions appear at the top regardless of fetch order.
- **Session timestamps render in CHARGER_TZ** (was browser-local), so all browsers see the same time matching the charger's clock.
- **Eco Smart mode mapping** corrected: `esm:1` is **Full Green**, `esm:2` is **Solar + Grid** (was inverted everywhere — web UI, F() display, MQTT discovery template, and HA select command handler).
- **Day bitmask labels** in schedule list: was using Sun-first array but bitmask is Mon = bit 0. Fixed.
- **Session energy unit confusion**: live `r_sta.en` is in 10-Wh (centi-kWh, divide by 100), but historical `r_log.en` is in Wh (divide by 1000). Both now correct.
- **Schedule TZ race condition**: `Q('r_schs')` now awaits `tzReady` before rendering so times never flash as UTC.
- **External CSS in `<head>` instead of bottom of body** — significantly faster page navigation (parallel fetch with HTML parse).

### Notes
- Discharge energy `den` divisor unverified; only matters for Quasar 2 V2H owners.
- BAPI `r_sta.en/gen/grid` are in 10-Wh units; `r_log.en` is in Wh; `r_dca.e` is in Wh. Different scales for different methods.

## [2.0.1] - 2026-04-18

### Fixed
- Charging current was displayed in raw deciamps (98A showed when actually 9.8A). All currents now divided by 10.
- Session/green/grid energies were displayed in raw watt-hours. Now divided by 1000 for kWh.
- Session Energy tile showed 0 because it was reading `den` (V2H discharge) instead of `en` (session energy).
- WiFi scan result dropdown didn't populate — replaced with visible clickable result list.
- SSID was a locked `<select>` — now a text input with scan suggestions, users can type manually.
- Nav bar items had uneven widths — now use `flex:1 1 0` for equal distribution.
- Button sizes were inconsistent (outline buttons were 2px narrower due to borders). Fixed with `box-sizing:border-box`.
- Phone Chrome aggressive caching — disabled cache headers on CSS/JS, added version query string, service worker purges cache on install.
- Multiple null pointer errors in save functions — replaced result-div writes with toast notifications.
- `sessionEnergy` → `(value_json.r.en / 1000)` in MQTT template.
- `current_lX` HA templates divided by 10.

### Added
- Gateway IP sensor in HA (useful when DHCP lease changes).
- `House Power` / `House Current` HA entities (renamed from Grid Power/Meter Current for clarity).
- `Grid Energy`, `Green Energy`, `Discharge Energy (V2H)` session HA entities.
- `Lifetime Energy` from MID meter for HA Energy Dashboard.
- Time-of-use cost tracking documentation in HA docs (2-tier and 4-tier examples).
- mDNS retry logic (3 attempts) and TXT records for better discovery.
- Clear labels: "Charging Power", "Charging Current", "Session Energy" vs "House Power".

### Changed
- Dashboard tile values rounded to 2 decimals (was showing 2.3520000001 kW).

## [2.0.0] - 2026-04-17

### Added
- **Phase A:**
  - HA native entities for all charger settings (switches, numbers, selects)
  - Auto Lock, Eco Smart Mode, Power Sharing, Phase Switch, Halo LED, Timezone
  - `pollSettings()` merges all config reads into `wallbox/settings` topic
  - Command handlers for all new HA entities (convert HA payloads → BAPI JSON)
  - Slider auto-sends with 300ms debounce (removed "Set" button)
  - Session history browser (last 20 sessions via `r_log`)
  - Factory reset uses toast-style modal instead of browser `confirm()`
  - Weekly session heatmap page (`/sessions`) — day × hour grid, kWh intensity
  - Charger Details card on Info page (manufacturer, model, BLE firmware from GATT)
  - HA diagnostic sensors: charger_name, manufacturer, model, BLE firmware
  - Responsive dashboard tiles (`repeat(auto-fit, minmax(140px, 1fr))`)
  - PWA manifest with inline SVG icon — installable on iOS/Android
  - Minimal service worker
  - Mobile tab scroll fade
  - Home Assistant integration docs (`docs/HOME_ASSISTANT.md`)

- **Phase B (Security):**
  - Web authentication (optional, configurable in NVS)
  - Rate limiting: 1s delay per failed login, 30s lockout after 5 attempts
  - CSRF token protection on POST endpoints
  - Custom 404 page with dark theme
  - `ble_monitor.py` refactored to `WallboxMonitor` importable class

- **Phase C:**
  - Weekly sessions heatmap page

### Changed
- Settings page reorganized into 4 tabs: Schedules, Power, Security, Charger
- Single-panel UI: all editors render into one result area per tab (no duplicate cards)

## [1.0.0] - 2026-04-16

### Initial Release

- **BLE Gateway**: ESP32-S3 with NimBLE, connects to Wallbox BAPI protocol
- **WiFi coexistence**: `updateConnParams`, ping keepalive, smart scan cache
- **MQTT**: Home Assistant auto-discovery with 20+ entities
- **Web UI**: 4-page navigation (Dashboard, Settings, Config, Info)
  - Dashboard: live status, controls (start/stop/lock), current slider
  - Settings: schedules, eco smart, OCPP, auto lock
  - Config: WiFi, MQTT, BLE, web auth, advanced UUIDs
  - Info: gateway stats, raw BAPI tool
- **OTA**: dual partition table with automatic rollback, web upload page
- **Configuration**: NVS persistence, AP captive portal for first-boot setup
- **mDNS**: `wallbox-gw.local` hostname
- **MIT License** with Wallbox trademark disclaimer
- **Confirmed working**: Wallbox Pulsar MAX with u-blox NINA-B22 BLE radio

[2.3.0]: https://github.com/botts7/esp32-wallbox/releases/tag/v2.3.0
[2.2.0]: https://github.com/botts7/esp32-wallbox/releases/tag/v2.2.0
[2.1.2]: https://github.com/botts7/esp32-wallbox/releases/tag/v2.1.2
[2.1.1]: https://github.com/botts7/esp32-wallbox/releases/tag/v2.1.1
[2.1.0]: https://github.com/botts7/esp32-wallbox/releases/tag/v2.1.0
[2.0.1]: https://github.com/botts7/esp32-wallbox/releases/tag/v2.0.1
[2.0.0]: https://github.com/botts7/esp32-wallbox/releases/tag/v2.0.0
[1.0.0]: https://github.com/botts7/esp32-wallbox/releases/tag/v1.0.0
