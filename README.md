# snd-bebob-fw410fix: M-Audio FireWire 410 Linux driver fix (ALSA, DKMS)

> **AI-generated.** Review the patches before use. Not affiliated with M-Audio or the Linux
> kernel project.
>
> This is just a personal fix for my own FireWire 410. I am not a developer and have limited
> understanding of C and the kernel. It is published mainly as a reference for other people and
> their AI agents to read and make their own fix from; start with [`patches/`](patches).
>
> **Warning:** tested only on my own setup: one FireWire 410, a VIA VT6315 card and Debian 13.
> Don't install this if you use other FireWire audio devices: it replaces the shared
> `snd-firewire-lib` module, and their drivers (`snd-dice`, `snd-oxfw`, `snd-motu`, ...) may stop
> loading. Other BeBoB devices are untested.

Patched `snd-bebob` and `snd-firewire-lib` for the **M-Audio FireWire 410**, packaged for DKMS.
For Debian 13 (trixie), kernel 6.12; untested on other distributions.
Source: `sound/firewire` from Debian `linux-source-6.12`; changes in [`patches/`](patches).

## Symptoms addressed

| Symptom or `dmesg` message | Patch |
|---|---|
| FireWire 410 hangs until power-cycled when playback and capture start together; `WARN_ON` in `cmp_connection_establish`, `-EISCONN` | 0001 |
| No sound, PCM prepare fails with `ETIMEDOUT` ("Connection timed out"), e.g. `speaker-test` at 48 kHz | 0002 |
| `snd_bebob fw1.0: Detect discontinuity of CIP: 10 20` | 0003, 0005 |
| `INFO: task kworker blocked for more than 120 seconds`, `Workqueue: firewire-isoc-card0 ohci_isoc_context_work`, `snd_pcm_stop_xrun`; player stuck in D state | 0004 |
| 1–1.6 s delay before sound on play, resume or track change | 0006 |
| No volume controls in `alsamixer`; front-panel MASTER VOLUME knob does nothing | 0007 |

## Patches

| # | Change |
|---|---|
| [0001](patches/0001-ALSA-bebob-serialize-stream-start-in-PCM-prepare-wit.patch) | Serialize duplex start in PCM prepare. Fixes `WARN_ON` in `cmp.c`, `-EISCONN` and a device hang when playback and capture start together |
| [0002](patches/0002-ALSA-firewire-lib-keep-at-least-two-IRQ-points-in-th.patch) | Queue at least two IRQ intervals. Fixes `ETIMEDOUT` at some period/buffer sizes (e.g. 48 kHz, 512/1024) |
| [0003](patches/0003-ALSA-firewire-lib-bebob-fail-fast-and-retry-when-str.patch) | Fail fast on stream error during start and retry up to 3× |
| [0004](patches/0004-ALSA-firewire-lib-defer-XRUN-stop-from-isoc-work-to-.patch) | Fix AB/BA deadlock (6.12 isoc workqueue): `snd_pcm_stop_xrun()` from the isoc work item vs. `fw_iso_context_flush_completions()` under the PCM stream lock |
| [0005](patches/0005-ALSA-firewire-lib-bebob-tolerate-DBC-jumps-at-FW410-.patch) | FW410: resynchronize data block counter jumps during a grace window after the first packet with events instead of cancelling the stream |
| [0006](patches/0006-ALSA-bebob-faster-FW410-stream-start-keep-streams-ru.patch) | FW410: no redundant rate set, no 300 ms settle; keep streams running after close and reuse them at the same rate |
| [0007](patches/0007-ALSA-bebob-FW410-hardware-mixer-controls-and-front-p.patch) | FW410: hardware mixer controls and front-panel knob |

Each patch carries its rationale and measurements in the header.

## Mixer

| Control | AV/C feature FB | Range |
|---|---|---|
| `Master Playback Volume` | 0x0a–0x0d, channel 0 | −127 … 0 dB |
| `Analog Out 1/2` … `7/8 Playback Volume` | 0x0a–0x0d, ch 1/2 | −127 … 0 dB |
| `S/PDIF Out Playback Volume` | 0x0e | −128 (mute) … 0 dB |
| `Headphone Playback Volume` | 0x0f | −48 … 0 dB |

