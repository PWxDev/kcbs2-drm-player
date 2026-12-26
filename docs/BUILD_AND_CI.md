# Build, Runtime Dependencies & CI

This document covers CMake targets, compile-time vs. runtime-loaded dependencies, platform-specific workarounds, and the GitHub Actions release pipeline. See [../AGENTS.md](../AGENTS.md) for engineering invariants.

## 1. Compile-Time Dependencies

| Platform | Toolchain | Required Packages |
| :--- | :--- | :--- |
| **Linux** (`x86_64`) | GCC/Clang + Make/Ninja | `build-essential`, `cmake`, `pkg-config`, `libfftw3-dev`, `portaudio19-dev`, `libglfw3-dev`, `libssl-dev`, `zlib1g-dev`, `libgl1-mesa-dev` (recommended runtime font: `fonts-noto-cjk`) |
| **macOS** (`arm64`) | AppleClang + Make/Ninja | Homebrew: `cmake`, `pkg-config`, `fftw`, `portaudio`, `glfw`, `openssl@3` |
| **Windows** (`x86_64`) | MSYS2 UCRT64 GCC + Ninja | `mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,fftw,portaudio,glfw,openssl,zlib}` (plus `rtl-sdr`, `hackrf`, `libsndfile`, `libusb` for runtime DLL bundling) |

## 2. CMake Architecture

### Root ([../CMakeLists.txt](../CMakeLists.txt))
- Enforces `C++17` and exports `compile_commands.json`.
- Generates `${CMAKE_CURRENT_BINARY_DIR}/generated/version_info.h` at configure time from `git describe --tags --always --dirty`, `git rev-parse --short HEAD`, and `GITHUB_RUN_NUMBER` (used by window title, top-bar badge, and `-V/--version`).
- Builds `kcbs2_imgui` static library (`third_party/imgui` v1.87 + GLFW/OpenGL3 backends) and executable `kcbs2-drm-player`.
- On Windows (`WIN32`), links `ws2_32` and `comdlg32`.

### Core ([../core/CMakeLists.txt](../core/CMakeLists.txt))
- **`fdk-aac`**: Built statically (`CMAKE_POLICY_DEFAULT_CMP0077 NEW`, `BUILD_SHARED_LIBS OFF`). Headers are staged under `${CMAKE_CURRENT_BINARY_DIR}/include/fdk-aac/`.
- **`kcbs2_evs_dec`**: Compiles `third_party/evs/{lib_com,lib_dec}/*.c` plus `ACcontextMapping_enc.c` and `ari_enc.c`. Renames `exp2*_tab_long` symbols to avoid collisions and enforces `-ffp-contract=off` on AppleClang/Clang/GCC.
- **`kcbs2_drm_core`**: Links Dream (`third_party/dream`), SpeexDSP resampler, `fdk-aac`, `kcbs2_evs_dec`, `fftw3` (double precision), `zlib`, and threads. Defines `SDRPP_DRM_SPEEX_RESAMPLE`, `HAVE_LIBFDK_AAC`, `HAVE_USAC`, `HAVE_LIBZ`, `KCBS2_DREAM_NO_SOUND` (suppresses Dream audio/probe noise unless `-DKCBS2_DREAM_VERBOSE_CODECS` is added), and `WIN32_LEAN_AND_MEAN` on Windows. Generates `speexdsp_config_types.h` on Linux.

## 3. Runtime-Loaded Backends ([../src/platform_dynlib.h](../src/platform_dynlib.h))

Hardware SDR drivers and `libsndfile` are loaded dynamically at startup (`dlopen` / `LoadLibraryA`) so the binary runs without optional hardware libraries installed:

| Backend | Linux (`dlopen`) | macOS (`dlopen`) | Windows (`LoadLibraryA`) |
| :--- | :--- | :--- | :--- |
| **File (`.flac`/`.wav`)** | `libsndfile.so.1`, `libsndfile.so` | `libsndfile.1.dylib`, `libsndfile.dylib` (+ Homebrew prefixes) | `libsndfile-1.dll`, `sndfile.dll` |
| **RTL-SDR** | `librtlsdr.so.0`, `librtlsdr.so` | `librtlsdr.0.dylib`, `librtlsdr.dylib` (+ Homebrew prefixes) | `rtlsdr.dll`, `librtlsdr.dll`, `librtlsdr-0.dll` |
| **USRP / UHD** | `libuhd.so.4.9.0`, `libuhd.so` | `libuhd.dylib` (+ Homebrew prefixes) | `uhd.dll`, `libuhd.dll` |
| **Airspy HF+** | `libairspyhf.so.1`, `libairspyhf.so.0`, `libairspyhf.so` | `libairspyhf.1.dylib`, `libairspyhf.0.dylib`, `libairspyhf.dylib` (+ Homebrew prefixes) | `airspyhf.dll`, `libairspyhf.dll`, `libairspyhf-0.dll`, `libairspyhf-1.dll` |
| **HackRF** | `libhackrf.so.0`, `libhackrf.so` | `libhackrf.0.dylib`, `libhackrf.dylib` (+ Homebrew prefixes) | `hackrf.dll`, `libhackrf.dll`, `libhackrf-0.dll` |

