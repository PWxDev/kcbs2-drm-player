# Changelog

All notable changes to `kcbs2-drm-player` are documented in this file.

## [v0.2.0] - 2026-12-26

### Added
- **Automatic Wideband DRM Channel Bandwidth**: Automatically adapts channel LPF bandwidth from FAC spectrum occupancy while preserving manual LPF overrides, adds `--offset-hz` and `--lpf-hz` CLI flags for headless verification, and reports DRM mode, spectrum occupancy, and modulation parameters.
- **Signed 8-bit IQ & Audio Controls**: Added `CS8` / `S8` raw IQ file input support, opt-in network auto-reconnection with exponential backoff, and live audio output device refresh with fallback reporting.
- **Windows App Identity & Packaging Validation**: Added Windows application icon (`src/player.ico`), embedded `FILEVERSION`/`PRODUCTVERSION` resources derived from git tags, `--check-package` standalone runtime DLL verification, and a dedicated Windows guide ([`docs/WINDOWS.md`](docs/WINDOWS.md)).
- **Project Attribution & Regression Tests**: Added [`AUTHORS.md`](AUTHORS.md), SPDX license identifiers, in-app `PWxDev` attribution/repository/license display, and cross-platform CTest regression suites (`tests/inputs.py` / `tests/input_probe.cpp`) covering file input, network transport, and TLS verification on Linux, macOS, and Windows.

### Improved
- **UI Scaling & CJK Coverage**: Improved high-DPI and small-screen control layouts, expanded CJK font glyph coverage, and corrected DRM Mode A status display.
- **Documentation**: Added [`AGENTS.md`](AGENTS.md), [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md), and updated [`docs/BUILD_AND_CI.md`](docs/BUILD_AND_CI.md) and [`README.md`](README.md) with cross-platform build, bandwidth, reconnection, and testing guides.

### Fixed
- **KiwiSDR & `rtl_tcp` Network IQ Transport**: Fixed KiwiSDR GPS IQ timestamp framing, sample-rate negotiation, `/SND` paths, and binary control messages; preserved IQ sample-pair alignment across fragmented `rtl_tcp` reads; delayed retune/gain commands until WebSocket HTTP 101 / `rtl_tcp` handshake completes; and enforced WSS TLS certificate/hostname verification, WebSocket upgrade checks, bounded fragmented messages, and server error reporting.
- **Input & Device Robustness**: Supported Unicode file paths on Windows, rejected incomplete/misaligned raw IQ frames, validated audio file metadata, and skipped HackRF enumeration safely when USB initialization fails.
- **Session & Recording Isolation**: Guarded live auto-apply and restart controls on the active source so editing an idle source never disrupts playback, persisted `tuneOffsetHz` per source, and created WAV recordings atomically (`O_CREAT|O_EXCL` with `_2`/`_3` suffix retry) to prevent same-second overwrites.

## [v0.1.4] - 2026-12-10

### Added
- **Version & Build Visibility**: Automatic git tag, short SHA, and CI run number injected via [`CMakeLists.txt`](CMakeLists.txt) (with `fetch-depth: 0` in CI) and shown in the window title, top-bar badge, and `-V` / `--version` CLI flag.
- **Spectrum & Waterfall Zoom + Scales**: Added `Zoom` selector (`Full`, `±100k`, `±25k`) with synchronized waterfall UV cropping and zoomed click-to-tune, plus round-step `dB` vertical grid labels and bottom frequency ticks.
- **Channel Filter, External LO, Audio Output & Settings Persistence**: Added live-switchable DRM channel `LPF` (`±7.5k`, `±5.5k`, `±12k`), external upconverter `LO kHz` offset, PortAudio output device selector (`Out`), timestamped WAV recording (`kcbs2_<freq>k_<YYYYMMDD_HHMMSS>.wav`), and automatic `config.ini` persistence.

### Improved
- **Waterfall Palette & FFT Smoothing**: Replaced the cyan-green waterfall colormap with a blue-black floor → warm yellow → orange → crimson red signal palette, tuned temporal smoothing (`alpha = 0.18`), added 3-tap spatial smoothing + pixel bin averaging/interpolation + translucent area fill, and made SDR control changes auto-apply while streaming.

### Fixed
- **CIR Plot Scaling**: Normalized CIR plot vertical range dynamically relative to each frame's peak (`[peak - 37 dB, peak + 3 dB]`) instead of clamping against fixed `[-40, +5] dB`, fixing pinned flat top-edge curves.
- **UI Text Clipping & Korean Glyph Fallback**: Wrapped bottom-panel `4-Role EVS Modes`, `Legend`, `Service`, and `Units` lines so they never clip horizontally, and expanded ImGui Korean font glyph ranges with fullwidth forms (`～`, `％`, `（）`), `〜`, `℃`, `°`, `—`, `…`, `㎡`, and CJK punctuation so decoded bulletins no longer show `?` after numbers.

## [v0.1.3] - 2026-12-10

