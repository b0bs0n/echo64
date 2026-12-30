# Unified Mic Capture & FlushLock v2 DSP (`mic/`)

Resident capture daemon (`echo-micd`), ALSA `ioplug` capture plugin (`libasound_module_pcm_echo_mic.so`), and static control CLI (`echo-mic-ctl`) for MT8519 `echo64` boards (**Echo Dot 5th Gen `cannoli`** and **Echo Pop 1st Gen `churro`**).

Just as `dsp/` provides a single shared playback sink for every Linux audio client, `mic/` provides a single shared capture source that owns `hw:0,9` (`UL9`) continuously and fans out:

1. **Raw stream (`pcm.echo_mic_raw` / `/run/echo-mic/raw.ring`)**: native sample rate (`96 kHz` on `cannoli`, `48 kHz` on `churro`), 5 canonical `S32_LE` channels (`ch0..ch2` live microphones + `ch3..ch4` sample-locked hardware `DL2` AEC reference).
2. **Clean stream (`pcm.echo_mic_clean`, default capture via `asym` / `/run/echo-mic/clean.ring`)**: `16 kHz` mono `S16_LE` voice stream processed in-process by the synchronous single-threaded NEON **FlushLock** engine (10 ms / 160-sample step, input PGA normalization, volume-invariant Kalman PBFDAF + Hammerstein nonlinear AEC, shared WNG-bounded 6×6 2-tap / 40 ms convolutional WPD beamformer with continuous directional focus, noise-gated output AGC, and multi-slot STFT SNR-selected LiveKit v2 Conformer `.lkww` wake detection).
3. **Wake, heading (DOA), and control sideband**: lock-free 192-byte ABI v2 seqlock state snapshot (`/run/echo-mic/state`), per-block wake/DOA metadata in `clean.ring`, and `AF_UNIX` binary RPC socket (`/run/echo-mic/ctl.sock`).

---

## Architecture

```text
  hw:0,9 (MT8519 UL9: 6-ch S32_LE @ 96 kHz cannoli / 48 kHz churro)
    O26..O28 = 3 live mics (ETDM1 I42..I45, SKU-mapped)
    O29      = unwired slot (dropped)
    O30..O31 = hardware DL2 playback loopback (I40/I41, post-playback-DSP)
          │
          ▼
  ┌─────────────────────────────────────────────────────────────────────┐
  │ echo-micd (4-thread zero-stall resident daemon)                     │
  │                                                                     │
  │  Thread 0 (Capture RT)                                              │
  │   └─ reads hw:0,9, strips unwired slot -> /run/echo-mic/raw.ring    │
  │                                                                     │
  │  Thread 1 (Control & Privacy, main thread)                          │
  │   ├─ /run/echo-mic/ctl.sock (SCM_RIGHTS ring FDs, RPC, slot ctl)    │
  │   ├─ evdev SW_MUTE_DEVICE latch (+ SYN_DROPPED resync)              │
  │   └─ hardware PGA gain & TI codec ASI_EN cut                        │
  │                                                                     │
  │  Thread 2 (Processing Worker)                                       │
  │   ├─ NEON 240/120-tap Kaiser FIR decimator (96/48 -> 16 kHz)        │
  │   └─ synchronous NEON FlushLock (NL-AEC + 6×6 WPD + .lkww slots)    │
  │       -> /run/echo-mic/clean.ring + /run/echo-mic/state             │
  │                                                                     │
  │  Thread 3 (Model Preparation Worker)                                │
  │   └─ offloads .lkww parsing & 2.0 s silence warmup off Thread 1     │
  └─────────────────────────────────────────────────────────────────────┘
          │                                       │
          ├─► libasound_module_pcm_echo_mic.so    ├─► echod (pure Go, CGO_ENABLED=0)
          │   (pcm.!default capture, echo_mic_raw)│   mmap atomic reader + ctl.sock
          │                                       │
          └─► echo-mic-ctl (-static musl CLI)     └─► arecord / PipeWire / Linux apps
```

