# Adding another E-MU device

The CA0189-based E-MU interfaces share much of their USB protocol, but their
descriptors determine which rates, channel layouts, endpoints and controls are
available. The Tracker Pre and 0404 USB have been verified on hardware; the
0202 USB has community test reports. The 0204 USB has stereo playback and
recording verified at 48 kHz through the installed two-part driver, including
40 startup checks, fault recovery and reopening. Clock control passed at all
six rates. Analog loopback, channel mapping, measured analog quality and
listening checks at other rates remain unqualified. These hardware results
cover the initial stereo ABI 2 driver. The current ABI 3 implementation adds
four outputs through 96 kHz and Main/Aux headphone routing; it has passed
hardware-free tests but has not yet been installed or tested on the 0204. See the
[0204 verification report](issue-investigations/0204-VERIFICATION.md).

Read [FINDINGS.md](FINDINGS.md) before experimenting with clocking or alternate
settings, and use the [two-part development driver](SPLIT-DRIVER.md) for
deployment and hardware testing.

## 1. Identify and select the unit

```sh
make tools
ioreg -p IOUSB -w0 | rg -i 'e-mu|0x041e'
```

`shared/device.h` contains the supported product identities. The known IDs are
`3f0a` (Tracker Pre), `3f02` (0202 USB), `3f04` (0404 USB), and `3f19` (0204
USB), all with vendor ID `041e`. A new identity belongs in that table, with
`verified` kept false until the driver has actually been exercised against the
hardware. The USB topology belongs in descriptors and their tests, rather than
a per-model hard-coded endpoint table.

The audio plug-in already publishes multiple devices, up to `EMU_MAX_DEVICES`
(currently four), with a separate engine and serial-based UID for each unit.
Select the device explicitly during bring-up. Raw USB tools use a hexadecimal
product ID:

```sh
EMU_PRODUCT=3f19 build/bin/emu-probe descriptors
```

Core Audio tools select by UID or serial substring:

```sh
EMU_DEVICE=3F19 build/bin/hal-check
```

The restart and recovery tests require a unique match. With two units of the
same model, build the listing tool with `make build/bin/hal-stream`, list them
with `build/bin/hal-stream --list` and use a unique serial substring or the full
UID for `EMU_DEVICE`. `EMU_PRODUCT` selects a model, not an individual
serial-numbered unit.

## 2. Capture and inspect the descriptors

```sh
EMU_PRODUCT=3f19 build/bin/emu-probe descriptors captures/descriptors/0204-usb-config.bin
```

Retain both the printed topology and raw `.bin`. The tool saves the raw bytes
even if parsing fails. A descriptor fixture makes future parser changes
testable without the hardware.

Compare the result against the existing Tracker Pre and 0404 fixtures. Check:

- **Interface class and subclass.** An audio-class interface does not by itself
  prove that the whole device works with Apple's class driver. The existing
  transport also handles E-MU's vendor-class audio interfaces. MIDI-streaming
  interfaces must be distinguished from audio-streaming interfaces.
- **Clock extension unit.** The existing units expose code `0xe301`. Its unit
  ID is read from the descriptors; a different ID is acceptable. A missing
  clock extension unit needs investigation before sending clock controls.
- **Channel count and sample format.** Capture uses two channels;
  `emu_output_channels()` in `shared/device.h` selects the playback channel
  count by model and rate. The 0204 uses four outputs through 96 kHz and two
  at 176.4/192 kHz; the other models use stereo. Confirm the matching alternate
  settings for each direction and rate, including subframe size and bit
  resolution. Four-channel alternatives cannot be sent stereo packets.
- **Alternate settings, endpoints and intervals.** Record which settings use
  `bInterval` 3 or 4, their maximum packet sizes, and the rates they advertise.
  These feed scheduling and packet sizing.

The captured [0204 configuration](../captures/descriptors/0204-usb-config.bin)
contains 1,360 bytes and 28 alternate settings, including the two inactive
settings. It advertises packed 24-bit stereo input and output at all six rates
(44.1, 48, 88.2, 96, 176.4 and 192 kHz), control interface 0 and clock extension
unit 12 (`0xe301`). It also has extension units 13 (`0xe302`) and 14 (`0xe303`),
a status endpoint, and no MIDI-streaming interface. Four-channel output
alternatives exist at 44.1/48 kHz with intervals 3 and 4, and at 88.2/96 kHz
with interval 3; none are advertised at 176.4/192 kHz. These are descriptor
observations, not streaming test results.

The bundled `resources/EMU-driver-master-wouter1-repo/doc/Manual 0204.pdf`,
pages 15–16, explains that headphones normally mirror outputs 1/2 and can
instead receive an independent pair 3/4. At 176.4/192 kHz, that independent
pair is disabled. The original Mac driver also disabled those high rates;
the new driver's behaviour must be established separately on hardware.

The current driver exposes outputs 3/4 and the headphone source control on the
0204. On an idle device, `EMU_DEVICE=3F19 build/bin/hal-check headphones main`
selects outputs 1/2; use `aux` for outputs 3/4 at rates through 96 kHz. The
selection applies at the next stream start. High rates use Main and retain
the selected Aux route for the return to a lower rate. This four-output
implementation still needs hardware qualification separately from stereo.

