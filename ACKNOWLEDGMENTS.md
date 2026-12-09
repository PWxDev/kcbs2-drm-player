# Acknowledgments, Inspirations & Technical Comparison

`kcbs2-drm-player` builds directly on foundational open research published by three pioneering GitHub KCBS-2 DRM efforts and open-source SDR/codec communities. We want to explicitly credit what each upstream project discovered and where our own C++ real-time implementation diverged to push end-to-end live audio playback across the finish line.

---

## 1. Upstream Reference Projects & Specific Inspirations

### [`KoryoFront/kcbs2-drm-decode`](https://github.com/KoryoFront/kcbs2-drm-decode)
**What they discovered first & taught us:**
- **First discovery of the container & key-reuse flaw**: Independently confirmed as the earliest public discoverer (explicitly credited in `martynw/kcbsdrm`'s `FINDINGS_SUMMARY_2026-11-26.md`) of:
  1. The 1.2-second 3-phase superframe clock counter (`DU[664..667]`).
  2. Sparse selective-XOR encryption (`bytes 0, 3, ..., 30` of each 32-byte frame).
  3. **Text-tail → audio key reuse**: uncovering that `DU[698..713]` shares the exact same `ks[0..15]` mask as **Role 0 (all 11 bytes)** and **Role 1 (bytes 0, 3, 6, 9, 12)**, demonstrated first via March 2026 sign-on idle packets (`0xFF` / `"TextMessage is sending..."`).
  4. **Codec identification**: Earliest identification of the 3GPP **EVS 13.2 kbps** 32-byte/20 ms codec frames inside the private DRM data stream.

### [`martynw/kcbsdrm`](https://github.com/martynw/kcbsdrm)
**What they discovered & taught us:**
- Earliest public continuous collection and Dream DRM demodulation corpus (`patches/dream`, starting June 2026), systematically ruling out false-positive audio codecs (including documenting an honest audit of an earlier refuted vocoder hypothesis).
- **November 2026 continuous non-idle text breakthrough**: Solved the variable-length UTF-16LE Korean record syntax, CRC-16 validation, and multi-receiver capture merging when KCBS-2 stopped sending March-style idle blocks—making high-rate recovery of `ks[0..15]` practical on everyday live broadcasts.

### [`skgsara/kcbs-drm`](https://github.com/skgsara/kcbs-drm)
**What they contributed & taught us:**
- Rich, precisely receipted public multi-day/multi-receiver IQ datasets (`data-nov28`, `data-nov29`, `data-dec03`, `data-dec04`, `data-dec06-m1-block1/2`, `data-dec08-m1-block3`) plus measured masks across Roles 1–3 (`ks[16..43]`).
- Empirical validation benchmarks and blind-test pitfalls that directly shaped our C++ tuning:
  - **E1 leak-threshold discipline** for `TCX20` (`m >= 6` safety floor, no reckless blind `j9` release).
  - **The `vb05` overfitting warning**: Discovering that a speaker-specific `static` feature could inflate training accuracy while collapsing on unseen speakers led directly to our `--signed --drop static` **ACELP `dec03 v3`** retraining (`98–100%` Role 2/3 generalization on unseen Dec 6 broadcasts).

### Foundational Open-Source Upstream Software
- **Dream DRM Receiver (`third_party/dream`)**: DRM OFDM synchronization, FAC/SDC/MSC channel decoding, constellation/CIR telemetry, and CRC verification.
- **SDR++ (`Ryzerth/SDRPlusPlus`)**: Modular receiver architecture and Dear ImGui visualization conventions (`third_party/imgui` v1.87).
- **3GPP TS 26.443 EVS, Fraunhofer FDK-AAC, SpeexDSP, FFTW3, PortAudio, OpenSSL, GLFW**.

---

## 2. Our Independent Technical Route & Strengths

While offline Python pipelines excelled at forensic exploration and multi-pass archival batch renders, our project pursued a different engineering goal: **a zero-batching, sub-superframe real-time C++ decoder & desktop radio player**.

| Dimension | Offline Python Research Workflows | Our `kcbs2-drm-player` / C++ Real-Time Route |
| :--- | :--- | :--- |
| **Execution Model** | Multi-stage Python orchestration + Dream/EVS subprocesses & offline WAV passes | **Single-process native C++17 streaming engine** (`drm::Engine`) fed live at `48 kHz` |
| **Latency Budget** | Minutes / offline batch | **`~330 ms` ACELP + `~39 ms` HQ mean per `1,200 ms` superframe** (`> 3×` real-time headroom) |
| **`TCX20` Solver** | Empirical mask matching / analysis | **Exact real-time 4-role `ACcontextMapping` canonical-termination solver** (`dprk_tcx_rt.cpp`) + LSF refinement |
| **`ACELP` Solver** | Experimental multi-pass scoring | **`dec03 v3` (`--signed --drop static`) + Role 3 `K=64` + `ACELP×HQ` cross-mode rescue** (`98–100%` on unseen Dec 6 captures) |
| **`HQ_CORE` Music** | Seconds-long TCQ search or PLC drop | **Stage-1 `marginJ01` 8-thread beam (~35 ms) + `H3` (`hq_ecu -> edct` normalized to `Ep[k]`)**, cutting LSD by `1.83 dB` with `rms_ratio = 1.000` & **`clips = 0`** |
| **Text Key Solver** | Multi-file corpus alignment | **Real-time `KTK1` UTF-16LE bigram beam (`beam=192`) + carousel collision cache** (~94% superframes live) |
| **Live Usability** | CLI scripts producing post-hoc WAVs | **Full desktop SDR player**: 6 IQ backends (`IQ File`, `RTL-SDR`, `USRP B210`, `Airspy HF+`, `HackRF`, `UberSDR/KiwiSDR/rtl_tcp`), live FFT/waterfall, constellations, CIR, 4-role mode matrix, and live Hangul subtitles |