### Hardware AEC Reference Loopback

MT8519 playback (`hw:0,1`, `DL2`) runs through the `dsp/` ALSA `extplug` before reaching the AFE interconnect (`I40`/`I41`). `echo-micd` routes `O30 I40 Switch=1` and `O31 I41 Switch=1` into `UL9` channels 4–5 on the same `APLL2` clock domain as the microphones, delivering a sample-locked, post-EQ, post-limiter acoustic echo reference (`~4.4 ms` speaker-to-mic delay on `churro`).

### Capture without a bearing (`cannoli` and `crown`)

When a client starts capture from a button there may be no direction
estimate. On `cannoli` and `crown`, the unfocused part of the speech target then
preserves the in-phase signal common to all capsules (with `crown` defaulting to
broadside 90° focus). The directional part still follows a confident bearing. A
new wake without a reliable direction clears the previous bearing. During
playback and its AEC tail the unfocused part retains the single-microphone
target for echo rejection. The wake scan beams are independent of this speech
target.

### Strong-coupling and echo-path-change protection

The Kalman PBFDAF AEC scales its covariance prior, upper clamp, and rollback
ceiling automatically when measured speaker-to-mic coupling exceeds −8 dB (for
example on `crown` with hot MICPGA gain relative to the render reference). If a
timing jump or path reversal causes the filtered hop to exceed 1.25× input power,
the hop falls back to the raw microphones and resets the filter after 6
consecutive non-faint adapting hops (60 ms) without erasing the learned room
estimate during frozen double-talk or quiet pauses.

### Supported Microphone SKUs

`echo_mic_hw.c` auto-detects the board from `/proc/device-tree/compatible` and the fitted ADC SKU from sysfs/ALSA controls, clearing stale `O26..O29` crossbar routes before programming canonical channel order:

| Board | Native Rate | ADC SKU | Active Crossbar Routes (`O26..O28`) | Gain Control |
|---|---:|---|---|---|
| `cannoli` (Dot 5) | `96 kHz` | `AK5704` | `I45`, `I44`, `I43` (`O29=I42`) | `AK5704 MIC Amp Gain` (3 dB) + `Input Digital Volume` (0.375 dB) |
| `cannoli` (Dot 5) | `96 kHz` | `TLV320ADC5140` | `I42`, `I43`, `I44` (`O29=I45`) | `Analog CH1..4 Mic Gain Volume` + `CH1..4_ASI_EN` cut |
| `churro` (Pop) | `48 kHz` | Dual `ES7243L` | `I42`, `I43`, `I45` (`O29=I44`) | `ADC{0,1} PGA{1,2} Gain` (3 dB) + `ADC Capture Volume` (0.5 dB) |
| `churro` (Pop) | `48 kHz` | Dual `TLV320ADC5120` | `I42`, `I43`, `I45` (`O29=I44`) | `ADC{0,1} Analog CH{1,2} Mic Gain Volume` + `ASI_EN` cut |

---

## Using ALSA Capture Streams

`echo64-mic` installs [alsa/echo-mic.conf](alsa/echo-mic.conf) as `/etc/alsa/conf.d/41-echo64-mic.conf`, `echo64-dsp-<board>` installs `dsp/alsa/<board>.conf` as `/etc/alsa/conf.d/40-echo64-dsp.conf`, and `echo64-board-<board>` installs `/etc/alsa/conf.d/50-echo64.conf` using ALSA `asym` to pair `pcm.echo_dsp_plug` (playback) with `pcm.echo_mic_clean_plug` (capture) as `pcm.!default`.

Multiple root ALSA clients can record simultaneously alongside `echod`:

```sh
# Clean 16 kHz mono echo-canceled voice (default capture PCM)
arecord -D default -f S16_LE -r 16000 -c 1 -d 5 /tmp/clean.wav

# Native 5-channel raw stream (3 mics + 2 hardware DL2 AEC reference channels)
# Use -r 96000 on cannoli or -r 48000 on churro:
arecord -D echo_mic_raw -f S32_LE -r 48000 -c 5 -d 5 /tmp/raw.wav
```

---

## Runtime ABI & Privacy Model (`/run/echo-mic/`)

All runtime artifacts live under `/run/echo-mic/` (override with `--run-dir <dir>` for testing):

| File | Mode | Purpose |
|---|---|---|
| `lock` | `0644` | Exclusive `flock(LOCK_EX)` held by the live `echo-micd` instance. |
| `state` | `0644` | 192-byte ABI v2 lock-free seqlock telemetry & config snapshot (`echo_mic_state_t` in [echo_mic_abi.h](echo_mic_abi.h)), with symmetric per-slot `slot_gen[4]`, `slot_err_gen[4]`, and `slot_threshold[4]`. |
| `raw.ring` | `0600` | Versioned SPMC block ring (`32 × 20 ms`, `5 ch` `S32_LE`). Read-only FDs are handed out via `SCM_RIGHTS` over `ctl.sock`. |
| `clean.ring` | `0600` | Versioned SPMC block ring (`128 × 20 ms`, `1 ch` `16 kHz` `S16_LE` + per-block `WAKE`/`DOA`/gain metadata). |
| `ctl.sock` | `0600` | `AF_UNIX` `SOCK_STREAM` for ring subscriptions (`SCM_RIGHTS`), controls, and `.lkww` model uploads. Peer UID is checked via `SO_PEERCRED` at `accept()` (root only unless started with `--allow-unprivileged-ctl`). |

### Privacy Invariants

- **Boot mute gate (`--start-muted`):** At boot, `echo-micd` starts soft-muted until the voice daemon attaches and explicitly syncs the persisted mute state.
- **Torn-read safe SPMC rings:** Every slot uses `seq_begin = 2*block_id + 1` (written before payload) and `seq_end = 2*block_id + 2` (written after payload) with release/acquire fences.
- **Persistent mute vs temporary hush:** Hardware mute (`SW_MUTE_DEVICE`) and persistent soft mute scrub ring history (`seq_begin = UINT64_MAX`, zeroed payload) and cut TI codec `ASI_EN` where supported. Temporary software hush (`hush 1`) zeroes published audio without toggling hardware codec switches or scrubbing rings.
- **Pause daemon auto-respawn:** Touch `/run/echo-mic/hold` and send `SIGTERM` to `echo-micd` (remove `/run/echo-mic/hold` to resume).

---

## CLI Control (`echo-mic-ctl`)

```sh
echo-mic-ctl status                                      # lock-free snapshot of /run/echo-mic/state
echo-mic-ctl watch                                       # stream JSONL wake/DOA/state events
echo-mic-ctl mute <0|1>                                  # toggle persistent soft mute
echo-mic-ctl hush <0|1>                                  # toggle temporary software hush
echo-mic-ctl wake <0|1>                                  # enable/disable wake word detection
echo-mic-ctl aec-adapt <0|1>                             # enable/freeze AEC filter adaptation
echo-mic-ctl leveling <0|1>                              # enable/disable speech-gated output leveler
echo-mic-ctl gain <0..59>                                # set hardware ADC gain in dB
echo-mic-ctl threshold <0.0..1.0>                             # set slot 0 wake threshold (0 = model default)
echo-mic-ctl force-lock                                       # trigger one-shot directional beamformer lock
echo-mic-ctl load <model.lkww> [--slot 0..3] [--threshold F]  # hot-load LiveKit v2 Conformer model
echo-mic-ctl unload [--slot 0..3|all]                         # unload wake word model slot (default 0)
echo-mic-ctl slot <0..3> [--enable 0|1] [--threshold F]       # toggle slot enable/threshold (0% idle CPU when disabled)
```

### Multi-slot LiveKit v2 Conformer wake engine

