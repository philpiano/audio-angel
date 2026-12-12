<img width="100" height="100" alt="Logo" src="https://github.com/user-attachments/assets/c46f847e-2a5d-4c9e-955e-f3a88d50e523" />

# Audio Angel v1.1

![Audio Angel's main window: four input strips (Vocal Mic, Yamaha Piano, Mac / iPad, Zoom) and two output strips (Teacher, Student)](docs/screenshot.png)

<sub>The main window on the author's lesson rig: a Focusrite interface, a Yamaha digital
piano, browser/iPad sound and the Zoom call, sent to the teacher's headphones and to
the student. Rendered by the app itself (`--snapshot --demo`) with every device
switched on.</sub>

A small Mac app that routes audio for lessons over Zoom. It gathers your **mic**
(USB interface), your **piano** (Yamaha USB), **browser music** and **the Zoom
call** into input strips, and sends each of them wherever you choose: **to Zoom**,
to your **headphones**, or anything else.

```
   INPUT ↓                                         ┃ OUTPUT ↑
   Mic      Piano     Mac/iPad   Zoom              ┃ Teacher    Student
   source   source    source     source            ┃ ← sends    ← sends
   effects  effects   effects    effects           ┃
   fader    fader     fader      fader             ┃ fader      fader
   sends:   sends:    sends:     sends:            ┃ device:    device:
   Teacher  Teacher   Teacher    Teacher           ┃ headphones BlackHole 2ch → Zoom
   Student  Student   Student    —                 ┃
```

Created by Philip Warda with the instrumental help of Claude Opus 5.0.

**Why it exists.** Teaching piano over Zoom means juggling a mic, a digital piano,
backing tracks in the browser and the call itself, and macOS has no way to mix them
and hand the result to Zoom. Audio Angel is that missing mixing desk: low latency,
built to stay up for a whole lesson, and simple enough to set once and forget.

**Requirements:** macOS 13 Ventura or later, the free
[BlackHole](https://github.com/ExistentialAudio/BlackHole) loopback driver, and
Apple's Command Line Tools to build it (no Xcode needed).

---

## First time

**1. Install the loopback devices.** macOS can't hand one app's sound to another by
itself, so we use BlackHole (free, open source): three virtual "cables".

```bash
brew install blackhole-2ch blackhole-16ch blackhole-64ch
```

Then log out and back in (or restart) so macOS picks them up. The number in each
name is its channel count; Audio Angel only uses channels 1+2 of each, so to us
they are just three separate cables.

**2. Get the code and build the app.** Only Apple's Command Line Tools are needed,
not Xcode (`xcode-select --install` if you don't have them).

```bash
git clone https://github.com/philpiano/audio-angel.git
cd audio-angel
./build.sh
```

That runs the audio engine's tests, then makes `build/Audio Angel.app`. Drag it to
Applications if you like.

**3. Open it** and allow microphone access when macOS asks. Without that, every
input is silent. macOS treats all audio inputs as "microphone", the loopbacks too.
The builds are signed ad hoc, so macOS may ask again after a rebuild.

---

## The three cables

| Device          | Who writes into it                 | Who listens              | Strip in Audio Angel  |
|-----------------|------------------------------------|--------------------------|-----------------------|
| BlackHole 2ch   | Audio Angel                        | Zoom (as its microphone) | output **Student**    |
| BlackHole 16ch  | Zoom (as its speaker)              | Audio Angel              | input **Zoom**        |
| BlackHole 64ch  | The Mac (set as the system output) | Audio Angel              | input **Mac / Browser** |

**In Zoom › Settings › Audio**
- Microphone: **BlackHole 2ch**
- Speaker: **BlackHole 16ch**
- Turn on **Original sound for musicians** in the settings, and in the meeting.
  Otherwise Zoom's noise suppression chews up the piano.
- Untick **Automatically adjust microphone volume**.

**The Mac's output** goes to **BlackHole 64ch** (Settings › "Send Mac sound to…").
From then on, anything the Mac plays (Chrome, YouTube, Spotify) arrives in the
**Mac / Browser** input.

**iPad sound** reaches the Mac only through the app that captures the iPad (OBS).
In OBS set **Settings › Audio › Advanced › Monitoring Device** to **BlackHole
64ch** and the iPad source's monitoring to **Monitor and Output**; it then arrives
in the same **Mac / Browser** input.

Never send the **Zoom** input to the output that feeds Zoom: your student would
hear themselves.

---

## Using it

Every strip reads top to bottom, the way sound flows.

**Input strips**
- **Source:** the device and its channels (mono, or a stereo pair).
- **Effects**, in signal order, each on by default:
  - **Low-cut:** removes rumble below 80 Hz (12 dB/octave), the standard
    mixing-desk low-cut. It slightly softens the piano's lowest octave; turn it off
    on the Piano strip if you miss that weight.
  - **Compressor:** a gentle leveller (2:1 above −24 dBFS, soft knee, +2 dB
    make-up). Normal speech is left about where it was, shouts come down, whispers
    come up 2 dB. Its light turns yellow while it's working.
  - **Limiter:** a safety net at −1 dBFS. Silent until a peak would overload; its
    light turns orange while it's catching one.
- **Fader** with its meter, the **level** in dB and **M** (mute). Click the dB box
  to type an exact level (`-6`, `+3.5`, `-inf`); right-click for +5 / 0 / −5 dB.
- **Send:** one button per output. Click to send this input there; the knob beside
  it sets how much (drag up or down, double-click for 0 dB). A send that would feed
  a loopback back into itself is blocked and shows ⚠.

**Output strips**
- **Source:** the name inputs send to. It's the first word of the output's name
  ("Teacher Headphones" → **Teacher**); double-click to rename it. Green when
  something is being sent here; hover to see what.
- **Fader**, **level**, **M**, then **Output:** the device it plays on.

**Everywhere**
- The dot next to a strip's name: green = connected, orange = device unplugged (it
  reconnects on its own), red = that device doesn't have those channels.
- **⋯** on a strip moves it left or right, or removes it.
- The window opens six strips wide and exactly as tall as the strips. Closing it
  **doesn't stop the audio**; the waveform icon in the menu bar reopens it or quits.
- Everything is saved automatically.

**The status bar**
- **≈ ms:** the delay through Audio Angel. Zoom adds its own on top.
- **⚠** next to the status: something needs attention, usually a device that isn't
  connected. Click it to read what.
- **ⓘ**: good to know, nothing to do. For example, the Yamaha's USB audio only runs
  at 44.1 kHz, so Audio Angel resamples it to 48 kHz.
- **Dropouts:** audible hiccups: a device that missed its deadline, a channel whose
  device stopped delivering audio for a moment, or the clock moving to another
  device. An odd one is harmless; if it climbs while you play, raise the buffer
  size. The first two seconds after a device starts aren't counted.
- **Clipped:** times an output went over full scale and the final safety stage
  caught it — usually two loud sources adding up. Turn that output down a little.
- Click a counter to clear it; **↻** restarts the engine and clears both.
- **⚙ Settings** (⌘,): sample rate (**keep 48 kHz**, what Zoom uses), buffer size
  (**128** is a good start), the clock device, and the setup checklist. An orange
  dot on the gear means something in the checklist needs attention.

---

## How it works

**Every device on its own clock, like an analog desk.** Each device you've
assigned runs its own audio callback at its own pace. One of them is the
*clock*: its callback runs the mix, and reads and writes its own inputs and
outputs directly, with nothing added. Every other device is joined to the mix by
a small buffer in each direction with a resampler on it (libsamplerate,
`Sources/SampleRate`). A slow control loop watches how full each buffer is and
nudges that resampler by a few parts per million, so it follows the tiny speed
difference between two "48 kHz" devices continuously, and converts real rate
differences (the piano's 44.1 kHz) properly. Nothing is ever dropped, repeated or
resynchronised to stay in time. The price: about 8 ms of extra delay on devices
other than the clock at a 128 buffer (about 17 ms for one stuck at 512).

**Trouble stays where it starts.** A device that stalls, is unplugged or changes
rate only silences its own channels (with a short fade) and comes back on its own.
If the clock device itself stalls for 50 ms, the best healthy device takes over
the mix from inside the audio threads: the other devices lose about 66 ms, and
nothing restarts. **Auto** picks the clock: the device chosen in Settings if any,
else an interface, then built-in audio, then a virtual device like BlackHole,
Bluetooth last; a device that has recently let the mix down is trusted less (this
fades over a few launches). Only a device that runs at the mix rate can be the
clock. It never moves back by itself (that would cost another short gap); the
next restart or settings change picks the best device again.

**The audio threads are plain C** (`Sources/RouterCore`). They never allocate
memory, take a lock, log or call into Swift. Each input runs low-cut →
compressor → fader → limiter; none of it adds latency, and every effect is
crossfaded when switched so nothing clicks. The UI changes levels through
lock-free atomics, smoothed over ~10 ms. A soft safety stage on every output means
nothing leaves the app above full scale.

**The rest is Swift / SwiftUI** (`Sources/AudioAngel`):

| File                    | What it does |
|-------------------------|--------------|
| `EngineController.swift`| Starts each device, maps strips to channels, ranks the clock candidates, and handles devices coming and going one at a time (below). |
| `RouterModel.swift`     | App state, saving, meters at 30 fps. |
| `Mixer.swift`           | The strips: sources, effects, faders, sends, outputs. |
| `Views.swift`           | The window, status bar, and Settings. |
| `RouterConfig.swift`    | Strips and sends as saved, and the first-launch layout guessed from device names. |
| `CoreAudioUtils.swift`  | Typed wrappers for the Core Audio property API. |
| `Diagnostics.swift`     | Command-line checks (below). |

### Built to stay up

- **Plug and unplug freely.** Unplugging a device silences only its channels; plug
  it back in and it rejoins after about a second, without anything else stopping.
  Only a device that comes back with a different number of channels rebuilds.
- **If another app changes the sample rate** of a device in use, Audio Angel
  doesn't fight it: it resamples that device at its new rate, again without
  touching the others. (If no device is left at the mix rate, it rebuilds.)
- **Watchdogs:** a device that stops calling back for 2 seconds while the rest play
  is restarted on its own. Only if no device at all can run the mix for 5 seconds
  does the engine rebuild.
- **Settings changes** that alter which devices, channels, rate, buffer or clock are
  used rebuild the engine, with a short silence.
- **Sleep/wake:** it rebuilds after waking, once USB devices are back.
- **If a build fails**, it retries with backoff (2, 4, 8, 15 s…) and says why.
- **App Nap is disabled** while it runs, so macOS never throttles the audio.
- Nothing is added to your Sound settings: there is no aggregate device any more.

---

## Diagnostic log

If the sound ever stops, Audio Angel has recorded why. Every launch writes one log
file, **`logs/audio-angel-<date>_<time>.jsonl`** in this project folder (or
`~/Library/Logs/Audio Angel/` if the app lives somewhere else). Settings ›
Diagnostics › **Show log folder** opens it. The newest 60 sessions are kept; the
folder is ignored by git.

It's [JSON Lines](https://jsonlines.org): one event per line, readable in any text
editor and easy to analyse. Every line has `t` (time, to the millisecond), `s`
(seconds since launch) and `ev` (what happened). The events that explain a gap:

| Event | What it records |
|---|---|
| `rebuild_scheduled` | The engine decided to restart, and **the exact trigger** (a device vanished, a sample rate changed, the watchdog, a setting, the ↻ button…) |
| `sample_rate_changed`, `device_alive_changed`, `devices_changed` | Each notification the engine acted on or ignored, with the values it saw and its decision |
| `hal_property` | Every raw change Core Audio reported on the devices in use, whether or not it caused anything |
| `audio_stopped` / `audio_resumed` | When sound stopped, why, and **how long it was silent**, measured on the audio thread's own clock |
| `set_device_rate`, `engine_started` (with the clock ranking), `rebuild_failed` | Each step of a restart and how long it took |
| `device_detached`, `device_attached`, `device_silent` | One device leaving or (re)joining, and why, while the rest kept playing |
| `device_attach_retry`, `device_attach_gave_up` | A device that couldn't be restarted, tried again a second later (up to 3 times) |
| `clock_moved`, `device_stalled`, `clock_ranks` | The clock moving to another device (from, to, how long the old one had been silent), any device pausing for more than 50 ms, and the updated clock preference |
| `heartbeat` (every 2 s) | Mixes on time, the longest gap between them, each strip's peak level and any stretch of exact digital silence, clips, dropouts, and per device: callbacks, stalls, longest gap, and for each of its buffers the fill level against target, the ppm of correction, the least headroom left, underruns, overruns and restarts |
| `overload`, `watchdog_no_callbacks` | Missed audio deadlines and stalls |
| `config`, `devices`, `session_start` | Your settings, every device with its rates and latencies, the Mac, other running apps, sleep/wake |

The log holds device names and timings, never audio. Nothing is written from the
audio thread, so recording can't cause a dropout.

---

## Checks

```bash
./build.sh test                                               # engine tests + short drift simulation (no hardware)
build/obj/DriftSim --hours 3                                  # the drift simulation as a 3-hour soak (~30 min of CPU)
# and on your own devices: docs/TESTING.md (soak, unplug/replug, rate changes)
"build/Audio Angel.app/Contents/MacOS/AudioAngel" --list-devices
"build/Audio Angel.app/Contents/MacOS/AudioAngel" --probe      # silent run on the speakers
"build/Audio Angel.app/Contents/MacOS/AudioAngel" --probe --log DIR  # and check the log explains a forced restart
"build/Audio Angel.app/Contents/MacOS/AudioAngel" --snapshot out.png           # the window, as a picture
"build/Audio Angel.app/Contents/MacOS/AudioAngel" --snapshot-settings out.png  # the Settings window
```

The engine tests cover routing, mixing, gain, mute, meters, garbage input, bad
channel maps, and each effect against its specification (the low-cut's −3 dB point,
the compressor's curve, the limiter's ceiling, switching without clicks); and with
several simulated devices: mixing across them, the clock stalling and another
taking over, a device detached, re-attached or just going silent without the
others noticing, and a 44.1 kHz device never taking over a 48 kHz mix.

`DriftSim` simulates devices on deliberately wrong clocks (up to ±100 ppm apart),
at 44.1 and 48 kHz, with different buffer sizes and callback jitter, plus a device
vanishing and the clock device stalling, and runs a sine through the buffers and
through the whole engine. It checks every sample: the output must stay a clean,
continuous sine (one dropped or repeated sample is caught), with no underruns or
overruns, the resampling ratio locked to the true clock ratio, and the buffers on
target.

`--probe` builds a real engine on the built-in speakers (output only: silent, and no
microphone prompt). It checks that callbacks arrive at the right rate, rebuilds at a
new buffer size, confirms the engine stays still when nothing changes, and confirms
nothing is left behind. With `--log DIR` it also records a diagnostic log, changes
the speakers' sample rate behind the engine's back (and restores it), and checks
that the log attributes the resulting restart to the rate change and measures the
silence.

## Limits and next steps

- macOS 13 or later, up to 8 inputs and 8 outputs, mono or stereo.
- BlackHole's device names are fixed (2ch / 16ch / 64ch). A later version could
  ship its own virtual devices named "Audio Angel → Zoom" and so on. That's a
  Core Audio driver (AudioServerPlugIn), deliberately not in this version.
- A dedicated iPad input would mean capturing the iPad directly; it may compete
  with OBS for the device, so it needs testing outside a lesson first.

Hey, Philip here. I'm just writing a few words so Github registers me as an actual Author :p 

## Licence

MIT: use it, change it, share it, including commercially. Just keep the copyright
notice. See [LICENSE](LICENSE).

BlackHole, which Audio Angel relies on but does not include, is a separate project
with its own licence (GPL-3.0).
