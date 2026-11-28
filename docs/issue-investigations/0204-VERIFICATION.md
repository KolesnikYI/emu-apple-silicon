# E-MU 0204 USB stereo bring-up

## Scope and status

Recorded on 2026-11-28 using version `0.2.0`, worktree `0269500-dirty`.
Initial support uses two input and two output channels,
matching the existing HAL and engine format. Independent headphone outputs 3/4
and headphone-source controls are not exposed.

The two-part driver is installed from this checkout. Its stereo playback was
confirmed by the owner, and non-silent recording through Core Audio passed at
48 kHz. Forty restarts and the fault-recovery suite passed. All six clock rates
were set and verified by read-back. The identity is marked `verified = true`
for this exercised stereo support. Independent analog loopback, measured signal
quality and physical lifecycle qualification remain open; this flag does not
certify every sample rate acoustically.

The resident HAL uses ABI 2. Updating the engine retained the Core Audio PID
13107 and HAL host PID 13118; the engine changed from PID 13083 to 15020. The
HAL executable SHA-256 is
`9249d7f2dfc69de7cbda58c1505498f5f2c30faee789c7e4494fe17e2f0d0636`;
the reloaded engine SHA-256 is
`3d28ca202e94b866088eaf4de10d1da6e9b064a8d9b522617f74d8dc33dd00f7`.

## Hardware and topology

- Device: E-MU 0204 USB, VID:PID `041e:3f19`, `bcdDevice = 0x0100`.
- Host: Apple Silicon, macOS 26.1 (25B78), logged-in user session.
- Configuration: 1,360 bytes, three interfaces, 28 alternate settings including
  two zero-bandwidth settings, 500 mA.
- Clock: interface 0, extension unit 12 (`0xe301`), controls `0x07`.
- Playback: interface 1, OUT `0x01`, explicit feedback IN `0x81`.
- Capture: interface 2, IN `0x82`. No MIDI-streaming interface.
- Audio: packed 24-bit samples, three bytes per channel. Stereo uses six bytes
  per sample frame in both directions.

The [raw configuration](../../captures/descriptors/0204-usb-config.bin) and
[parsed topology](../../captures/descriptors/0204-usb-topology.txt) are retained.

| Rate | Stereo duplex interval | Four-output alternatives |
| --- | --- | --- |
| 44.1 / 48 kHz | 1 ms preferred; 0.5 ms also available | 1 ms and 0.5 ms |
| 88.2 / 96 kHz | 1 ms preferred; 0.5 ms also available | 0.5 ms only |
| 176.4 / 192 kHz | 0.5 ms | None |

Four-output support would require separate input/output frame geometry and
compatible paired alternate settings, plus changes to the HAL and shared ABI.
The current stereo selector already chooses matching intervals in both
directions. Descriptors do not establish audible quality at any rate.

## Completed checks

Commands run during bring-up:

```sh
EMU_PRODUCT=3f19 build/bin/emu-probe descriptors captures/descriptors/0204-usb-config.bin
EMU_PRODUCT=3f19 build/bin/emu-probe clock
EMU_PRODUCT=3f19 build/bin/emu-probe clock-support
EMU_PRODUCT=3f19 build/bin/emu-probe clock-sweep
EMU_PRODUCT=3f19 build/bin/emu-probe play 48000 6000 440 0
make test
make test-split  # successful rerun outside the command sandbox
make MODE=two-part
make MODE=two-part test-build
make MODE=two-part install
make engine-status
EMU_DEVICE=3F19 build/bin/hal-check
EMU_DEVICE=3F19 make test-device
EMU_DEVICE=3F19 build/bin/hal-record 10 build/0204-input-48000.wav
make reload
python3 captures/qualification/2026-11-28-0204/silent-matrix.py --device 3F19
EMU_DEVICE=3F19 build/bin/hal-check reset
```

The [retained logs](../../captures/qualification/2026-11-28-0204/) cover clock
reads, the clock sweep, raw duplex and the split-engine rerun; the parsed
descriptor output is retained with its fixture.

| Check | Result |
| --- | --- |
| Current clock | Code 1, 48 kHz |
| Rate-support control | First byte `0x3f`, all six rates advertised |
| Clock sweep | 6/6 SET_CUR → GET_CUR checks passed; restored 48 kHz |
| Raw USB duplex, 48 kHz, 6 seconds, amplitude 0 | STABLE |
| Duplex counts after 2-second settling | 191,232 capture and playback frames; tracking error 0 ppm |
| USB capture/playback errors, short writes, resyncs | All zero |

The silent raw probe demonstrates packet transport and clock tracking. It does
not test the installed HAL, the engine's production playback binding path,
analog signals, channel routing, or listening quality.