## 3. Check clock control

Stop playback and recording on the target unit before control and streaming
experiments. Start with reads:

```sh
EMU_PRODUCT=3f19 build/bin/emu-probe clock
EMU_PRODUCT=3f19 build/bin/emu-probe clock-support
```

Then test writing supported rates and reading them back:

```sh
EMU_PRODUCT=3f19 build/bin/emu-probe clock-sweep
```

`clock-sweep` changes the hardware rate and restores the original setting.
Record the complete output; clock read-back alone does not verify audio.

Selecting an alternate setting whose rate disagrees with the active clock has
wedged tested devices into refusing control transfers. `emu-probe` sets and
verifies the rate before selecting an alternate setting. If the device becomes
unresponsive, physically unplug and reconnect it. Do not use `emu-probe reset`:
USB re-enumeration was observed to lose the device entirely. See
[FINDINGS.md](FINDINGS.md) for the observations.

## 4. Check the raw transport

```sh
EMU_PRODUCT=3f19 build/bin/emu-probe capture 48000 4000 /tmp/0204-trace.csv
```

Inspect the packet-size distribution and clock deviation. The following
duplex test plays a tone; lower the listening level before running it:

```sh
EMU_PRODUCT=3f19 build/bin/emu-probe play 48000 5000 440 15
```

Retain the diagnostics and whether the tone is clean on the main outputs and
headphones. A `STABLE` result is useful transport evidence, but does not
replace recording, channel-routing and lifecycle checks through Core Audio.
Start at 48 kHz, then test other advertised stereo rates individually.

## 5. Deploy and test through Core Audio

Check whether a development engine is already registered:

```sh
./scripts/engine-service.sh status
```

If registered, use its checkout and run `make engine-status` to inspect the
running build and devices. For the first split installation, or after changing
the resident HAL or shared ABI, stop audio and run:

```sh
make MODE=two-part
make MODE=two-part install
make engine-status
```

Installation requires admin credentials and restarts system audio. Leave the
split driver installed between iterations. After an engine-only change, stop
streams on the E-MU units and run `make reload`; it rebuilds the engine and
checks that the Core Audio and HAL host PIDs survive the reload. Plain `make`
and `make install` remain the one-part release workflow.

Run hardware tests from a Mac login session on the idle target interface:

```sh
make test-build
EMU_DEVICE=3F19 build/bin/hal-check
EMU_DEVICE=3F19 make test-device
```

`test-device` opens its own silent stream and checks restarts, startup retries
and recovery while preserving the system sound selections. It does not prove
audible quality. Follow with listening, recording and analog loopback at the
rates being claimed. Turn hardware direct monitoring off for loopback tests,
connect left output to input 1 and right output to input 2, and keep levels
below clipping:

```sh
EMU_DEVICE=3F19 build/bin/hal-loopback all
```

Record rate, buffer size, input mode and driver build for every result. Test
rate changes, unplug/replug, sleep/wake and simultaneous operation alongside
a previously supported unit separately. See the [test guide](../tests/README.md)
and [split-driver guide](SPLIT-DRIVER.md) for prerequisites and interpretation.

## 6. MIDI, if advertised

The 0404 USB has DIN MIDI ports and a MIDI-streaming interface. Tracker Pre,
0202 USB and 0204 USB have no DIN MIDI ports; do not infer MIDI capability from
the shared chip or generic manual text.

For a new device that advertises standard USB-MIDI 1.0, the existing CoreMIDI
transport is descriptor-driven. Test the installed plug-in with `midi-check`,
then connect MIDI OUT to MIDI IN for a physical loopback. Raw
`emu-probe midi-loopback` needs exclusive access to the MIDI interface; an
installed MIDI driver may already own it. Audio can publish multiple units,
but the current MIDI plug-in publishes only the first MIDI-capable unit.

## 7. Record what was established

Add the raw descriptor `.bin` under `captures/descriptors/`, retain its printed
topology, and cover it in `rust/emu-ca0189/tests/descriptor_tests.rs`. Pin the
clock unit, stream counts, sample formats, endpoint intervals and stereo
alternate-setting selection at each advertised rate. Run `make test` before
submitting driver changes.

Keep discovery, clock control and streaming qualification distinct. For an
unqualified unit, retain `verified = false` and describe which steps have
actually run. Mark hardware support only after recording driver test results,
including any rates or modes that failed or remain untested. A descriptor
fixture alone does not demonstrate playback, recording or recovery. The 0204
report distinguishes its completed clock and stereo ABI 2 checks from the
hardware-free ABI 3 checkpoint and remaining hardware checks.

Useful evidence for a report includes:

- Model, product ID, Mac model and macOS version.
- Raw descriptors and parsed topology.
- `clock`, `clock-support` and `clock-sweep` output.
- Raw transport diagnostics and listening observations.
- Installed build from `hal-check`, per-device test logs and analog results.
- Remaining limits, including unqualified rates, output pairs and headphone routing.
