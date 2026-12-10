# Architecture Overview

`kcbs2-drm-player` separates GUI-independent DRM/EVS DSP (`core/`) from desktop I/O, DDC, spectrum visualization, and ImGui rendering (`src/`). See [../AGENTS.md](../AGENTS.md) for invariants and [BUILD_AND_CI.md](BUILD_AND_CI.md) for build details.

## 1. End-to-End Signal & UI Dataflow

```text
  [IqSource] (File / RTL-SDR / UHD / AirspyHF / HackRF / UberSDR / KiwiSDR / rtl_tcp)
      │  raw complex<float> chunks @ device sample rate
      ▼
  PlayerController::onIqData()
      ├──► FftWaterfall::pushSamples()  ──► 2048-pt FFTW3 float + 512-row RGBA waterfall
      └──► bounded IqChunk deque (kMaxQueueChunks = 96)
                │
                ▼  decoderWorker thread (single owner of DspDdc & drm::Engine)
           DspDdc::process()
             - NCO shift (center + tune offset)
             - Cascaded Blackman-Harris FIR decimation
             - SpeexDSP resample to 48,000 Hz
             - 129-tap 48 kHz channel LPF (±7.5k default; ±5.5k / ±12k)
                │
                ▼  48,000 Hz complex baseband IQ
           drm::Engine::process()  [Dream Mode B]
             ├── Standard xHE-AAC / AAC audio via static fdk-aac
             └── KCBS-2 Data Units (716 B) ──► DprkEvsDecoder
                   ├── DprkTextKeySolver  (carousel + KTK1 Hangul bigram)
                   ├── DprkTcxRtSolver    (TCX20 ACcontextMapping 4-role tree)
                   ├── DprkAcelpRtSolver  (ACELP dec03 v3 + Mode-3 partial dec)
                   └── DprkHqRtSolver     (HQ_CORE marginJ01 beam + H3 synth)
                │
                ├──► AudioOut::pushPcm() (48 kHz PortAudio ring + optional WAV)
                └──► stateMtx_ ──► UiSnapshot ──► Main GUI thread (GLFW / OpenGL3 / ImGui)
```

## 2. Threading & Synchronization Model

| Thread | Ownership & Responsibilities | Synchronization |
| :--- | :--- | :--- |
| **Main / UI Thread** (`src/main.cpp`, `src/ui_app.cpp`) | GLFW window, OpenGL textures, Dear ImGui rendering, user controls, `config.ini` persistence, async file-dialog launch. | Reads immutable copies via `PlayerController::snapshot()` (`stateMtx_`, `FftWaterfall::mtx_`). Never touches `DspDdc` or `drm::Engine`. |
| **Source Producer Thread** (`src/sources/*`) | Reads device/network/file IQ and invokes `IqCallback` (`PlayerController::onIqData`). | Pushes chunks into `queue_` under `queueMtx_` + `queueCv_`. Updates `FftWaterfall` under `FftWaterfall::mtx_`. |
| **Decoder Worker Thread** (`PlayerController::decoderWorker`) | **Sole owner** of `DspDdc` and `drm::Engine`. Resamples, demodulates, runs 4-role EVS solvers, updates telemetry, and pushes stereo PCM. | Pops `IqChunk` under `queueMtx_`; writes `lastStatus_`, `evsHistory_`, and `textLog_` under `stateMtx_`. |
| **Solver Worker Pools** (`core/dprk_*_rt.cpp`) | Ephemeral/internal parallel search threads spawned inside `DprkAcelpRtSolver` / `DprkTcxRtSolver` / `DprkHqRtSolver` within the `1,200 ms` superframe budget. | Communicate per-thread EVS hook state via `__thread` TLS globals (`sdrpp_evs_*`, `sdrpp_tcx_*`) in C/C++. |
| **PortAudio Callback** (`AudioOut::paCallback`) | Real-time audio pull callback outputting `48 kHz` stereo frames. | Lock-protected ring buffer (`ringMtx_`) with atomic `underruns_` / `overflows_` counters; WAV writes guarded by `wavMtx_`. |

### Queue Backpressure Policy
- **Headless / unpaced file verification (`--verify-iq`)**: `blockOnFullQueue_` is `true`, so the file reader blocks when `queue_.size() >= kMaxQueueChunks` (`96`), guaranteeing zero dropped IQ chunks.
- **Live SDR / network / realtime-paced file playback**: `blockOnFullQueue_` is `false`; if the queue fills, the oldest chunk is dropped and `queueDrops_` increments so source I/O callbacks never stall hardware USB transfers.