The MASTER VOLUME encoder (byte 73 of the meter block at `0xffc700600000`: 0 idle, 1 CW, 2 CCW)
is polled every 50 ms and moves `Master Playback Volume`. Master is 0 dB on attach.

## Parameters (`snd_bebob`)

| Parameter | Default | |
|---|---|---|
| `knob_step` | `2` | dB per knob poll while turning |
| `fw410_dbc_grace_ms` | `500` | DBC jump grace window after the first packet with events |
| `fw410_linger_ms` | `600000` | keep streaming after the last close; `0` disables |

## Device behaviour

- Volume resolution 1 dB; channel 0 adds to channels 1/2; MUTE is accepted but ignored.
- Playback layout: 44.1–96 kHz = 10 ch (1–2 S/PDIF, 3–10 analog 1–8);
  176.4/192 kHz = 8 ch (analog 1–8). 10 ch at 192 kHz falls back to 96 kHz; 8 ch at
  48 kHz switches to 176.4 kHz.
- 176.4/192 kHz is playback-only; capture data at these rates is invalid. 192 kHz verified on
  analog out 1 with an external recorder (80 kHz tone reproduced).
- After the CMP connections the device needs ~0.4 s before it sends events; starting the
  rx stream on the fly (`replay_on_the_fly`) makes it fail to start.
- Rate change: SET SIGNAL FORMAT on the output plug takes ~90–150 ms; both plugs must be set.

## Configuration

ALSA, one PCM for all rates (`plug` picks 10 or 8 channels per rate, no resampling):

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

Stream channels 1–4 map to S/PDIF + analog 1/2 at ≤96 kHz and to analog 1/2 + 3/4 at 192 kHz.

MPD output (bit-depth changes do not reopen the device; low latency):

```
audio_output {
    type            "alsa"
    name            "FW410"
    device          "fw410"
    allowed_formats "48000:*:2 44100:*:2 96000:*:2 88200:*:2 192000:*:2 176400:*:2"
    format          "*:32:*"
    buffer_time     "20000"
    period_time     "5000"
}
```

Do not use exact `allowed_formats` such as `44100:32:2`: a 16-bit source then falls back to the
first entry and is resampled.

## Measurements

Debian 13, 6.12.122, VIA VT6315, FW410 firmware 2007-05-04.

Stream starts (`aplay`, rates rotating 44.1/48/96/192 kHz):

| Driver | Starts | DBC errors | Retries | Start time |
|---|---|---|---|---|
| 0001–0004 only | 250 | 8 (2 mid-stream) | 6 | 1.1–1.6 s |
| all patches | 900 | 1 (lingering stream, no PCM attached) | 0 | 0.57 s same rate, 0.69 s rate change |

MPD 0.24, command to sound at analog out 1/2:

| Case | 0001–0004 only | All patches + MPD config above |
|---|---|---|
| pause → resume | ~680 ms | 45 ms |
| stop → play | ~730 ms | 63 ms |
| song change, same rate | ~720 ms | 86 ms |
| song change, rate change | ~1.6 s + MPD | 750 ms |

Steady playback, 3 min each (idle / 10 FCP volume writes per s / 30 MPD clients), 20 ms
buffer: no DBC errors, no MPD stalls, 0 xruns (counted via `__snd_pcm_xrun`).

## Install

Kernel 6.12 only (`BUILD_EXCLUSIVE_KERNEL="^6\.12\."`).

Other kernels: the patches can probably be made to work there too (untested). Have your AI agent
port [`patches/`](patches) to the `sound/firewire` source of your kernel version, and adjust
`BUILD_EXCLUSIVE_KERNEL` in `dkms.conf`. Don't just remove the version check: the bundled source is
from 6.12.

```sh
sudo apt install dkms linux-headers-$(uname -r)
sudo cp -r . /usr/src/snd-bebob-fw410fix-2.0
sudo dkms install snd-bebob-fw410fix/2.0
sudo modprobe -r snd_bebob snd_firewire_lib && sudo modprobe snd_bebob
```

Uninstall: `sudo dkms remove snd-bebob-fw410fix/2.0 --all`. Modules are unsigned (taint
message; Secure Boot needs MOK signing).

## License

GPL-2.0