Up to 4 independent `.lkww` wake-word models (`ECHO_MIC_WAKE_SLOTS = 4`) can be loaded concurrently: slot 0 is the primary wake word, and slots 1–3 can hold command words (such as "Stop") that can be kept disabled via `echo-mic-ctl slot <1..3> --enable 0` when idle (zero extra CPU) and toggled on during alarms or playback. All slots start enabled by default so freshly loaded models work immediately.

All active slots share a single STFT SNR-selected wake stream synthesized from the 8 post-RES WPD MVDR scan beams (blending smoothly with the reference omni mic in quiet rooms) and a dedicated leveler AGC. On every 80 ms chunk, each active slot evaluates its quantized Conformer (FP32, FP16 NEON, or W8A8 ARMv8.2-A SDOT) plus a phase-locked playback reference veto stream. A reference hit suppresses that slot for 650 ms; accepted wakes enforce a 1.5 s cooldown with half-threshold hysteresis re-arming, report `wake_slot` in `clean.ring` and `/run/echo-mic/state`, and run Whitened Capon DOA to steer post-wake ASR capture.

### Optional parallel model evaluation

Four active models during playback can require 20 Conformer steps in
one 80 ms chunk (four beams and one reference per slot). A slow processing
thread can fall behind the raw ring even with zero ALSA XRUNs. Check
`ECHO_MIC_CLN_DISCONT` in the clean ring and compare the raw and clean
block counts over time. Both streams should sustain 50 blocks per second.

The default build still uses one synchronous DSP thread. On a multicore
target with sustained backlog, try one or two additional workers. Model
preparation, score fusion, the playback veto and slot selection stay on
their existing threads. The processing thread finishes the entire batch
before consuming scores in slot order. No work carries over to the next
chunk. If a helper cannot start, the remaining threads share the batch.

```sh
# Host check with two helpers and generated models
make -C mic test-wake-parallel

# Native AArch64 release build with two helpers
make -C mic release WAKE_HELPERS=2
```

Each helper reserves a 512 KiB stack and a separate inference scratch
buffer. Check thermal load, capture continuity and playback on the actual
target. Build `make -C mic release` without the option to return to the
serial version. Neither command installs the binaries.

---

## Building & Testing

### Host Tests (macOS / Linux, ASan + UBSan)

```sh
# Ring ABI/torn-read/stress tests, Kaiser decimator & FlushLock AEC ERLE tests,
# Conformer/safety fuzz tests, and full daemon + CLI + SCM_RIGHTS E2E integration test:
make -C mic test

# Optional: include rapid consecutive real .lkww multi-slot hot-load E2E check:
ECHO_WAKE_MODEL=/path/to/wake.lkww make -C mic test
```

### `aarch64` Package (`Cortex-A55`)

The `echo64-mic` package (`aports/echo64-mic`) builds `make -C mic release` natively in the `aarch64` pipeline (see [Building from Source](../README.md#building-from-source)) and installs:
- `echo-micd` (`~194 KB`, links only `libasound.so.2` and `libc.musl-aarch64.so.1`)
- `echo-mic-ctl` (`~130 KB`, `-static` musl)
- `libasound_module_pcm_echo_mic.so` (`~66 KB`, verified `_snd_pcm_echo_mic_open` and `__snd_pcm_echo_mic_open_dlsym_pcm_001` exports)

### Live Performance (Echo Pop `churro`, Dual `ES7243L`, Pinned 1300 MHz)

- **CPU (`100%` = 1 Cortex-A55 core):** `echo-micd` `14.6%` (synchronous 10 ms FlushLock + W8A8 SDOT `.lkww` Conformer wake), RSS `~9.0 MiB`, `0` xruns.
- **Voice-band ERLE (`300–3400 Hz`, volume `0.45` playback):** `34.4 dB` on podcast (`-0.9 dB` vs quiet floor), `38.6 dB` on music (`-1.9 dB` vs quiet floor).
