# snd-bebob-fw410fix

> **AI-generated.** Review the patches before use. Not affiliated with M-Audio or the Linux
> kernel project.

Patched `snd-bebob` and `snd-firewire-lib` for the **M-Audio FireWire 410**, packaged for DKMS.
Source: `sound/firewire` from Debian `linux-source-6.12`. Changes are in [`patches/`](patches).

## Fixes

| Patch | Symptom | Fix |
|---|---|---|
| [0001](patches/0001-bebob-serialize-prepare.patch) | Simultaneous playback + capture start races: `WARN_ON` in `cmp.c`, `-EISCONN`, device hangs until power-cycled | Hold the device mutex around `snd_bebob_stream_start_duplex()` in both PCM prepare callbacks |
| [0002](patches/0002-firewire-lib-queue-two-irqs.patch) | `ETIMEDOUT` at some period/buffer sizes (e.g. 48 kHz, 512/1024 frames): queue covers only one IRQ point | Queue at least two IRQ intervals of packets |
| [0003](patches/0003-retry-start-on-initial-discontinuity.patch) | Intermittent start failure at 96 kHz on initial CIP discontinuity | Wake waiters on stream error, fail fast, retry start up to 3×; restore period settings reset by `amdtp_domain_stop()` |
| [0006](patches/0006-bebob-fw410-skip-initial-discontinuous-packets.patch) | ~3 % of stream starts show a CIP discontinuity 0.95–1.3 s after the start request; some land after the stream is ready and cause an XRUN | Apply `SND_BEBOB_QUIRK_INITIAL_DISCONTINUOUS_DBC` to the FW410 (it reports the BridgeCo vendor ID, so it was never matched); skip `fw410_init_skip_ms` (default 500) of tx packets instead of the generic 2 s |
| [0005](patches/0005-firewire-lib-defer-xrun-stop-to-period-work.patch) | AB/BA deadlock: stream error during `snd_pcm_delay()` leaves the caller in D state, device busy until reboot | Do not call `snd_pcm_stop_xrun()` from the isoc work item; report XRUN via `pcm_period_work()` |

0005: since 6.12 isoc contexts run in a workqueue. `snd_pcm_ops.pointer()` calls
`fw_iso_context_flush_completions()` → `disable_work_sync()` while holding the PCM stream lock;
the work item's `cancel_stream()` → `snd_pcm_stop_xrun()` waits for that lock. Stack traces in
the patch header.

## Mixer and front-panel knob ([0004](patches/0004-bebob-fw410-mixer-and-front-knob.patch))

ALSA controls via AV/C feature function blocks:

| Control | FB | Range |
|---|---|---|
| `Master Playback Volume` | 0x0a–0x0d, channel 0 | −127 … 0 dB |
| `Analog Out 1/2` … `7/8 Playback Volume` | 0x0a–0x0d, ch 1/2 | −127 … 0 dB |
| `S/PDIF Out Playback Volume` | 0x0e | −128 (mute) … 0 dB |
| `Headphone Playback Volume` | 0x0f | −48 … 0 dB |

The MASTER VOLUME encoder is not handled by the firmware. Its state is byte 73 of the meter
block at `0xffc700600000` (0 idle, 1 CW, 2 CCW). The driver polls it and adjusts
`Master Playback Volume`. Master is set to 0 dB on attach; other controls keep the device state.

| Parameter (`snd_bebob`) | Default | |
|---|---|---|
| `knob` | `true` | enable encoder polling |
| `knob_step` | `2` | dB per poll while turning |
| `knob_poll_ms` | `50` | poll interval |
| `fw410_init_skip_ms` | `500` | ignore tx packets this long after the first one with events (0006) |

## Device behaviour

- Volume resolution is 1 dB. Channel 0 adds to channels 1/2. MUTE is accepted but has no effect.
- Playback layout: 44.1–96 kHz = 10 ch (1–2 S/PDIF, 3–10 analog 1–8);
  176.4/192 kHz = 8 ch (analog 1–8). 10 ch at 192 kHz falls back to 96 kHz; 8 ch at 48 kHz
  switches to 176.4 kHz.
- 176.4/192 kHz is playback-only; capture data at these rates is invalid. 192 kHz verified on
  analog out 1 (80 kHz tone reproduced).
- Device is clock master; the host replays its packet sequence.

### ALSA: one PCM for all rates

With no fixed slave channel count, `plug` picks 10 or 8 channels per rate without resampling.
Stream channels 1–4 map to S/PDIF + analog 1/2 at ≤96 kHz and to analog 1/2 + 3/4 at 192 kHz:

```
pcm.fw410 {
    type plug
    slave { pcm "hw:F410,0"  format S32_LE }
    ttable.0.0 1
    ttable.1.1 1
    ttable.0.2 1
    ttable.1.3 1
}
```

## Install

Kernel 6.12 only (`BUILD_EXCLUSIVE_KERNEL="^6\.12\."`).

```sh
sudo apt install dkms linux-headers-$(uname -r)
sudo cp -r . /usr/src/snd-bebob-fw410fix-1.5
sudo dkms install snd-bebob-fw410fix/1.5
sudo modprobe -r snd_bebob snd_firewire_lib && sudo modprobe snd_bebob
```

Uninstall: `sudo dkms remove snd-bebob-fw410fix/1.5 --all`. Modules are unsigned (taint
message; Secure Boot needs MOK signing).

## Tested

Debian 13, 6.12.122, VIA VT6315, FW410 firmware 2007-05-04: full-duplex loopback, 100
consecutive stream starts, 10 min duplex at 48 kHz without glitches, playback at
44.1–192 kHz.

Stress tests with MPD 0.24:

| Test | Result |
|---|---|
| 300 random format switches (44.1/16 … 192/24), 0.2–2.5 s apart | Pass. 4 CIP discontinuities: 3 at start (retried by 0003), 1 mid-stream (XRUN via 0005, recovered). Median switch 1.1 s |
| 30 concurrent MPD clients + mixer writes over FCP, 2 min | No driver errors; 1 mid-stream discontinuity after a stream restart, recovered via 0005 |
| 3 min each, steady playback: idle / FCP writes 10/s / 30 MPD clients | 0 discontinuities in all three |

250 starts without MPD (44.1/48/96/192 kHz in turn, 0.8 s each):

| Driver | CIP discontinuities | Retried at start | Mid-stream (XRUN) | Start cost |
|---|---|---|---|---|
| without 0006 | 8 | 6 | 2 | — |
| with 0006 (500 ms) | 3 | 3 | 0 | +0.46 s |