## 4. Platform-Specific Build & Packaging Notes

### macOS (`arm64`)
- Export `PKG_CONFIG_PATH="$(brew --prefix)/lib/pkgconfig:${PKG_CONFIG_PATH:-}"` and pass `-DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"` when configuring CMake.
- Cross-language TLS variables shared between C++ (`core/dprk_*_rt.cpp`) and C (`third_party/evs/`) must use `__thread` rather than `thread_local` for AppleClang Mach-O linking.
- Uses OpenGL 3.2 forward-compatible core profile hints, `osascript` native file dialog fallback, `SO_NOSIGPIPE` on network sockets, and macOS CJK font fallback (`AppleSDGothicNeo` / system fonts).

### Windows (`MSYS2 UCRT64`)
- Configure with `-G Ninja` under the `UCRT64` MSYS2 shell.
- **Airspy HF+ DLL**: MSYS2 UCRT64 does not ship `libairspyhf`, and upstream `airspyhf`'s top-level CMake searches for legacy `pthreadGC2.dll`. CI builds `libairspyhf` directly as a subdirectory (`-DCMAKE_POLICY_VERSION_MINIMUM=3.5`) to produce `libairspyhf*.dll`.
- **Bundling DLLs**: CI explicitly copies `librtlsdr*.dll`, `libhackrf*.dll`, `libsndfile*.dll`, and `*airspyhf*.dll`, then runs an iterative `ldd` closure over the `.exe` and copied DLLs to pull transitive `/ucrt64/bin/*.dll` dependencies (such as `libusb-1.0.dll`, `libFLAC`, `libvorbis`, `libopus`).
- **Standalone verification**: CI tests the packaged directory with a stripped `PATH`:
  ```bash
  PATH="/c/Windows/System32:/c/Windows" ./kcbs2-drm-player.exe --check-package
  ```
- Source compatibility notes: `WIN32_LEAN_AND_MEAN` avoids `std::byte` vs. `<rpcndr.h>` `byte` conflicts; `ui_app.cpp` provides an OpenGL 1.1 fallback for `GL_CLAMP_TO_EDGE`; `net_iq_source.cpp` uses Winsock2; `player_controller.cpp` uses `localtime_s`.

## 5. CI & Release Workflow ([../.github/workflows/ci.yml](../.github/workflows/ci.yml))

- **Matrix**: Builds `linux-x86_64` (`ubuntu-24.04`), `macos-arm64` (`macos-15`), and `windows-x86_64` (`windows-latest` + `msys2/setup-msys2@v2`) with `fetch-depth: 0` so `git describe` resolves version tags accurately.
- **Validation & Checksums**: Every job runs `--list-backends` on the built binary and emits `.tar.gz` / `.zip` archives alongside `.sha256` files.
- **Tag Releases (`refs/tags/v*`)**: Downloads all three platform artifacts, extracts the matching `## [vX.Y.Z]` section from [../CHANGELOG.md](../CHANGELOG.md) (falling back to `git log` if absent), appends SHA-256 checksums and a compare link, and creates/updates the GitHub Release.

## 6. Testing inputs

Install Python 3, libsndfile and the OpenSSL command-line tools. Configure with
-DKCBS2_INPUT_TESTS=ON and run the following after building.

    ctest --test-dir build --output-on-failure

Tests generate tiny synthetic samples and an ephemeral local certificate in the
build directory. Network tests bind only to loopback. The backend probe enumerates devices without starting reception. No radio is needed.
Use a locally held ordinary DRM capture for an additional playback check.

    ./build/kcbs2-drm-player --verify-iq recording.wav --max-sec 20

Use --offset-hz for off-center captures. Use --lpf-hz to set a manual filter half-width in Hz.
Check FAC, SDC, PCM count, clips and drops. The synthetic tests do not replace
device or playback validation. The Windows package check requires libsndfile,
RTL-SDR, Airspy HF+ and HackRF. UHD remains optional.