Hardware-free validation passed: 79 Rust tests, 15 analyzer checks, USB request
ownership/startup regressions, HAL surface checks including 0204 discovery and
stereo formats, and the split engine's shared-memory and two-process phases.
The launchd phases required execution outside the command sandbox; bootstrap
was denied inside it. The successful rerun is retained in `test-split.log`.

## Installed Core Audio checks at 48 kHz

| Check | Result |
| --- | --- |
| HAL surface | E-MU 0204 USB, two inputs, two outputs, 48 kHz, input mode on |
| Audible playback | Owner reported sound after installation |
| Ordinary silent restarts | 20/20 passed |
| One-shot stale-start recovery | 20/20 passed |
| Transient fault | Stream rebuilt and frame binding resumed |
| Persistent fault | Engine stopped and reported the device dead after bounded recovery attempts |
| Clear fault and reopen | Device alive, streaming and binding frames again |
| Cleanup | Transport idle, zero IO clients, fault cleared |
| Input recording | 479,744 frames in 9.995 s at 48 kHz, zero render errors |
| Recorded levels, inputs 1 / 2 | Peaks −40.7 / −7.3 dBFS; no clipped samples |
| Engine reload | Core Audio and resident HAL PIDs unchanged |

Logs are retained as `engine-installed.log`, `hal-installed.log`,
`hal-test-device-48000.log`, `hal-record-48000.log`, `record-wav-summary.json`
and `engine-reload.log` under the qualification directory. The input tool saw
49 all-zero frames in the recording. It writes a 16-bit WAV
for listening; the device transport remains packed 24-bit and the HAL format
is Float32. The stronger signal on input 2 demonstrates capture with the
owner's connected source; it does not independently establish channel routing
or measure the converter's noise and distortion.

## Silent rate and buffer matrix

All ten cases passed through the installed two-part driver after the engine
reload. Each stream ran for ten seconds, with a four-second measurement window
after two seconds of settling. Capture stayed enabled in every case.

| Rates / transition | Buffer, frames | Result |
| --- | --- | --- |
| 44.1, 48, 88.2, 96, 176.4 and 192 kHz | 512 | 6/6 passed |
| 48 kHz after 176.4 kHz; 48 kHz after 192 kHz | 512 | 2/2 passed |
| 48 and 96 kHz | 128 | 2/2 passed |

The orchestrator checks actual rate/buffer read-back, engine liveness, capture
and playback progress, and equality of written and bound frame deltas. No
USB errors, short playback packets, unmapped or dropped frames, binding races,
input/output underruns, input overruns, empty capture intervals, timestamp
resets or schedule rebuilds accumulated in the measurement windows. Historical
counters retained from the earlier fault test were treated as a baseline;
the verdict requires zero growth during normal streaming. In particular,
`framesDropped = 630272` was already present before the engine reload: Core
Audio wrote frames while the persistent-fault test intentionally held the
engine stopped. This count did not increase during the rate/buffer matrix;
the final engine's pump drop/discard counters were zero.
After preserving the results, the intentional-fault diagnostic counters were
reset. `hal-after-reset.log` confirms zero dropped frames and USB errors, no
armed fault, an alive device and zero IO clients.

The [orchestration script](../../captures/qualification/2026-11-28-0204/silent-matrix.py),
[summary](../../captures/qualification/2026-11-28-0204/matrix/summary.json) and
per-case snapshots are retained for review. The final unmodified stream read
back 48 kHz / 512 frames. The final device was alive and idle, with zero IO
clients and no armed fault. Input mode, volume and mute matched their initial
values. The saved system default selections are discussed below separately.

These silent checks do not analyze sample values. In particular, passing the
high-rate cases and return-to-48-kHz cases does not establish waveform quality
or rule out the corruption modes described in `FINDINGS.md`.

## Remaining hardware checks

Qualify waveform continuity and channel routing with an analog loopback or a
separate capture interface. Repeat high-rate measurements and retain the first
48 kHz stream after high-rate use: the family has known sample-corruption
failure modes that do not show in USB error counters. Test unplug/replug,
sleep/wake, concurrent interfaces and longer real audio sessions separately.
The final system input remained the built-in microphone. Output and sound
effects were set to the 0204; these differ from the initial saved built-in
speaker selections. The owner confirmed manually selecting the 0204 during
testing. The commands used here do not set system defaults, and the owner's
new selections were left intact.

## Four-output software checkpoint: ABI 3

On 2026-11-28 the four-output implementation reached a hardware-free checkpoint
on top of `9a97ced`, with uncommitted changes. It publishes two capture channels
at every rate, four playback channels through 96 kHz and two above it. The
0204-only `emuH` property selects Main 1/2 or Aux 3/4 while idle. High rates use
Main and retain the desired Aux setting for the next lower-rate session.

