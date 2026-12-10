# Agent Guide — kcbs2-drm-player

Standalone C++17 native desktop player and real-time decoder for **KCBS-2** DRM shortwave transmissions (`3205` / `6140 kHz`, Mode B, `716 B` Data Units, `1,200 ms` 4-Role EVS `13.2 kbps` SWB + standard xHE-AAC DRM). Licensed under **GPL-2.0-or-later**.

## 1. Documentation Map

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Dataflow, threading model, mutex ownership, `core/` vs `src/` boundaries, and solver hooks.
- [docs/BUILD_AND_CI.md](docs/BUILD_AND_CI.md) — Platform dependencies, CMake targets, runtime dynamic library table, Windows DLL packaging, and CI/release pipeline.
- [README.md](README.md) — User-facing features, CLI options, and third-party licensing notices.
- [HISTORY.md](HISTORY.md) & [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md) — Project origin, milestone history, and upstream attribution.
- [CHANGELOG.md](CHANGELOG.md) — Structured release notes consumed by tag builds.

## 2. Repository Layout

| Path | Responsibility |
| :--- | :--- |
| `core/` | GUI-independent DRM/EVS static libraries (`kcbs2_drm_core`, `kcbs2_evs_dec`): `drm::Engine`, 4-Role key & codec blind/partial solvers (`DprkEvsDecoder`, `DprkTextKeySolver`, `DprkTcxRtSolver`, `DprkAcelpRtSolver`, `DprkHqRtSolver`). |
| `src/` | Desktop app & orchestration: `main.cpp` (CLI + GUI entry), `player_controller.*` (worker queue & state snapshot), `dsp_ddc.*` (NCO, decimator, 48 kHz channel LPF, SpeexDSP resampler), `fft_waterfall.*`, `audio_out.*`, `platform_dynlib.h`, `ui_app.*`. |
| `src/sources/` | Polymorphic `IqSource` implementations (`file_source`, `rtlsdr_source`, `uhd_source`, `airspyhf_source`, `hackrf_source`, `net_iq_source`) and `probeAllBackends()`. |
| `third_party/` | Vendored `dream`, `evs`, `fdk-aac`, `imgui` (v1.87), and `speexdsp`. |
| `.github/workflows/ci.yml` | Cross-platform build (`linux-x86_64`, `macos-arm64`, `windows-x86_64`) and `v*` tag release publishing. |
| `docs/` | Architecture, build/CI docs, and UI screenshots. |

## 3. Critical Engineering Invariants & Pitfalls

### Cross-Language C/C++ TLS & Floating-Point Parity
- **Use `__thread`, never C++ `thread_local`**, on cross-language TLS variables (`sdrpp_evs_*` in [core/dprk_acelp_rt.h](core/dprk_acelp_rt.h) / `.cpp` and `sdrpp_tcx_*` in [core/dprk_tcx_rt.h](core/dprk_tcx_rt.h) / `.cpp`). AppleClang Mach-O `ld` requires `__thread` so C object files in `kcbs2_evs_dec` can link against TLV symbols defined in C++.
- Keep `-ffp-contract=off` on `kcbs2_evs_dec` ([core/CMakeLists.txt](core/CMakeLists.txt)) to preserve cross-architecture floating-point parity in the EVS solvers.
- Keep `core/` completely free of GUI/OpenGL/GLFW/PortAudio dependencies.

### EVS ACELP Mode-3 Partial Decoding
- **Never hard-zero `gain_code`** in vendored `third_party/evs/lib_dec/` (`dec_gen_voic.c` / `acelp_core_dec.c` / `evs_dec.c`). Zeroing `gain_code` breaks EVS energy normalization and causes severe audio clipping.
- Preserve Mode-3 (`sdrpp_evs_partial_mode = 3`): clamp `gain_pit <= 0.90f`, scale FCB excitation by `0.70f`, mute corrupted high-band BWE (`hb_synth`), and gate GSC fills on `BER == 0 && pcm_peak < 12000.0f`.

### Shortwave DDC & Adjacent-Channel Selectivity
- `src/dsp_ddc.cpp` applies a 129-tap Blackman-Harris channel LPF at `48 kHz` (`±7.5 kHz` default, live-switchable `±5.5 kHz` / `±12 kHz`). Keep this filter and the `48 kHz` passthrough state reset in `DspDdc::configure`: without it, strong adjacent-channel AM carriers (e.g., `+15 kHz` away on 49 m shortwave) overload Dream's AGC and prevent DRM sync.