## 3. Core Layer (`core/`)

- **[core/engine.h](../core/engine.h)**: Public synchronous interface (`drm::Engine`, `drm::Status`, `drm::Service`, `drm::EvsFrameMode`). Accepts `48,000 Hz` complex IQ and emits `48,000 Hz` stereo PCM plus per-frame EVS mode/recovered flags (`kEvsModeMask`, `kEvsModeDecodedFlag`).
- **[core/dprk_evs.h](../core/dprk_evs.h) / [core/dprk_evs.cpp](../core/dprk_evs.cpp)**: Groups incoming `716 B` Data Units into `1,200 ms` 4-role superframes (`60 × 20 ms` EVS `13.2 kbps` frames), extracts UTF-16LE Korean text records, runs `DprkTextKeySolver` to recover `ks[0..15]`, and dispatches unkeyed/partially-keyed frames to codec-specific real-time solvers.
- **Real-Time Solvers**:
  - `DprkTextKeySolver` ([core/dprk_text_keys.h](../core/dprk_text_keys.h)): Idle packet cribs, carousel block collision cache, and `KTK1` bigram search (`core/kcbs_text_keys_data.h`).
  - `DprkTcxRtSolver` ([core/dprk_tcx_rt.h](../core/dprk_tcx_rt.h)): `TCX20` (`0xFD..0xFF`) canonical `ACcontextMapping` arithmetic termination + MDCT continuity + LSF refinement.
  - `DprkAcelpRtSolver` ([core/dprk_acelp_rt.h](../core/dprk_acelp_rt.h)): `ACELP` (`0x50..0x63`) `dec03 v3` joint `(j0, j1)` sweep, `K=64` Role-3 candidate pool, Mode-3 partial decoding (`gain_pit <= 0.90f`, `0.70x` FCB attenuation, muted `hb_synth`), and `ACELP×HQ` cross-mode rescue.
  - `DprkHqRtSolver` ([core/dprk_hq_rt.h](../core/dprk_hq_rt.h)): `HQ_CORE` (`0xF8..0xFA`) Stage-1 `marginJ01`-gated beam search + `H3` (`hq_ecu -> edct`) per-band energy-normalized synthesis.
- **Vendored EVS Hooks (`third_party/evs/lib_dec/`)**: Instrumented with `__thread` C/C++ globals (`sdrpp_evs_*`, `sdrpp_tcx_*`) for early-stage LSF/pitch/envelope capture and Mode-3 / Mode-4 partial synthesis without modifying EVS reference stream behavior when `partial_mode == 0`.

## 4. Application Layer (`src/`)

- **[src/player_controller.h](../src/player_controller.h) / [src/player_controller.cpp](../src/player_controller.cpp)**: Lifecycle manager for source switching, DDC/engine orchestration, bounded chunk queue, rolling `120`-column EVS history, and `UiSnapshot` aggregation.
- **[src/dsp_ddc.h](../src/dsp_ddc.h) / [src/dsp_ddc.cpp](../src/dsp_ddc.cpp)**: Arbitrary-rate DDC from SDR/file sample rates down to `48,000 Hz`, finishing with the 129-tap channel LPF.
- **[src/fft_waterfall.h](../src/fft_waterfall.h)**: Thread-safe `2048`-point FFTW3 float spectrum (`alpha = 0.18` temporal smoothing + 3-tap spatial smoothing in UI) and `512`-row RGBA waterfall ring buffer.
- **[src/audio_out.h](../src/audio_out.h)**: PortAudio output device enumeration, non-blocking ring buffer, gain/mute control, and timestamped 16-bit PCM WAV recording.
- **[src/sources/iq_source.h](../src/sources/iq_source.h) & [src/platform_dynlib.h](../src/platform_dynlib.h)**: Cross-platform dynamic loader (`dlopen` / `LoadLibraryA`) allowing all SDR and `libsndfile` backends to remain optional at build and launch time.
- **[src/ui_app.cpp](../src/ui_app.cpp)**: Single-window Dear ImGui v1.87 dashboard (`Zoom` spectrum/waterfall with click-to-tune, FAC/SDC/MSC constellations, dynamic-range CIR plot, 4-role EVS matrix, Korean text log, drag-and-drop + OS/ImGui file browser, and `config.ini` persistence).
- **[src/main.cpp](../src/main.cpp)**: Parses `-V/--version`, `--list-backends`, `--verify-iq`, `--rate`, `--max-sec`, or launches the GUI with an optional initial IQ file.
