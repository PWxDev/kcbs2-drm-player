# kcbs2-drm-player

[PWxDev](https://github.com/PWxDev/kcbs2-drm-player) · [Authors](AUTHORS.md) · [Windows guide](docs/WINDOWS.md)

A standalone, native C++17 desktop player and real-time decoder for **KCBS-2** (`조선중앙제2라지오방송`) DRM shortwave transmissions (`3205 kHz` / `6140 kHz`), extracted from our `sdrpp` research workspace into an independent cross-source OpenGL / Dear ImGui / PortAudio application.

Instead of offline Python batch scripts, `kcbs2-drm-player` runs the full **DRM Mode B → 716 B DU → 1,200 ms 4-Role EVS 13.2 kbps** decryption and synthesis pipeline in real time (~330 ms mean vs. 1,200 ms superframe budget), complete with live RF FFT, waterfall, constellations, channel impulse response, 4-role EVS mode telemetry, and Korean UTF-16LE live subtitles.

![KCBS2 DRM Player running live 4-role EVS decode](docs/screenshot-main.png)

---

## Features

### Multiple IQ Input Backends
All hardware and audio-container libraries are loaded cleanly at runtime via `dlopen` (so the binary compiles without every vendor `-dev` package installed and adapts automatically to installed libraries):

1. **Local IQ Files**: `.cf32` / `.raw` / `.iq` (float32 stereo), `.cs8` (signed 8-bit), `.cs16`, `.cu8`, and `.flac` / `.wav` (via `libsndfile.so.1`, compatible with UberSDR `iq48` FLAC and KiwiSDR IQ WAV recordings), with seek, pause/resume, loop, and playback speed (`0.5x`–`4x`).
2. **RTL-SDR** (`librtlsdr.so.0`): configurable sample rate, manual/AGC gain, and Q-branch direct sampling (`0=Off, 1=I, 2=Q`) for HF (`3205` / `6140 kHz`).
3. **USRP B210 / UHD** (`libuhd.so` C API): device args, clock source, RX antenna, sample rate, center frequency, and gain.
4. **Airspy HF+ / Discovery** (`libairspyhf.so.1`): `192` / `768 kSPS`, HF AGC, HF LNA, and attenuator control.
5. **HackRF One** (`libhackrf.so.0`): `2` / `4 MSPS`, LNA, VGA, and RF amp control.
6. **Network IQ** (POSIX sockets + OpenSSL):
   - **UberSDR** WebSocket (`ws://` and `wss://` `/ws?...&mode=iq48`)
   - **KiwiSDR** WebSocket IQ mode (`ws://host:port/<ts>/SND`)
   - **`rtl_tcp`** (`tcp://host:port`)

### Input controls

- **LPF → Auto** starts at ±7.5 kHz and widens to ±15 kHz for 18/20 kHz DRM when the input rate is at least 32 kHz and valid FAC signals wide occupancy. Existing manual settings are preserved.
- **Retry** applies to the next network start. It defaults to off. With Retry enabled the player backs off from 1 to 30 seconds on disconnection. Check the displayed server error before retrying authentication or certificate failures.
- **Refresh audio** reopens the output after a device change.

### Real-Time Signal Processing & Visualization
- **DDC & Anti-Alias Resampler (`src/dsp_ddc.*`)**: NCO frequency translation + cascaded Blackman-Harris windowed-sinc FIR decimation + SpeexDSP resampling to `48,000 Hz`.
- **RF FFT + Waterfall (`src/fft_waterfall.*`)**: `2048`-point FFTW3 float spectrum + `512`-row RGBA scrolling waterfall, `10 kHz` DRM passband overlay, and click-to-tune offset.
- **Audio Output & Recorder (`src/audio_out.*`)**: `48 kHz` stereo PortAudio sink + optional 16-bit PCM WAV recording.
- **Decode Details UI (`src/ui_app.cpp`)**:
  - Sync pills (`TIME`, `FAC`, `SDC`, `AUDIO`, `EVS`)
  - RF & decoder telemetry (`SNR`, frequency offset, `FAC`/`SDC` frame counters, QAM modes, RMS, AGC, clip counter)
  - Live **FAC / SDC / MSC Constellations** & **Channel Impulse Response (CIR)** with guard interval
  - **4-Role EVS Mode Timeline** (`Role 0..3`, 120 rolling superframes color-coded by `HQ` / `TCX20` / `ACELP` / `Inact` + recovery flag)
  - **Live Korean UTF-16LE Subtitles & History Log** (rendered with `NotoSansCJK` when installed)

### Real-Time KCBS-2 Decryption & Recovery Pipeline (`core/`)
- **`DprkTextKeySolver` (`core/dprk_text_keys.*`)**: Recovers `ks[0..15]` from idle packets, carousel collision cache, and `KTK1` Hangul bigram beam search — unlocking Role 0 (11/11 bytes) and Role 1 (`j0..j4`).
- **`DprkTcxRtSolver` (`core/dprk_tcx_rt.*`)**: Exact 4-role blind solver for `TCX20` (`0xFD..0xFF`) using arithmetic-coder `ACcontextMapping` canonical termination constraints + LTP/IGF/MDCT continuity + LSF refinement.
- **`DprkAcelpRtSolver` (`core/dprk_acelp_rt.*`)**: `ACELP` (`0x50..0x63`) `dec03 v3` solver (`--signed --drop static`), expanded Role 3 candidate pool (`K=64`), joint `(j0, j1)` + pitch/gain solving + `ACELP×HQ` cross-mode verification and rescue.
- **`DprkHqRtSolver` (`core/dprk_hq_rt.*`)**: `HQ_CORE` (`0xF8..0xFA`) Stage-1 8-thread `(p0, p3, p6, p9)` beam (`marginJ01` gated) + **H3 synthesis** (`hq_ecu -> edct` normalized per-band to `Ep[k]`).

---

## Build Requirements & CI Artifacts

Prebuilt binaries for **Linux (`x86_64`)**, **macOS (`arm64`)**, and **Windows (`x86_64` MSYS2 UCRT64)** are built automatically via [`.github/workflows/ci.yml`](.github/workflows/ci.yml) on every push to `main` and attached to tagged releases (`v*`).

### Linux (Ubuntu / Debian)

```bash
sudo apt install build-essential cmake pkg-config \
  libfftw3-dev portaudio19-dev libglfw3-dev libssl-dev zlib1g-dev \
  libgl1-mesa-dev fonts-noto-cjk

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

### macOS (Homebrew)

```bash
brew install cmake pkg-config fftw portaudio glfw openssl@3
export PKG_CONFIG_PATH="$(brew --prefix)/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
cmake --build build -j$(sysctl -n hw.ncpu)
```

### Windows (MSYS2 UCRT64)

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,fftw,portaudio,glfw,openssl,zlib}
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

Optional runtime SDR/container shared libraries loaded dynamically at startup (`dlopen` on Linux/macOS, `LoadLibraryA` on Windows):
`libsndfile`, `librtlsdr`, `libuhd`, `libairspyhf`, `libhackrf`.

---

## Usage

### Launch Desktop Player

```bash
./build/kcbs2-drm-player
# Or open directly with an IQ file:
./build/kcbs2-drm-player /path/to/capture.cf32
```

### Probe Installed Backends

```bash
./build/kcbs2-drm-player --list-backends
```

### Headless End-to-End IQ Verification

```bash
./build/kcbs2-drm-player --verify-iq /path/to/capture.cf32 --rate 48000 --max-sec 15
```

Example observed run (`15s` slice of `7l4iou_200_260s.cf32`):

```text
elapsed_ms=3599.41 rate=48000 FAC=33/35 SDC=12/14 SNR=13.58dB sync=1 pcm_samples=422400 rms=0.027887 clips=0 evs_frames=440 fft_frames=351 fft_peak=-3.58dBFS@3.213MHz drops=0
service id=0xa00002 label=[조선중앙제2라지오방송] codec=[EVS 13.2k (4-Role RT + Text)]
text_header=[Units 22 | Keyed 3+3+0/9 (Carousel 0) | SF 0x029FA867 | HQ 7% TCX 92% ACELP 0%]
latest_text=[부터 7~10㎧로 불고 물결은 2~3m로 높다가 0.5~2m로 일겠으며 흐렸다가 개]
```

And full cross-date regression on fresh December 6, 2026 UberSDR `iq48` captures (`data-dec06-m1-block1` & `block2`, 300s clips):
- `dec06_b1_6140`: `FAC=747/749`, `SNR=18.86 dB`, `clips=0`, ACELP `r2=99/101` (`98.0%`), `r3=100/101` (`99.0%`), `hq_rescued=3`, `solve_ms max=358.05 ms` (< `1200 ms`), HQ `r2=63/78`, `r3=69/76`, `mean=39.02 ms`.
- `dec06_b1_3205`: `FAC=746/749`, `SNR=14.35 dB`, `clips=0`, ACELP `r2=70/70` (`100.0%`), `r3=69/70` (`98.6%`), `hq_rescued=3`, `solve_ms max=359.99 ms`, HQ `r2=49/59`, `r3=53/57`, `mean=39.83 ms`.
- `dec06_b2_3205` (music/TCX+HQ mix): `FAC=742/745`, `SNR=15.10 dB`, `clips=0`, HQ `r2=27/31`, `r3=23/29`, `mean=32.67 ms`.

---

## Origin, History & Attribution

- See [HISTORY.md](HISTORY.md) for the chronological milestone narrative (Nov–Dec 2026) explaining how this repository was extracted from our `sdrpp` research workspace.
- See [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md) for detailed attribution to `KoryoFront/kcbs2-drm-decode`, `martynw/kcbsdrm`, `skgsara/kcbs-drm`, and upstream DSP libraries, as well as a clear comparison of upstream inspirations vs. our independent real-time C++ techniques.

---

## License & Third-Party Notices

`kcbs2-drm-player` (`src/` and `core/`) is licensed under the **GNU General Public License v2.0 or later (GPL-2.0-or-later)** — see [LICENSE](LICENSE), matching the statically linked Dream DRM receiver (`GPL-2.0+`) and upstream SDR++ `radio` module lineage.

Bundled third-party components retain their original notices and respective licenses:
- **`third_party/dream/`**: Dream DRM receiver sources (**GPL-2.0-or-later**; see `third_party/dream/COPYING` and `third_party/dream/SDRPP-NOTICE.md`).
- **`third_party/fdk-aac/`**: Fraunhofer FDK AAC Codec Library (`third_party/fdk-aac/NOTICE` and `third_party/fdk-aac/SDRPP-NOTICE.md`).
- **`third_party/speexdsp/`**: SpeexDSP resampler (**BSD-3-Clause**).
- **`third_party/imgui/`**: Dear ImGui v1.87 (**MIT**).
- **`third_party/evs/`**: 3GPP TS 26.443 Floating-Point EVS reference C sources (subject to 3GPP reference software terms / proprietary notice in those headers; verify redistribution permissions in your jurisdiction before commercial distribution).