### Fixed
- **Shortwave DRM Channel Filtering & RTL-SDR Blog V4 Support**:
  - Added a 129-tap ±7.5 kHz Blackman-Harris channel LPF at 48 kHz in [`src/dsp_ddc.cpp`](src/dsp_ddc.cpp) (plus fixed a 48 kHz passthrough state-reset bug in `DspDdc::configure`) to reject strong adjacent-channel AM broadcast carriers that previously overloaded Dream's AGC (verified on live `6.14 MHz` RTL-SDR Blog V4 IQ with `+40.9 dB` `+15 kHz` adjacent AM interference).
  - Changed RTL-SDR default Direct Sampling mode to `Off (V4 / Upconv)` with automatic `Off` selection when a `Blog V4` device is chosen, and added `rtlsdr_get_tuner_gains` nearest-step snapping in [`src/sources/rtlsdr_source.cpp`](src/sources/rtlsdr_source.cpp).
  - Guarded Airspy HF+ startup attenuation in [`src/sources/airspyhf_source.cpp`](src/sources/airspyhf_source.cpp) so manual `Att dB` is not applied when `HF AGC` is enabled.
- **Windows Runtime DLL Bundling**: Windows release packages now include `librtlsdr` (with `libusb-1.0.dll`), `libairspyhf` (built from `airspy/airspyhf`), `libhackrf`, and `libsndfile` (with FLAC/Ogg/Vorbis/Opus transitive dependencies), add `librtlsdr-0.dll` / `libairspyhf-0.dll` / `libairspyhf-1.dll` / `libhackrf-0.dll` lookup candidates, and verify standalone `--list-backends` execution under a clean Windows `PATH`.
- **Console Noise**: Silenced harmless Dream startup codec probe logs (`No usable FAAD2/FAAC/Opus library found`, `FDK-AAC library found`) from `stderr` unless compiled with `-DKCBS2_DREAM_VERBOSE_CODECS` (EVS and FDK-AAC decoders remain statically built-in).

### Improved
- **Release Notes Automation**: GitHub Release workflows on `v*` tags now extract structured sections from `CHANGELOG.md` (with automatic `git log` commit fallback), include SHA-256 checksums, and append the full version diff link.

## [v0.1.2] - 2026-12-10

### Added
- **Cross-Platform Build Support (Linux / macOS / Windows)**:
  - Added unified dynamic-library loader [`src/platform_dynlib.h`](src/platform_dynlib.h) supporting `.so` (Linux), `.dylib` (macOS), and `.dll` (Windows) across IQ input backends.
  - Ported network IQ sockets (`src/sources/net_iq_source.cpp`) to Winsock2 on Windows and `SO_NOSIGPIPE` on macOS.
  - Added native OS file-open dialogs (`GetOpenFileNameA` on Windows, `osascript` on macOS, `zenity`/`kdialog`/`yad` + built-in ImGui browser on Linux), macOS OpenGL forward-compatibility context hints, and CJK UI fonts for Windows/macOS.
  - Added Windows `<chrono>` + `<thread>` implementation for Dream's `CPacer` (`third_party/dream/src/linux/Pacer.cpp`) and thread-safe `localtime_s` handling (`src/player_controller.cpp`).
- **GitHub Actions CI & Release Workflow**: Added [`.github/workflows/ci.yml`](.github/workflows/ci.yml) building `linux-x86_64` (`ubuntu-24.04`), `macos-arm64` (`macos-15`), and `windows-x86_64` (`windows-latest` MSYS2 UCRT64) binaries plus `.sha256` checksums.

### Fixed
- **macOS (`macos-arm64`) Linking**: Switched cross-language C/C++ `sdrpp_evs_*` and `sdrpp_tcx_*` TLS globals from C++ `thread_local` to `__thread` so AppleClang Mach-O exports global TLV symbols linkable from C (`libkcbs2_evs_dec.a`).
- **Windows (`windows-x86_64`) MSYS2 UCRT64 Build**:
  - Fixed MinGW-w64 (`__MINGW32__`) type guards in EVS (`typedef.h`, `basop_settings.h`, `g192.c`, `jbm_types.h`).
  - Added `WIN32_LEAN_AND_MEAN` to avoid C++17 `std::byte` vs `<rpcndr.h> byte` ambiguity, forced static `fdk-aac` via `CMP0077`, selected Dream's `soundnull` stub via `KCBS2_DREAM_NO_SOUND`, and added an OpenGL 1.1 fallback for `GL_CLAMP_TO_EDGE`.

## [v0.1.1] - 2026-12-10

### Added
- Root `LICENSE` (`GPL-2.0-or-later`) and updated third-party licensing notices in `README.md`.
- Live 4-role EVS decode screenshot (`docs/screenshot-main.png`) embedded in `README.md`.

## [v0.1.0] - 2026-12-10

### Added
- Initial public release of `kcbs2-drm-player`: standalone C++17/ImGui/OpenGL/PortAudio DRM+ player with 4-role EVS real-time solver, xHE-AAC (`fdk-aac`), live FFT/waterfall, constellation/CIR/SNR/FAC/SDC/text telemetry, CLI IQ verification (`--verify-iq`), and 7 IQ input backends.