### SDR Hardware Defaults & Guards
- **RTL-SDR Blog V4**: Uses an internal HF upconverter. Keep default `Direct Sampling` set to `Off`, auto-switch to `Off` when a Blog V4 device is detected, and snap manual gains to nearest `rtlsdr_get_tuner_gains` steps (`src/sources/rtlsdr_source.cpp`).
- **Airspy HF+ / Discovery**: Do not apply manual `Att dB` when `HF AGC` is enabled (`src/sources/airspyhf_source.cpp`). Note that Airspy Mini is VHF/UHF-only and does not tune HF via `libairspyhf`.

### Runtime Dynamic Loading & Windows Packaging
- Optional backends (`libsndfile`, `librtlsdr`, `libuhd`, `libairspyhf`, `libhackrf`) are loaded at runtime via [src/platform_dynlib.h](src/platform_dynlib.h) (`dlopen` / `LoadLibraryA`) rather than linked at build time.
- Because `ldd` cannot see runtime-loaded libraries, any change to backend library names or new `LoadLibraryA` dependencies **must** be mirrored in the Windows DLL copy + clean-`PATH` `--list-backends` check in [.github/workflows/ci.yml](.github/workflows/ci.yml).

### UI, Fonts & Telemetry Rules
- **CIR Plot Scaling**: Keep CIR Y-axis normalized dynamically per frame to `[peak - 37 dB, peak + 3 dB]` (`src/ui_app.cpp`) instead of a fixed range that pins strong signals to the top border.
- **CJK / Korean Font Glyphs**: Keep Korean glyph ranges augmented with fullwidth forms (`～`, `％`, `（）`) and common symbols (`〜`, `℃`, `°`, `—`, `…`, `㎡`) + CJK punctuation so numbers in decoded bulletins do not render trailing `?`.
- **Path Normalization & Layout**: Preserve tilde (`~/`) expansion, quote/`file://` stripping for manually entered file paths, and wrapped bottom telemetry lines (`4-Role EVS Modes`, `Legend`, `Service`, `Units`) so text does not clip.
- **Dream Startup Logs**: Keep `KCBS2_DREAM_NO_SOUND` enabled and harmless codec probe logs suppressed by default (enable verbose codec logs only with `-DKCBS2_DREAM_VERBOSE_CODECS`).

## 4. Runtime Solver Toggles (`core/dprk_evs.cpp`)

All real-time solvers are enabled by default and can be toggled (`0` / `1`, or `0..4` for `SDRPP_DRM_HQ_SYNTH`) via environment variables for A/B regression testing:
- `SDRPP_DRM_TEXT_KEYS` — `ks[0..15]` carousel + `KTK1` Hangul bigram text-key solver.
- `SDRPP_DRM_TCX_RT` — `TCX20` exact 4-role `ACcontextMapping` solver.
- `SDRPP_DRM_ACELP_RT` — `ACELP` `dec03 v3` + Role 3 `K=64` + Mode-3 partial solver.
- `SDRPP_DRM_HQ_RT` — `HQ_CORE` Stage-1 `marginJ01` beam + `H3` synthesis.
- `SDRPP_DRM_HQ_ROLE1` / `SDRPP_DRM_HQ_SYNTH` — HQ Role-1 enable and synthesis mode (default `3`).

## 5. Build & Verification Checklist

See [docs/BUILD_AND_CI.md](docs/BUILD_AND_CI.md) for platform dependency installation and packaging details. Standard release build:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
```

Run these checks locally before committing code changes:

```bash
./build/kcbs2-drm-player --version
./build/kcbs2-drm-player --list-backends
./build/kcbs2-drm-player --verify-iq capture.cf32 --rate 48000 --max-sec 15
```

- `--verify-iq` returns exit code `0` only when `facGood > 0`, `sdcGood > 0`, and `clippedSamples == 0`.
- Keep changes to `CMakeLists.txt` or `.github/workflows/ci.yml` compatible with all three CI targets (`linux-x86_64`, `macos-arm64`, `windows-x86_64`).

## 6. Commit, Changelog & Repo Hygiene

- Use Conventional Commits (`feat:`, `fix(scope):`, `docs:`, `ci:`, `chore:`). Match the repository's existing commit style (signed commits and `Co-authored-by:` trailers when AI-assisted).
- Update [CHANGELOG.md](CHANGELOG.md) under `## [Unreleased]` (or the target `## [vX.Y.Z]` section before tagging) for user-visible changes; tag releases (`v*`) parse release notes directly from matching `CHANGELOG.md` headings.
- Never commit build directories (`build/`, `dist/`), user runtime `config.ini`, raw IQ captures, or machine-specific paths.
