# Development History (`2026-11` – `2026-12`)

This standalone repository packages the KCBS-2 DRM / 4-Role EVS real-time engine originally developed inside our `sdrpp` fork into clean, inspectable milestone commits. The git commits `1..6` reconstruct the chronological breakthroughs recorded in our local engineering logs (`2026-11-07` through `2026-12-09`), followed by the new native desktop player (`commit 7`) and documentation (`commit 8`).

---

## Timeline of Milestones

### 1. DRM Fork Extraction & Private Container Anatomy (`2026-11-28` · Milestone Commit `feat(core)`)
- **Context**: Early exploration inside our `sdrpp` workspace (originating on macOS and migrated to Linux late November) integrated Dream DRM (`robustness mode B`, `10 kHz`) into an isolated `drm::Engine` (`core/engine.{h,cpp}`) decoupled from SDR++'s UI.
- **Finding**: Beneath DRM FAC/SDC signaling (`AD_DAB_SPEC_APP`), each 400 ms Data Unit (716 B) packs 20 frames of 20 ms 3GPP EVS 13.2 kbps audio in 4-frame cycles (`Roles 0..3`). Three consecutive phases form one **1,200 ms superframe** (60 frames) sharing a single selective-XOR mask (`11` encrypted bytes per `32 B` frame payload at offsets `1 + 3*j` for `j=0..10`; ToC byte 0 is unencrypted).
- **Cryptographic Dead End**: Before building signal-domain solvers, we ran `GF(2)` linear-rank, ANF, Berlekamp-Massey (`L/n = 0.5000`), and seed-window scans on recovered masks. No lightweight LFSR/stream-cipher shortcut existed—every real-time solution had to exploit **EVS bitstream & physical structure**.

### 2. Text Carousel & `KTK1` Language-Model Key Base (`2026-12-01` · Milestone Commit `feat(text-keys)`)
- Following `KoryoFront/kcbs2-drm-decode` and `martynw/kcbsdrm`, we implemented `DprkTextKeySolver` (`core/dprk_text_keys.{h,cpp}`, `core/kcbs_text_keys_data.h`) to recover the 16-byte tail key `ks[0..15]` from `DU[698..713]`:
  1. Zero-cost idle known plaintext (`0xFF` fill / `"TextMessage is sending..."` + CRC-16).
  2. Verified carousel collision cache.
  3. **`KTK1` Korean UTF-16LE bigram PMI beam search** (`beam=192`, `6,000` Hangul tokens + `prevUnit` continuity).
- This unlocked **~94% of non-idle superframes** in real time, yielding exact plaintexts for **Role 0 (all 11 bytes)** and **Role 1 (`j0..j4`, bits 8..111)**—leaving us with exact left/right physical anchor frames (`Role 0`, `Role 1`) instead of 44 blind bytes.

### 3. `TCX20` Exact 4-Role Solver via `ACcontextMapping` (`2026-12-02` · Milestone Commit `feat(tcx)`)
- Music and clean wide-spectrum segments frequently switch to `EVS TCX20` (`0xFD..0xFF`).
- In `core/dprk_tcx_rt.{h,cpp}`, we built an exact two-stage solver for Roles 1–3:
  1. Lock `j2..j7` via LTP/IGF parameters and MDCT spectral continuity against neighboring known Role 0 anchors.
  2. Hard-lock `(j8, j9)` using the arithmetic decoder's canonical termination boundary (`ACcontextMapping_enc.c` / bitstream boundary checks inside EVS).
  3. Bi-directional LSF log-spectral refinement on `(j0, j1)` while enforcing safe `tcxTotal >= 12` thresholds informed by `skgsara/kcbs-drm` E1 experiments.
- Result: bit-exact 4-role `TCX20` recovery across music and mixed broadcasts.

### 4. `ACELP` Speech `dec03 v3`, Role 3 `K=64`, and `ACELP×HQ` Cross-Check (`2026-12-03` · Milestone Commit `feat(acelp)`)
- Speech broadcasts are dominated by `EVS ACELP` (`0x50..0x63`). While `j3, j4, j6, j8` (fine FCB algebraic pulse positions) hit a physical-algebraic wall and BWE (`j10`) is suppressed cleanly, `(j0, j1)` LSF, `j2` pitch continuity, and `13-bit` `(j5, j7, j9)` gains carry clear physical continuity.
- After studying `skgsara/kcbs-drm`'s blind `vb05` failure mode (overfitting a speaker-specific `static` feature), we retrained `dec03` weights with `--signed --drop static`, expanded the Role 3 candidate pool from `K=32` to `K=64`, and connected `ACELP` with `HQ` Stage-1 cross-mode validation (`hq_rescued`).
- Observed real-capture accuracy jumped from `v2` (`39/44`, `37/44` on `part-06`) to **`44/44` & `42–43/44`** (`18/18` on `3205-opening-60s`, **`110/110`** on `part-01`), with `310–345 ms` mean runtime (`< 365 ms` max vs. `1,200 ms` superframe budget) and **`clips=0`**.

### 5. `HQ_CORE` Real-Time `Stage-1 marginJ01 + H3` Synthesis (`2026-12-03` – `2026-12-06` · Milestone Commit `feat(hq)`)
- Pure music/chorus frames (`HQ_CORE`, `0xF8..0xFA`) cannot brute-force full TCQ arithmetic decoding in < 1.2 s.
- Instead of brute-forcing TCQ or using stock PLC (`LSD = 10.33 dB`, `rms_ratio = 0.807`), we proved:
  - Role 1's partial `ks[11..15]` recovers valid 22-band log2 envelopes **532/532 (100%)**.
  - An 8-thread Stage-1 beam (`12→12→8→4`) gated by distinct-`(j0, j1)` runner-up separation `marginJ01` (`>= 0.25`, `>= 0.30` for `< 6` frames) locks `(j0..j3)` (`90.3%` exact-4, envelope MAE `0.0884 log2`, `~32–40 ms` per superframe).
  - Our **H3 synthesis** (`hq_ecu -> edct` normalized band-by-band to recovered `Ep[k]`) reduced LSD by **1.83 dB** (to `8.50 dB`) and restored `rms_ratio = 1.000`, expanding decoded HQ frames on music clip `part-02` by **3.76×** (`1109 → 4168`).
- Cross-date regression on **December 6, 2026** captures (`data-dec06-m1-block1`, `block2`, `300s` clips at `6140` & `3205 kHz`) confirmed `98–100%` ACELP pass rates, `~330 ms` mean ACELP + `~39 ms` mean HQ latency, crisp Korean weather text, and `clips=0`.

### 6. Standalone Multi-Source Desktop Player & Release (`2026-12-09` · Milestone Commits `feat(player)` & `docs`)
- Built `kcbs2-drm-player` as a clean standalone native C++17 GUI (`GLFW + OpenGL3 + Dear ImGui + PortAudio + FFTW3`) supporting IQ files, `RTL-SDR`, `USRP B210`, `Airspy HF+`, `HackRF One`, and `UberSDR / KiwiSDR / rtl_tcp` network IQ streams, along with `--verify-iq` automated regression verification.
