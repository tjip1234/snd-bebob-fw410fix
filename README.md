# snd-bebob-fw410fix

> **AI-generated.** The code changes, measurements and this document were produced by an AI
> assistant working on real hardware, under human direction. Review the
> patches before trusting them. Not affiliated with M-Audio or the Linux kernel project.

Fixed and extended Linux ALSA drivers (`snd-bebob` + `snd-firewire-lib`) for the
**M-Audio FireWire 410**, packaged for DKMS. Based on the `sound/firewire` tree of the Debian
`linux-source-6.12` package, with the changes in [`patches/`](patches).

Built for a headless music player (MPD → plain ALSA, no PulseAudio/PipeWire) that must play
reliably at 44.1–192 kHz and also record in full duplex.

## What it fixes

| Patch | Symptom on stock 6.12 | Fix |
|---|---|---|
| [0001](patches/0001-bebob-serialize-prepare.patch) | Starting playback and capture at the same time (full duplex) races: `WARN_ON` in `cmp.c`, `-EISCONN`, device hangs until power-cycled | Serialize `snd_bebob_stream_start_duplex()` in both PCM prepare callbacks with the device mutex |
| [0002](patches/0002-firewire-lib-queue-two-irqs.patch) | `ETIMEDOUT` / no sound at some period/buffer sizes, e.g. 48 kHz with `speaker-test` defaults: the packet queue holds only one IRQ point | Queue at least two IRQ intervals of packets |
| [0003](patches/0003-retry-start-on-initial-discontinuity.patch) | Occasional failed stream start at 96 kHz when the device's first packets are discontinuous | Wake waiters on stream error, fail fast, and retry the start (up to 3×), restoring the period settings that `amdtp_domain_stop()` resets |
| [0005](patches/0005-firewire-lib-defer-xrun-stop-to-period-work.patch) | **Deadlock**: a stream error (e.g. CIP discontinuity) while a player asks for the position (`snd_pcm_delay`) freezes the player in D state forever; the device stays busy until reboot | In the isochronous work item, do not call `snd_pcm_stop_xrun()` (needs the PCM stream lock, which the waiting user thread holds); report the XRUN through `pcm_period_work()` instead |

Background on 0005: since 6.12, FireWire isochronous contexts are processed in a workqueue.
`snd_pcm_ops.pointer()` flushes them with `fw_iso_context_flush_completions()`, which waits for
the work item (`disable_work_sync()`) while the caller holds the PCM stream lock. If that work
item hits a streaming error, `cancel_stream()` called `snd_pcm_stop_xrun()`, which waits for the
same lock: AB/BA deadlock. The kernel log of the original hang is reproduced in the patch
description.

## What it adds ([0004](patches/0004-bebob-fw410-mixer-and-front-knob.patch))

The stock driver exposes no mixer at all for the FW410. This adds, via the device's AV/C
feature function blocks (IDs as used by FFADO):

| ALSA control | Range | Notes |
|---|---|---|
| `Master Playback Volume` | −127 … 0 dB | Channel 0 ("master") of the four analog output blocks; driven by the front knob |
| `Analog Out 1/2` … `7/8 Playback Volume` | −127 … 0 dB, stereo | |
| `S/PDIF Out Playback Volume` | −128 (mute) … 0 dB | |
| `Headphone Playback Volume` | −48 … 0 dB | |

**Front-panel knob.** The FW410's MASTER VOLUME knob is a free-spinning encoder the firmware
does not act on. Its state is in the M-Audio meter block (`0xffc700600000`, byte 73:
0 idle, 1 clockwise, 2 counter-clockwise). The driver polls it and moves `Master Playback Volume`,
so the knob works with any application. Master is reset to 0 dB when the device attaches.

Module parameters (`snd_bebob`):

| Parameter | Default | Meaning |
|---|---|---|
| `knob` | `true` | Enable knob polling |
| `knob_step` | `2` | dB per poll while the knob turns |
| `knob_poll_ms` | `50` | Poll interval |

## Measured device facts

Verified with loopback recordings (device output → its own input, and → an independent 192 kHz
recorder):

- **Volume blocks**: 1 dB effective resolution (−0.5 dB does nothing); channel 0 stacks on top
  of channels 1/2. The blocks accept MUTE commands but the audio is not affected, so no mute
  switches are offered.
- **Playback stream layout** is fixed by the device: 44.1–96 kHz = 10 channels (ch 1–2 S/PDIF,
  ch 3–10 analog out 1–8); 176.4/192 kHz = 8 channels (analog out 1–8 only).
  - Asking for 10 channels at 192 kHz silently gives 96 kHz.
  - Asking for 8 channels at 48 kHz switches the device to 176.4 kHz.
- **192 kHz is playback-only.** The capture stream at 176.4/192 kHz contains no valid audio
  (the FW410 records at up to 96 kHz). Real 192 kHz output was confirmed on analog out 1:
  60 kHz and 80 kHz tones come out clean. Per M-Audio's specs only outputs 1/2 and the
  headphones are 192 kHz-capable.
- The sample clock is the device's crystal; the host replays the device's packet timing.

### ALSA config that handles every rate

One `plug` with an open slave channel count picks 10 or 8 channels to match the rate (no
resampling at any rate, verified). The ttable must work for both layouts, so stream channels
1–6 alternate one way; this example sends **right, left** to each pair (S/PDIF is swapped at
≤96 kHz as a result):

```
pcm.fw410 {
    type plug
    slave { pcm "hw:F410,0"  format S32_LE }
    ttable.1.0 1
    ttable.0.1 1
    ttable.1.2 1
    ttable.0.3 1
    ttable.1.4 1
    ttable.0.5 1
}
```

## Install (DKMS)

Requires a 6.12 kernel (`BUILD_EXCLUSIVE_KERNEL="^6\.12\."`) and its headers.

```sh
sudo apt install dkms linux-headers-$(uname -r)
sudo cp -r . /usr/src/snd-bebob-fw410fix-1.4
sudo dkms install snd-bebob-fw410fix/1.4
# reload (stop anything using the device first) or reboot
sudo modprobe -r snd_bebob snd_firewire_lib && sudo modprobe snd_bebob
```

Remove with `sudo dkms remove snd-bebob-fw410fix/1.4 --all`.

The modules are out-of-tree and unsigned: the kernel logs a taint message, and Secure Boot
setups need MOK signing.

## Tested on

Debian 13 (trixie), kernel 6.12.122, Intel i5-6400, VIA VT6315 FireWire card, FW410 firmware
2007-05-04. Full-duplex loopback (THD+N 0.0065 % at 1 kHz, analog out 2 → in 1), 100 consecutive
stream starts, 10 minutes of duplex streaming at 48 kHz without a glitch, MPD at
44.1/48/88.2/96/176.4/192 kHz.

## License

GPL-2.0, like the Linux kernel source this is derived from. See [LICENSE](LICENSE).
