# Testing the per-device engine on real hardware

The automated tests (`./build.sh test`, `build/obj/DriftSim --hours 3`) prove the
logic on simulated clocks. These steps prove it on your devices. Each one says what
you should hear and what the diagnostic log (Settings › Diagnostics › Show log
folder) should show. Every check has a pass/fail; note the time of anything odd.

Setup for all of them: SSL, Focusrite, Yamaha piano and BlackHole connected and
assigned as you normally use them, 48 kHz, buffer 128, Clock: Auto.

## 0. Build

```bash
./build.sh            # must end with "all passed" twice and "Built: build/Audio Angel.app"
open "build/Audio Angel.app"
```

- [ ] The status bar says "Running at 48000 Hz … Clock: <your interface>".
      The log's `engine_started` shows `clock_ranks` with an interface at rank 0
      and the piano marked `"can_be_clock": false` (it only runs at 44.1 kHz).

## 1. Three-hour soak

Play into every input (mic, piano, Mac audio through BlackHole) and listen on every
output, as in a normal session, for 3 hours. Zoom/OBS running is fine.

- [ ] No dropouts heard. The Dropouts counter stays at 0 (an odd 1 is worth noting,
      not a failure, if you can't hear it).
- [ ] In the log, no `clock_moved`, `device_detached`, `device_silent`,
      `rebuild_scheduled` (other than at launch) during the session.
- [ ] In the last `heartbeat`, for each device in `devices` that isn't the clock:
      `underruns` 0, `overruns` 0, `resyncs` 0, `starts` 1; `fill_ms` within about
      0.5 ms of `target_ms`; `correction_ppm` steady (typically under ±200).
- [ ] `least_headroom_ms` stays above 0.5 ms. If it gets close to 0, jitter on that
      device is higher than allowed for; send the log.

## 2. Unplug and replug each device (while playing)

Do each one separately, about 30 s apart. Keep playing the other sources.

| Unplug | You should hear | Log |
|---|---|---|
| Focusrite (not the clock) | Its channels fade out within ~20 ms. **Everything else carries on without a gap.** | `devices_changed` → `device_detached`; others' `underruns` unchanged |
| Replug it | Its channels fade back in about 1 s after it appears. Nothing else is touched. | `device_attached` with `"reason": "… was plugged in"` |
| Piano | Piano fades out; rest unaffected. | as above |
| Replug piano | Piano back after ~1 s. | `device_attached`, `"can_be_clock": false` |
| **SSL (the clock)** | SSL channels go; **the others pause for about 50–70 ms**, then carry on (the Focusrite takes over the mix). | `clock_moved` from SSL to Focusrite, `old_clock_silent_ms` ≈ 50; or `device_detached` with `"was_clock": true` |
| Replug SSL | SSL rejoins after ~1 s **as a follower**; the clock stays on the Focusrite (no second gap). | `device_attached`, status shows "Clock: Focusrite" |

- [ ] Each row behaves as described.
- [ ] Restart the app afterwards: Clock goes back to Auto's first choice. (The
      SSL may now rank below the Focusrite for a few launches, because it was the
      clock when it went away. That's deliberate, see `clock_ranks`.)

## 3. Change a device's sample rate while playing

Open Audio MIDI Setup and change one device's format while Audio Angel plays.

- [ ] Focusrite 48 → 44.1 kHz: its channels pause briefly (~20 ms) and come back,
      now resampled; nothing else is interrupted. Log: `sample_rate_changed` with
      `"action": "reattach this device only, …"`, then `device_attached` with
      `"rate": 44100, "can_be_clock": false`.
- [ ] Set it back to 48 kHz: same again, and it is `"can_be_clock": true` again.
- [ ] The clock device (SSL) 48 → 44.1 kHz: the mix moves to the Focusrite
      straight away (one short gap, ~20 ms, for the others while their buffers
      refill), and the SSL keeps playing, resampled.
- [ ] With only one device assigned, changing its rate rebuilds (that's the one
      case with nothing to hand the mix to): `rebuild_scheduled` mentions the rate.

## 4. Other apps

- [ ] Start and quit Zoom and OBS while playing. Previously this could restart the
      whole aggregate; now no `device_detached` or gap should appear. If a device
      is briefly reconfigured by the other app, at most that device's channels
      blip (`device_stalled`), and the rest are untouched.

## 5. Sleep / wake

- [ ] Close the lid for a minute and reopen: the engine rebuilds once after wake
      (`rebuild_scheduled` "Mac woke from sleep") and everything plays again.

## What to send back if something fails

The log file of that session, and the time (from the clock in the menu bar) of
what you heard. The `heartbeat` lines either side of that moment show, per
device, whether its callbacks stopped (`max_gap_ms`, `stalls`), whether a buffer
ran dry (`underruns`) or was cut back (`resyncs`), and whether the clock moved.

## Known limits

- A device that is physically unplugged is silent until it's back; nothing can
  play audio from a device that isn't there. Only its own channels are affected.
- When the **clock** device stalls or is unplugged, every other device pauses for
  about 50 ms (the time to be sure it stalled) plus ~15 ms to refill its buffer.
  Choosing a device you don't unplug as the clock avoids even that.
- Devices other than the clock have extra delay: about 8 ms at a 128 buffer, about
  17 ms for a device that only accepts 512. The clock device's own inputs and
  outputs have none.
- The clock never moves back by itself (that would cost another short gap). A
  restart, a settings change or relaunch picks the best device again.
- Settings changes that alter devices, channels, rate, buffer or clock still
  rebuild the engine (a short silence), as before.
