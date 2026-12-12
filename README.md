# PulseLink

**Follow your DAW's MIDI clock with Ableton Link on macOS.**

PulseLink listens to **MIDI beat clock** (24 ppqn) plus Start, Continue, Stop and Song Position Pointer from any MIDI source, such as an IAC bus your DAW sends clock to. It drives an **Ableton Link** session with that tempo, the bar position and **start/stop**. Link-enabled apps and devices then follow a DAW that has no Link support of its own.

```
DAW ──MIDI clock──▶ IAC bus ──▶ PulseLink ──Ableton Link──▶ Link apps (metronome apps, iOS synths, Live, …)
```

It was built to drive a **Soundbrenner Pulse** (through the Soundbrenner app) from **MOTU Digital Performer 11**, and that combination is what it has been tested with. Other DAWs and Link apps should work. The `--monitor` mode below shows exactly what a DAW sends, which is the first step with an untested DAW.

What it does:
- **Tempo** follows the clock, including tempo changes and ramps, with jitter filtering.
- **Start/stop** reaches every Link app that has start/stop sync turned on.
- **Bar position** comes from Song Position Pointer, so Link downbeats land on the DAW's bar lines, also when starting mid-song.
- **Pause/resume** (clock stops and restarts with no transport message, as in DP) resumes from the paused position.
- **Recovery:** the MIDI port and Link peers recover by themselves after they disappear and come back.
- **Timing:** CoreMIDI timestamps are used directly. On a clean clock, Link stays within about ±0.5 ms of the DAW's clock.

There are two ways to run it:
- **PulseLink.app:** a window with a MIDI-source picker, bar length, latency offset and a live log. Open it to start the bridge, and close it to stop.
- **`clocklink`:** the command-line bridge inside the app, with a monitor mode, a Link observer and every tuning option.

---

## Install

1. Download `PulseLink-<version>.zip` from the [Releases](../../releases) page and unzip it. It's a universal build for Apple silicon and Intel, and needs macOS 11 or later.
2. Move **PulseLink.app** to Applications.
3. The app is not notarized by Apple. The first time, **right-click it and choose Open**, then confirm. If macOS still refuses ("damaged" or "can't be opened"), run:
   ```bash
   xattr -dr com.apple.quarantine /Applications/PulseLink.app
   ```
4. When asked, **allow PulseLink to find devices on your local network**. Link needs this.