**ABI 3 has not been installed or tested on the physical 0204.** All hardware
results above, including the silent rate matrix, still qualify the stereo ABI 2
driver. The checks below use fake USB interfaces or a fake transport in a real
second process; they do not establish physical headphone routing or audio quality.

| Check | Result |
| --- | --- |
| Full `make test` | PASS: 84 Rust tests, 15 analyser checks, USB/HAL/routing regressions, all split phases |
| Loopback callback routing | 64 checks passed: 2/4 OUT, Main/Aux, unused-channel silence, signal end, negative sample time and buffer canaries |
| Descriptor-driven USB selection | All three models, six rates, playback-only and duplex; 0204 quad at 88.2/96 kHz selects matching interval 3 |
| HAL surface | Formats and channel counts, idle/busy/invalid headphone setters, exact 4↔2 and effective Main/Aux notifications |
| Two-process split test | Shared store 2/4, real engine boundary, ABI mismatch and absent service; no skipped phase |
| C regressions and split with ASan/UBSan | PASS, no sanitizer findings |
| Two-part build and `test-build` | PASS |
| One-part release build | PASS, without installation |

The split tests inspect the packed auxiliary samples separately from stereo
capture, and observe Main/Aux at the fake transport after XPC delivery. They
cover 48→96→192→48 kHz, autonomous transport failure, engine replacement and
refusal of invalid model/rate/channel/source combinations before starting the
transport. The fake transport's `feedbackPackets` and `feedbackErrors` are
test-only counts of checked quad patterns, not USB feedback measurements.

Review and tests also closed two session-lifecycle gaps. Any unconfirmed Stop
now retires its shared region before a new session can change the playback
stride; the pump holds its session's validated stride. An inventory grace timer
now applies only to the connection epoch that scheduled it. Previously, a timer
from an earlier outage could withdraw devices during a later short reconnect,
resetting the saved Aux choice and volume. A deterministic regression delivers
that stale callback during a new outage and verifies retention and subsequent
sample delivery. Another regression leaves the old transport running after a
refused Stop and verifies a fresh region for the next stereo session.

Exact commands, source hashes and logs are in the
[offline checkpoint manifest](../../captures/qualification/2026-11-28-0204/quad-offline/summary.json),
[full suite](../../captures/qualification/2026-11-28-0204/quad-offline/test.log) and
[sanitizer suite](../../captures/qualification/2026-11-28-0204/quad-offline/c-sanitize.log).
Builds used separate `build/0204-*` directories. No install, reload or hardware
stream was initiated. The final live snapshot still reports ABI 2, engine PID
15020, HAL PID 13118 and active playback.

The next checkpoint requires stopping audio and installing HAL and engine
together with `make MODE=two-part` and `make MODE=two-part install`, then checking
the loaded ABI before the idle-device and physical routing tests. An engine-only
reload is insufficient while the resident HAL remains ABI 2. The analog,
high-rate waveform and physical lifecycle checks listed above remain open.

## Repository follow-up after 9d86048

A subsequent software-only pass fixed three remaining issues:

- Capture-visibility changes notified slot zero even when a different device
  changed input mode or sample rate. Notifications now name the changed device.
  The HAL surface regression checks a 0404 in slot 1 and a 0204 in slot 2,
  including immediate rate-policy changes and host-driven configuration changes.
- `hal-loopback` left rate/buffer changes behind on normal and error exits.
  It now saves both playback and external-capture settings before changing either,
  stops streams before restoring them, verifies buffer read-back and reports
  restoration failures. Sweep keeps both endpoints at the same nominal rate.
  Stream/priming failures propagate to the command's exit status. Restoration
  covers ordinary command returns, not forced process termination.
- `emu-probe headphones` skipped restoration after a failed SET completion,
  although the device might already have applied it. It now attempts the same
  restoration of the known original source used after a read-back mismatch.

The new hardware-free `test-loopback-settings` and `test-headphone-control`
regressions exercise the real command code with fake Core Audio/USB interfaces:
69 and 83 checks passed. They cover accepted-but-unapplied requests, setup/start
failures, partial rollback and failures during restoration. A rate-only case
also tests an implicit buffer resize and the restoration order rate→buffer.
The HAL and headphone regressions both fail against the pre-fix code in
`9d86048`, confirming that they detect the original defects.

Final validation passed:

```sh
make MODE=two-part BUILD=build/0204-followup all test-build test
make MODE=one-part BUILD=build/0204-followup-release
make test-regression SANITIZE='-fsanitize=address,undefined -g' BUILD=build/0204-followup-sanitize
```

The full suite includes all four real-process split phases, without skips.
The C sanitizer suite found no errors. Logs and source hashes are retained
locally under `build/0204-followup-logs/`. No installed driver or physical USB
device was used, and the shared ABI remains 3. The hardware qualification
results and open physical checks above are unchanged.