Or build it yourself (see [Build from source](#build-from-source)).

## Quick start

1. **Create an IAC bus.** In *Audio MIDI Setup ▸ Window ▸ Show MIDI Studio ▸ IAC Driver*, tick "Device is online" and add a bus (for example "Link Clock").
2. **Send MIDI clock from your DAW to that bus**, with clock running from the DAW's internal tempo. MTC isn't needed. In Digital Performer: *Setup ▸ Receive Sync* set to **Internal**, and *Setup ▸ Transmit Sync* set to **Generate MIDI beat clocks** to the IAC bus.
3. **Open PulseLink.** On first launch it asks which MIDI source carries the clock: pick one or type the name of your IAC bus. A name that doesn't exist yet is fine, because PulseLink connects when it appears. Use a bus that carries only PulseLink's clock, not one your other MIDI connections already use. Set **Bar length** in quarter-note beats (4 for 4/4, 3 for 3/4 and 6/8), and click **Apply**.
4. **In your Link app**, turn on **Link** and **Start/Stop Sync**, and set the same time signature. The PulseLink status line should show **1 Link peer** (or one per app).
5. Press play in the DAW.

Run **one bridge per Link session**. Two bridges, or another clock-to-Link tool such as takt4, fight over tempo and phase. The app warns at startup if another `clocklink` is running.

## The app

The window has these parts:

- **MIDI source prompt:** shown on first launch, and whenever the saved source isn't present. Choose a source from the list or type any name (for example a custom IAC bus). **Open Audio MIDI Setup** opens it so you can create the bus, then asks again. Reopen it any time with **Other…** or **Choose MIDI Source…** (⌘,).
- **Settings row:** **MIDI source**, **Bar length (beats)** and **Offset (ms)**. Positive offset means Link is later, negative earlier; use it to line Link apps up with the DAW's audio. **Apply** saves the settings and restarts the bridge.
- **Status line:** MIDI connection, Link transport, and the number of Link peers.
- **Log:** the bridge's own log. The parts worth knowing:
  - `LOCATE`: an SPP from the DAW.
  - `Link PLAY at first clock` / `STOP`: transport changes.
  - `RESUME`: the clock restarted after a pause.
  - `phase correction`: the beat mapping was forced back to the DAW. Expect one at a tempo jump.
  - `Link peers: N`: the number of other Link peers.
- **Closing the window** (or ⌘Q) sends the bridge Ctrl-C, which stops Link transport and leaves the session, then the app quits.
- If the bridge exits on its own, a **Restart bridge** button appears.

Settings are stored per user (`defaults read local.pulselink.app`).

## Command line

The app bundles the bridge as `PulseLink.app/Contents/MacOS/clocklink`. A source build puts it in `build/clocklink`.

| Command | What it does |
|---|---|
| `clocklink --list` | List MIDI sources (name and display name) |
| `clocklink --monitor --port NAME` | Log every clock, transport and SPP message with timestamps. **Use this with a new DAW** |
| `clocklink --port NAME` | Run the bridge |
| `clocklink --watch` | Join Link and print what the session does: tempo, transport, each beat, downbeats |

Options for the bridge:

| Flag | Default | Meaning |
|---|---|---|
| `--port NAME` | `Pulse` | MIDI source: exact match on name or display name, otherwise a substring of the display name |
| `--quantum N` | `4` | Bar length in quarter-note beats (Link quantum): 3 for 3/4 and 6/8, 3.5 for 7/8 |
| `--offset-ms MS` | `0` | Shift all Link timing. Positive is later, negative is earlier |
| `--log-level L` | `info` | `error`, `warn`, `info`, `debug` (one line per beat with phase error and jitter), `trace` |
| `--timeout-ms MS` | `250` | Stop Link when no clock arrives for this long while playing |
| `--phase-tolerance-ms MS` | `1.0` | Minimum phase error before the beat mapping is forced back (widens with clock jitter) |
| `--window N` | `24` | Clocks in the tempo regression window (24 = one beat) |
| `--pause-resume on\|off` | `on` | When the clock restarts after a clock-timeout stop (a DAW pause), resume Link from the paused position |
| `--start-on WHEN` | `first-clock` | `first-clock`: Link starts at the first clock after Start/Continue, which is when the DAW's playback begins. `message`: start at the message and correct on the first clock |
| `--overdue-hold on\|off` | `off` | Hold Link at the next tick when a clock is overdue. Gives smaller corrections at slow-downs, but **upsets the Soundbrenner app on a pause** (see below) |
| `--play-on-beat on\|off` | `off` | Experimental: when play starts mid-beat, report Link "playing" from the next whole beat |

Monitor options: `--all-clocks` prints every clock, and `--monitor-clocks N` sets how many clocks are printed after each transport message.

## How it works

- **Timing source:** CoreMIDI packet timestamps (`mach_absolute_time`) are converted directly to Link's clock, which uses the same host clock. Scheduling delay in the MIDI thread never becomes timing error. If a packet has no timestamp, arrival time is used.
- **Tempo:** a least-squares fit over the last `--window` clocks gives the tempo, and a de-jittered time for the newest clock.
  - **Jitter** is measured from the third difference of the timestamps. That is zero for a steady tempo and for a linear ramp, so it measures noise only.
  - **Steps:** on a clean clock, an interval more than 4% off (and more than 20× the jitter) is followed on that clock. On a jittery clock, a jump needs two deviations in the same direction, so a single late clock is ignored.
  - **Ramps:** three intervals drifting the same way switch to a short window, and the published tempo extrapolates the glide.
  - Tempo hysteresis and phase tolerance widen with the measured jitter. While stopped, tempo is published only after 12 clocks, so peers never see startup blips.
- **Transport:**
  - Start plays from beat 0. Continue plays from the last SPP, or from where it stopped.
  - Play is committed at the first clock after Start or Continue, because some DAWs send Continue tens of milliseconds early. Stop is committed when it arrives.
  - Link start/stop sync is on.
- **Bar alignment:** SPP (sixteenths ÷ 4 = beats) sets the position. On play, `forceBeatAtTime(position, t, quantum)` puts Link's phase where the DAW's bar is. Link shares phase, not absolute beat numbers, so only `beat mod quantum` matters.
- **Phase lock:** every clock *k* after play is beat `position + k/24`. If Link's beat at that clock's time differs by more than the tolerance, the mapping is forced back. If another peer stops the session while the DAW plays, play is re-asserted.
- **Clock loss and pause:** no clock for `--timeout-ms` while playing stops Link. If the clock then restarts without a transport message, Link resumes from the paused position.
- **Recovery:** the MIDI port reconnects by itself when it comes back. Link peers that leave and rejoin get corrected tempo, phase and transport on the next clock. Ctrl-C stops Link transport before leaving the session.

## Tested setups and findings

### Digital Performer 11 → IAC bus (measured with `--monitor`)

| Observation | Measured | What the bridge does about it |
|---|---|---|
| Play message | **Always Continue (0xFB), never Start**, including from bar 1, with an SPP just before it | Continue = play from the SPP. Tools that wait for Start never start |
| Continue → first clock | 31–134 ms | Link starts at the first clock's timestamp |
| Stop | 0xFC, then an SPP of the stop position (rounded to a 16th), then 2–5 already-scheduled clocks | Stop → Link stop. Trailing clocks are used for tempo only |
| Clock while stopped | None | Tempo for a new play comes from the second clock |
| Pause / resume | Pause: the clock just stops, with no message. Resume: the clock just restarts from the paused position | Timeout stop, then resume on the restarted clock |
| Tempo change while playing | Inferred from bridge logs: one long clock interval (between the old and new period) at each change | One phase correction at the change, e.g. about +42 ms for 150→120 BPM |
| Clock quality | Interval spread about 0.001 ms; delivery about 0.1 ms after the timestamp | Tolerances stay at their minimum |

### Soundbrenner app (Pulse)

- With Link and Sync Start/Stop on, a 4/4 time signature and bar length 4, the Pulse follows DP in time, and its accent lands on DP's beat 1.
- **Keep `--overdue-hold` off** (the default). With it on, a DAW pause drives the Link tempo down sharply for about 0.25 s before the stop. After that the Soundbrenner app drifted out of time ("off, on, off") until it was force-quit and reopened. Phase jumps at tempo changes (tens of ms, once) don't upset it.
- **If the Pulse ever drifts** while PulseLink's log shows steady phase, force-quit and reopen the Soundbrenner app before testing anything else, and check the status line shows exactly one peer.

Reports from other DAWs and Link apps are welcome. A `--monitor` log of play, stop, locate and a tempo change is the most useful thing to include.

## Build from source

Requirements: macOS 11+, Xcode command-line tools (`xcode-select --install`), CMake ≥ 3.16 (`brew install cmake`) and git.

```bash
git clone --recurse-submodules https://github.com/mirapool/PulseLink.git
```

```bash
cd PulseLink
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
```

```bash
cmake --build build
```

```bash
ctest --test-dir build --output-on-failure
```

```bash
./app/build_app.sh
```

The build produces these:
- `build/clocklink`: the bridge.
- `build/clocksim`: a test MIDI source.
- `build/test_tempo`: the unit tests.
- `build/PulseLink.app`: the app, built for the same architectures as `clocklink`.

Notes:
- **Link SDK:** Ableton Link (tested: **Link-4.1.1**) is the `third_party/link` git submodule, and it needs its own `asio-standalone` submodule. If you cloned without `--recurse-submodules`, run `git submodule update --init --recursive`. To use a checkout elsewhere, configure with `-DLINK_DIR=/path/to/link`.
- **Universal build:** configure with `-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0` in a separate build folder, then run `./app/build_app.sh <that folder>`.
- **If `cmake -S . -B build` hangs:** CMake probes every directory in `PATH`, and a `PATH` entry on a sleeping or unmounted external volume can block it. Run it with a clean `PATH`: `env PATH=/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin cmake -S . -B build`.
- **Releases:** pushing a tag `v*` runs `.github/workflows/release.yml`. It builds and tests a universal app and attaches `PulseLink-<tag>.zip` to a GitHub Release.

## Testing without a DAW

`build/clocksim` creates a virtual MIDI source and plays a script against the bridge:
- **Default script:** Start, Stop, SPP, Continue, a tempo jump, a clock drop without Stop, and a restart without Continue.
- **`--dp`:** replays Digital Performer's measured pattern: Continue with no Start, the gap before the first clock, trailing clocks after Stop, and tempo moves during play.

```bash
./build/clocklink --port clocksim --log-level debug
```

```bash
./build/clocksim --dp
```

`./build/clocklink --watch` in another terminal shows what the Link session does: each beat, and the downbeats.

A checklist for a real DAW (run the bridge with `--log-level debug`):

| Test | Do | Pass when |
|---|---|---|
| Start from top | Locate to bar 1, press play | `Link PLAY at first clock … bar 1 beat 1.000`, and the Link app's accent is on bar 1 |
| Start mid-song | Locate to e.g. bar 17 beat 3, play | `LOCATE … bar 17 beat 3.000`, and accents still fall on the DAW's bar lines |
| Stop / locate | Stop, move the playhead, play | `STOP`, each move logs `LOCATE`, play starts from the last one |
| Tempo change | Play across a tempo step and a ramp | One or two `phase correction` lines at a step, few at a ramp, phase error back under 1 ms |
| Pause / resume | Pause, wait, resume | `STOP (clock timeout)`, then `RESUME … Link PLAY at first clock`, back in time |
| Clock loss / port recovery | Disable the IAC bus while playing, then re-enable | Link stops within about 250 ms; `MIDI connected` when the bus returns |
| Latency trim | Compare the DAW's click with the Link app | Adjust **Offset (ms)** until they coincide |

## Licence

PulseLink is free software, licensed under the **GNU General Public License v2.0 or later** (see [LICENSE](LICENSE)). It uses the [Ableton Link SDK](https://github.com/Ableton/link), which is available under GPLv2 or a separate proprietary licence from Ableton. Binaries of PulseLink are distributed under the GPL with full source here.

PulseLink is not affiliated with or endorsed by Ableton, MOTU or Soundbrenner. Ableton Link, Digital Performer and Soundbrenner Pulse are trademarks of their respective owners.
