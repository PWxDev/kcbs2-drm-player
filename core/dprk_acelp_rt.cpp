#include "dprk_acelp_rt.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <thread>
#include <vector>

#include "dprk_acelp_tables.h"

extern "C" {
#include "options.h"
#include "cnst.h"
#include "prot.h"
#include "rom_com.h"
}
#undef min
#undef max
#undef SWAP

extern "C" {
thread_local int sdrpp_evs_early_stage = 0;
thread_local int sdrpp_evs_captured_valid = 0;
thread_local int sdrpp_evs_captured_ber = 0;
thread_local int sdrpp_evs_captured_ct = 0;
thread_local float sdrpp_evs_captured_lsf[16]{};
thread_local float sdrpp_evs_captured_es = 0.0f;
thread_local float sdrpp_evs_captured_sf0_pit = 0.0f;
thread_local int sdrpp_evs_partial_mode = 0;
thread_local float* sdrpp_evs_lsf_sweep_out = nullptr;
thread_local int sdrpp_evs_lsf_presort_inv = 0;
thread_local int sdrpp_evs_lsf_captured_inv = 0;
thread_local int sdrpp_evs_hq_env_only = 0;
thread_local int sdrpp_evs_hq_valid = 0;
thread_local int sdrpp_evs_hq_clas = 0;
thread_local int sdrpp_evs_hq_trans = 0;
thread_local int sdrpp_evs_hq_bands = 0;
thread_local int sdrpp_evs_hq_env_end = 0;
thread_local float sdrpp_evs_hq_env[32]{};
thread_local int sdrpp_evs_hq_sweep_j = -1;
thread_local float* sdrpp_evs_hq_sweep_out = nullptr;
thread_local int sdrpp_evs_hq_synth_mode = 3;
thread_local int sdrpp_evs_hq_ecu_prev_bfi = 0;
thread_local const float* sdrpp_evs_hq_ecu_mdct_ptr = nullptr;
}

namespace drm {

namespace {

inline bool isAcelpHdr(uint8_t h) { return h >= 0x50 && h <= 0x63; }
inline bool isGscHdr(uint8_t h) { return h >= 0x70 && h <= 0x7F; }
inline bool isAcelpOrGscHdr(uint8_t h) { return isAcelpHdr(h) || isGscHdr(h); }

void applyMask(const uint8_t raw[33], const uint8_t mask11[11], uint8_t out[33]) {
    std::memcpy(out, raw, 33);
    for (int i = 0; i < 11; ++i) {
        out[1 + 3 * i] ^= mask11[i];
    }
}

struct AcelpAnchor {
    bool valid = false;
    bool ber = false;
    float lsf[16]{};
    float sf0Pit = 0.0f;
    float esPred = 0.0f;
};

struct LsfSnap {
    short last_codec_mode{};
    long last_total_brate{};
    long last_total_brate_ber{};
    long last_core_brate{};
    short extl{};
    short last_extl{};
    long extl_brate{};
    float tilt_code{};
    float stab_fac{};
    float stab_fac_smooth{};
    short mid_lsf_int{};
    short safety_net{};
    short GSC_noisy_speech{};
    short Last_GSC_noisy_speech_flag{};
    short last_good{};
    float bfi_pitch{};
    short bfi_pitch_frame{};
    float old_pitch_buf[2 * NB_SUBFR16k + 2]{};
    short upd_cnt{};
    float lsfoldbfi0[M]{};
    float lsfoldbfi1[M]{};
    short last_L_frame{};
    short last_L_frame_ori{};
    float mem_preemp_preQ{};
    short last_nq_preQ{};
    short use_acelp_preq{};
    short last_ppp_mode_dec{};
    short ppp_mode_dec{};
    short last_nelp_mode_dec{};
    short nelp_mode_dec{};
    float prev_gain_pit_dec{};
    float prev_tilt_code_dec{};
    float tilt_code_dec[NB_SUBFR16k]{};
    short clas_dec{};
    short last_con_tcx{};
    short rate_switching_reset{};
    short relax_prev_lsf_interp{};
    float lsf_old[M]{};
    float lsp_old[M]{};
    float mem_MA[M]{};
    float mem_AR[M]{};
    float lsf_adaptive_mean[M]{};
    short core{};
    short last_core{};
    short prev_last_core{};
    short codec_mode{};
    long core_brate{};
    long total_brate{};
    short L_frame{};
    int sr_core{};
    short fscale{};
    short fscale_old{};
    short bwidth{};
    short bfi{};
    short prev_bfi{};
    short old_bfi_cnt{};
    short nbLostCmpt{};
    short BER_detect{};
    short ini_frame{};
    short next_bit_pos{};
    int reset_mem_AR{};
};

void saveSnap(const Decoder_State& st, LsfSnap& s) {
    s.last_codec_mode = st.last_codec_mode;
    s.last_total_brate = st.last_total_brate;
    s.last_total_brate_ber = st.last_total_brate_ber;
    s.last_core_brate = st.last_core_brate;
    s.extl = st.extl;
    s.last_extl = st.last_extl;
    s.extl_brate = st.extl_brate;
    s.tilt_code = st.tilt_code;
    s.stab_fac = st.stab_fac;
    s.stab_fac_smooth = st.stab_fac_smooth;
    s.mid_lsf_int = st.mid_lsf_int;
    s.safety_net = st.safety_net;
    s.GSC_noisy_speech = st.GSC_noisy_speech;
    s.Last_GSC_noisy_speech_flag = st.Last_GSC_noisy_speech_flag;
    s.last_good = st.last_good;
    s.bfi_pitch = st.bfi_pitch;
    s.bfi_pitch_frame = st.bfi_pitch_frame;
    std::memcpy(s.old_pitch_buf, st.old_pitch_buf, sizeof(s.old_pitch_buf));
    s.upd_cnt = st.upd_cnt;
    std::memcpy(s.lsfoldbfi0, st.lsfoldbfi0, sizeof(s.lsfoldbfi0));
    std::memcpy(s.lsfoldbfi1, st.lsfoldbfi1, sizeof(s.lsfoldbfi1));
    s.last_L_frame = st.last_L_frame;
    s.last_L_frame_ori = st.last_L_frame_ori;
    s.mem_preemp_preQ = st.mem_preemp_preQ;
    s.last_nq_preQ = st.last_nq_preQ;
    s.use_acelp_preq = st.use_acelp_preq;
    s.last_ppp_mode_dec = st.last_ppp_mode_dec;
    s.ppp_mode_dec = st.ppp_mode_dec;
    s.last_nelp_mode_dec = st.last_nelp_mode_dec;
    s.nelp_mode_dec = st.nelp_mode_dec;
    s.prev_gain_pit_dec = st.prev_gain_pit_dec;
    s.prev_tilt_code_dec = st.prev_tilt_code_dec;
    std::memcpy(s.tilt_code_dec, st.tilt_code_dec, sizeof(s.tilt_code_dec));
    s.clas_dec = st.clas_dec;
    s.last_con_tcx = st.last_con_tcx;
    s.rate_switching_reset = st.rate_switching_reset;
    s.relax_prev_lsf_interp = st.relax_prev_lsf_interp;
    std::memcpy(s.lsf_old, st.lsf_old, sizeof(s.lsf_old));
    std::memcpy(s.lsp_old, st.lsp_old, sizeof(s.lsp_old));
    std::memcpy(s.mem_MA, st.mem_MA, sizeof(s.mem_MA));
    std::memcpy(s.mem_AR, st.mem_AR, sizeof(s.mem_AR));
    std::memcpy(s.lsf_adaptive_mean, st.lsf_adaptive_mean, sizeof(s.lsf_adaptive_mean));
    s.core = st.core;
    s.last_core = st.last_core;
    s.prev_last_core = st.prev_last_core;
    s.codec_mode = st.codec_mode;
    s.core_brate = st.core_brate;
    s.total_brate = st.total_brate;
    s.L_frame = st.L_frame;
    s.sr_core = st.sr_core;
    s.fscale = st.fscale;
    s.fscale_old = st.fscale_old;
    s.bwidth = st.bwidth;
    s.bfi = st.bfi;
    s.prev_bfi = st.prev_bfi;
    s.old_bfi_cnt = st.old_bfi_cnt;
    s.nbLostCmpt = st.nbLostCmpt;
    s.BER_detect = st.BER_detect;
    s.ini_frame = st.ini_frame;
    s.next_bit_pos = st.next_bit_pos;
    s.reset_mem_AR = st.reset_mem_AR;
}

void restoreSnap(Decoder_State& st, const LsfSnap& s) {
    st.last_codec_mode = s.last_codec_mode;
    st.last_total_brate = s.last_total_brate;
    st.last_total_brate_ber = s.last_total_brate_ber;
    st.last_core_brate = s.last_core_brate;
    st.extl = s.extl;
    st.last_extl = s.last_extl;
    st.extl_brate = s.extl_brate;
    st.tilt_code = s.tilt_code;
    st.stab_fac = s.stab_fac;
    st.stab_fac_smooth = s.stab_fac_smooth;
    st.mid_lsf_int = s.mid_lsf_int;
    st.safety_net = s.safety_net;
    st.GSC_noisy_speech = s.GSC_noisy_speech;
    st.Last_GSC_noisy_speech_flag = s.Last_GSC_noisy_speech_flag;
    st.last_good = s.last_good;
    st.bfi_pitch = s.bfi_pitch;
    st.bfi_pitch_frame = s.bfi_pitch_frame;
    std::memcpy(st.old_pitch_buf, s.old_pitch_buf, sizeof(s.old_pitch_buf));
    st.upd_cnt = s.upd_cnt;
    std::memcpy(st.lsfoldbfi0, s.lsfoldbfi0, sizeof(s.lsfoldbfi0));
    std::memcpy(st.lsfoldbfi1, s.lsfoldbfi1, sizeof(s.lsfoldbfi1));
    st.last_L_frame = s.last_L_frame;
    st.last_L_frame_ori = s.last_L_frame_ori;
    st.mem_preemp_preQ = s.mem_preemp_preQ;
    st.last_nq_preQ = s.last_nq_preQ;
    st.use_acelp_preq = s.use_acelp_preq;
    st.last_ppp_mode_dec = s.last_ppp_mode_dec;
    st.ppp_mode_dec = s.ppp_mode_dec;
    st.last_nelp_mode_dec = s.last_nelp_mode_dec;
    st.nelp_mode_dec = s.nelp_mode_dec;
    st.prev_gain_pit_dec = s.prev_gain_pit_dec;
    st.prev_tilt_code_dec = s.prev_tilt_code_dec;
    std::memcpy(st.tilt_code_dec, s.tilt_code_dec, sizeof(s.tilt_code_dec));
    st.clas_dec = s.clas_dec;
    st.last_con_tcx = s.last_con_tcx;
    st.rate_switching_reset = s.rate_switching_reset;
    st.relax_prev_lsf_interp = s.relax_prev_lsf_interp;
    std::memcpy(st.lsf_old, s.lsf_old, sizeof(s.lsf_old));
    std::memcpy(st.lsp_old, s.lsp_old, sizeof(s.lsp_old));
    std::memcpy(st.mem_MA, s.mem_MA, sizeof(s.mem_MA));
    std::memcpy(st.mem_AR, s.mem_AR, sizeof(s.mem_AR));
    std::memcpy(st.lsf_adaptive_mean, s.lsf_adaptive_mean, sizeof(s.lsf_adaptive_mean));
    st.core = s.core;
    st.last_core = s.last_core;
    st.prev_last_core = s.prev_last_core;
    st.codec_mode = s.codec_mode;
    st.core_brate = s.core_brate;
    st.total_brate = s.total_brate;
    st.L_frame = s.L_frame;
    st.sr_core = s.sr_core;
    st.fscale = s.fscale;
    st.fscale_old = s.fscale_old;
    st.bwidth = s.bwidth;
    st.bfi = s.bfi;
    st.prev_bfi = s.prev_bfi;
    st.old_bfi_cnt = s.old_bfi_cnt;
    st.nbLostCmpt = s.nbLostCmpt;
    st.BER_detect = s.BER_detect;
    st.ini_frame = s.ini_frame;
    st.next_bit_pos = s.next_bit_pos;
    st.reset_mem_AR = s.reset_mem_AR;
}

float lsfL2(const float a[16], const float b[16]) {
    float sum = 0.0f;
    for (int i = 0; i < 16; ++i) {
        float d = a[i] - b[i];
        sum += d * d;
    }
    return std::sqrt(sum);
}

inline bool isAcelpMode(uint8_t m) {
    return (m >= 0x50 && m < 0xA0);
}
inline bool isGenMode(uint8_t m) {
    return (m >= 0x50 && m <= 0x53) || (m >= 0x98 && m <= 0x9B);
}
inline bool isGenPure(uint8_t m) {
    return (m >= 0x50 && m <= 0x53);
}
inline bool isVoiMode(uint8_t m) {
    return (m >= 0x58 && m <= 0x5B);
}
inline int lsfFamily(uint8_t m) {
    if (isGenMode(m)) return 0;
    if (isVoiMode(m)) return 1;
    if (m >= 0x60 && m <= 0x63) return 2;
    if (m >= 0x70 && m <= 0x77) return 3;
    return 4;
}

inline int extractBits(const uint8_t* frame33, int pos, int nbits) {
    int v = 0;
    for (int i = 0; i < nbits; ++i) {
        const int b = pos + i;
        v = (v << 1) | ((frame33[b >> 3] >> (7 - (b & 7))) & 1);
    }
    return v;
}

inline int extractBit(const uint8_t* frame33, int pos) {
    return (frame33[pos >> 3] >> (7 - (pos & 7))) & 1;
}

inline float relPitch(float prev, int idx, int d, float pmin) {
    float t = std::floor(prev + 0.5f);
    float lo = std::max(t - float(d), pmin);
    if (lo + float(2 * d - 1) > 231.0f) lo = 231.0f - float(2 * d - 1);
    return lo + float(idx) * 0.25f;
}

bool framePitchContour(const uint8_t* f33, int j2PlainOverride, float out[4]) {
    const uint8_t m = f33[0];
    if (isGenMode(m)) {
        const int p = (j2PlainOverride >= 0) ? j2PlainOverride : int(f33[7]);
        const float s0 = 20.0f + float((extractBits(f33, 54, 2) << 8) | p) * 0.25f;
        const float s1 = relPitch(s0, extractBits(f33, 99, 6), 8, 20.0f);
        const int i2 = extractBits(f33, 140, 9);
        const float s2 = (s0 < 44.0f ? 20.0f : 34.0f) + float(i2) * 0.25f;
        const float s3 = relPitch(s2, extractBits(f33, 184, 6), 8, 20.0f);
        out[0] = s0; out[1] = s1; out[2] = s2; out[3] = s3;
        return true;
    }
    if (isVoiMode(m)) {
        const int p = (j2PlainOverride >= 0) ? j2PlainOverride : int(f33[7]);
        const float s0 = 17.0f + float((extractBits(f33, 52, 4) << 6) | (p >> 2)) * 0.25f;
        const float s1 = relPitch(s0, extractBits(f33, 97, 5), 4, 17.0f);
        const float s2 = relPitch(s1, extractBits(f33, 145, 5), 4, 17.0f);
        const float s3 = relPitch(s2, extractBits(f33, 185, 5), 4, 17.0f);
        out[0] = s0; out[1] = s1; out[2] = s2; out[3] = s3;
        return true;
    }
    return false;
}

inline float pitLogp(int keyIdx, float d) {
    constexpr int SPAN = 96;
    const int q = int(std::llround(double(d) * 4.0));
    if (std::abs(q) < SPAN) {
        return drm::acelp_tbl::kPitLogp[keyIdx * (2 * SPAN + 1) + (q + SPAN)];
    }
    return drm::acelp_tbl::kPitTail[keyIdx];
}

inline float gainLogp(const float tbl[120], int keyIdx, float d, float lo, float hi) {
    int bin = int(std::floor((d - lo) / (hi - lo) * 60.0f));
    if (bin < 0) bin = 0;
    if (bin > 59) bin = 59;
    return tbl[keyIdx * 60 + bin];
}

inline void putGain13(uint8_t frame[33], const uint8_t cipher[33], int k13) {
    const struct { int j; uint8_t m; int sh; } spec[3] = {
        {5, 0x03u, 11}, {7, 0x3Fu, 5}, {9, 0x1Fu, 0}
    };
    for (int i = 0; i < 3; ++i) {
        const int pos = 1 + 3 * spec[i].j;
        const uint8_t kj = uint8_t((k13 >> spec[i].sh) & spec[i].m);
        frame[pos] = uint8_t((frame[pos] & uint8_t(~spec[i].m)) | ((cipher[pos] ^ kj) & spec[i].m));
    }
}

template <int D>
float evalGmmLogProb(const float* x, const float* means, const float* linvs, const float* lcons) {
    float lp[16];
    float mx = -1e30f;
    for (int k = 0; k < 16; ++k) {
        const float* mk = means + k * D;
        const float* lk = linvs + k * D * D;
        float dx[D];
        for (int i = 0; i < D; ++i) dx[i] = x[i] - mk[i];
        float maha = 0.0f;
        for (int j = 0; j < D; ++j) {
            const float* row = lk + j * D;
            float s = 0.0f;
            for (int i = 0; i <= j; ++i) s += row[i] * dx[i];
            maha += s * s;
        }
        lp[k] = lcons[k] - 0.5f * maha;
        if (lp[k] > mx) mx = lp[k];
    }
    float se = 0.0f;
    for (int k = 0; k < 16; ++k) se += std::exp(lp[k] - mx);
    return mx + std::log(se);
}

inline float lapScore(float diff, float sc) {
    const float p = 0.85f * std::exp(-std::fabs(diff) / sc) / (2.0f * sc)
                  + 0.15f * std::exp(-std::fabs(diff) / 1500.0f) / 3000.0f;
    return std::log(p) + 8.764053f;
}

int bestAcelpNb(const uint8_t fr[60][33], int nFrames, int s, int prefDelta, int fallbackDelta) {
    const int adj = s + prefDelta;
    if (adj >= 0 && adj < nFrames && isAcelpMode(fr[adj][0])) return adj;
    const int fb = s + fallbackDelta;
    if (fb >= 0 && fb < nFrames && isAcelpMode(fr[fb][0])) return fb;
    int bestU = -1;
    int bestDist = 1000;
    for (int u = 0; u < nFrames; ++u) {
        if ((u & 3) < 2 && isAcelpMode(fr[u][0])) {
            int d = std::abs(u - s);
            if (d < bestDist) { bestDist = d; bestU = u; }
        }
    }
    if (bestU >= 0) return bestU;
    if (adj >= 0 && adj < nFrames) return adj;
    if (fb >= 0 && fb < nFrames) return fb;
    return s;
}

} // namespace

struct DprkAcelpRtSolver::Impl {
    static constexpr int kWorkers = 8;
    Decoder_State stPool[kWorkers]{};
    LsfSnap cleanSnap{};
    float dummyPcm[L_FRAME48k]{};
    bool dec03Ready = false;
    std::vector<float> sweepPool[kWorkers];
    std::vector<float> tabPool[15];
    std::vector<uint8_t> flagPool[15];
    std::vector<float> scoreGrid;
    std::vector<float> workerScoreGrid[kWorkers];
    bool rerankEnabled = true;
    float acceptConfThr = 0.90f;
    int partialMode = 3;

    void ensureDec03Buffers() {
        if (dec03Ready) return;
        for (int w = 0; w < kWorkers; ++w) {
            sweepPool[w].assign(65536 * 18, 0.0f);
            workerScoreGrid[w].assign(65536, 0.0f);
        }
        for (int i = 0; i < 15; ++i) {
            tabPool[i].assign(65536, 0.0f);
            flagPool[i].assign(65536, 0);
        }
        scoreGrid.assign(65536, 0.0f);
        if (const char* e = std::getenv("SDRPP_DRM_ACELP_RERANK")) {
            rerankEnabled = (std::atoi(e) != 0);
        }
        if (const char* e = std::getenv("SDRPP_DRM_ACELP_CONF")) {
            char* ep = nullptr;
            double v = std::strtod(e, &ep);
            if (ep != e) acceptConfThr = float(std::clamp(v, 0.0, 0.9999));
        }
        if (const char* e = std::getenv("SDRPP_DRM_ACELP_PARTIAL_MODE")) {
            partialMode = std::clamp(std::atoi(e), 0, 3);
        }
        dec03Ready = true;
    }

    Impl() {
        for (int w = 0; w < kWorkers; ++w) {
            std::memset(&stPool[w], 0, sizeof(Decoder_State));
            stPool[w].output_Fs = 48000;
            stPool[w].codec_mode = MODE1;
            stPool[w].bitstreamformat = MIME;
            stPool[w].total_brate = ACELP_13k20;
            init_decoder(&stPool[w]);
            stPool[w].ini_frame = 0;
        }
        saveSnap(stPool[0], cleanSnap);
    }

    ~Impl() {
        for (int w = 0; w < kWorkers; ++w) {
            destroy_decoder(&stPool[w]);
        }
    }

    void resetCaptureVars(int earlyStage) {
        sdrpp_evs_early_stage = earlyStage;
        sdrpp_evs_partial_mode = 0;
        sdrpp_evs_captured_valid = 0;
        sdrpp_evs_captured_ber = 0;
        sdrpp_evs_captured_ct = 0;
        sdrpp_evs_captured_es = 0.0f;
        sdrpp_evs_captured_sf0_pit = 0.0f;
    }

    void decodeRefAndSnap(const uint8_t word33[33], AcelpAnchor& anchor, LsfSnap& snap, int partialMode = 0) {
        Decoder_State& st = stPool[0];
        restoreSnap(st, cleanSnap);
        uint8_t buf[33];
        std::memcpy(buf, word33, 33);
        resetCaptureVars(0);
        sdrpp_evs_partial_mode = partialMode;
        read_indices_from_djb(&st, buf, 264, 0, 0);
        evs_dec(&st, dummyPcm, st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
        sdrpp_evs_partial_mode = 0;
        if (st.ini_frame < MAX_FRAME_COUNTER) st.ini_frame++;
        anchor.valid = (sdrpp_evs_captured_valid != 0);
        anchor.ber = (sdrpp_evs_captured_ber != 0 || st.BER_detect || st.bfi);
        std::memcpy(anchor.lsf, sdrpp_evs_captured_lsf, sizeof(anchor.lsf));
        anchor.sf0Pit = sdrpp_evs_captured_sf0_pit;
        anchor.esPred = sdrpp_evs_captured_es;
        saveSnap(st, snap);
    }

    bool solveRole0Blind(const uint8_t rawR0[15][33], int nCycles, uint8_t outMask11[11]) {
        std::memset(outMask11, 0, 11);
        std::vector<int> lsfSlots;
        std::vector<int> acSlots;
        for (int s = 0; s < nCycles; ++s) {
            if (isAcelpOrGscHdr(rawR0[s][0])) {
                lsfSlots.push_back(s);
                if (isAcelpHdr(rawR0[s][0])) acSlots.push_back(s);
            }
        }
        if (lsfSlots.size() < 2 || acSlots.size() < 2) return false;

        struct CandScore {
            float score;
            uint32_t code;
        };
        auto evalBatchSelf = [&](const std::vector<uint32_t>& codes, const std::vector<int>& slots, int stage, std::vector<CandScore>& out) {
            const size_t n = codes.size();
            const size_t nPairs = slots.size() - 1;
            out.resize(n);
            std::thread threads[kWorkers];
            for (int tid = 0; tid < kWorkers; ++tid) {
                threads[tid] = std::thread([&, tid]() {
                    Decoder_State& st = stPool[tid];
                    float localPcm[L_FRAME48k];
                    uint8_t m11[11]{};
                    uint8_t word[33]{};
                    std::vector<std::array<float, 16>> lsfs(slots.size());
                    std::vector<float> pits(slots.size(), 0.0f);
                    std::vector<float> ess(slots.size(), 0.0f);
                    const size_t begin = (n * size_t(tid)) / kWorkers;
                    const size_t end = (n * size_t(tid + 1)) / kWorkers;
                    for (size_t idx = begin; idx < end; ++idx) {
                        uint32_t c = codes[idx];
                        m11[0] = uint8_t((c >> 16) & 0xFF);
                        m11[1] = uint8_t((c >> 8) & 0xFF);
                        m11[2] = uint8_t(c & 0xFF);

                        int berCnt = 0;
                        int nonMonoCnt = 0;
                        for (size_t i = 0; i < slots.size(); ++i) {
                            const int s = slots[i];
                            restoreSnap(st, cleanSnap);
                            applyMask(rawR0[s], m11, word);
                            resetCaptureVars(stage);
                            read_indices_from_djb(&st, word, 264, 0, 0);
                            evs_dec(&st, localPcm, st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
                            sdrpp_evs_early_stage = 0;

                            if (!sdrpp_evs_captured_valid || sdrpp_evs_captured_ber || st.BER_detect || st.bfi) {
                                ++berCnt;
                            }
                            bool mono = true;
                            for (int k = 1; k < 16; ++k) {
                                if (!(sdrpp_evs_captured_lsf[k] > sdrpp_evs_captured_lsf[k - 1])) { mono = false; break; }
                            }
                            if (!mono) ++nonMonoCnt;
                            std::memcpy(lsfs[i].data(), sdrpp_evs_captured_lsf, 16 * sizeof(float));
                            pits[i] = sdrpp_evs_captured_sf0_pit;
                            ess[i] = sdrpp_evs_captured_es;
                        }

                        double lsfSum = 0.0, pitSum = 0.0, esSum = 0.0;
                        for (size_t i = 1; i < slots.size(); ++i) {
                            lsfSum += double(lsfL2(lsfs[i - 1].data(), lsfs[i].data()));
                            if (stage == 2) {
                                pitSum += std::fabs(double(pits[i] - pits[i - 1]));
                                esSum += std::fabs(double(ess[i] - ess[i - 1]));
                            }
                        }
                        double sc = -1000.0 * double(berCnt) - 200.0 * double(nonMonoCnt) - (lsfSum / double(nPairs));
                        if (stage == 2) {
                            sc -= 15.0 * (pitSum / double(nPairs)) + 5.0 * (esSum / double(nPairs));
                        }
                        out[idx] = {float(sc), c};
                    }
                });
            }
            for (int tid = 0; tid < kWorkers; ++tid) threads[tid].join();
        };

        std::vector<uint32_t> c1(256);
        for (int p0 = 0; p0 < 256; ++p0) c1[p0] = uint32_t(p0) << 16;
        std::vector<CandScore> s1;
        evalBatchSelf(c1, lsfSlots, 1, s1);
        std::sort(s1.begin(), s1.end(), [](const CandScore& a, const CandScore& b) { return a.score > b.score; });

        constexpr int B0 = 20;
        std::vector<uint32_t> c2;
        c2.reserve(B0 * 256);
        for (int i = 0; i < B0; ++i) {
            uint32_t base = s1[i].code & 0xFF0000U;
            for (int p3 = 0; p3 < 256; ++p3) c2.push_back(base | (uint32_t(p3) << 8));
        }
        std::vector<CandScore> s2;
        evalBatchSelf(c2, lsfSlots, 1, s2);
        std::sort(s2.begin(), s2.end(), [](const CandScore& a, const CandScore& b) { return a.score > b.score; });

        constexpr int B1 = 6;
        std::vector<uint32_t> c3;
        c3.reserve(B1 * 256);
        for (int i = 0; i < B1; ++i) {
            uint32_t base = s2[i].code & 0xFFFF00U;
            for (int p6 = 0; p6 < 256; ++p6) c3.push_back(base | uint32_t(p6));
        }
        std::vector<CandScore> s3;
        evalBatchSelf(c3, acSlots, 2, s3);
        auto bestIt = std::max_element(s3.begin(), s3.end(), [](const CandScore& a, const CandScore& b) { return a.score < b.score; });
        if (bestIt == s3.end() || bestIt->score <= -1000.0f) return false;

        outMask11[0] = uint8_t((bestIt->code >> 16) & 0xFF);
        outMask11[1] = uint8_t((bestIt->code >> 8) & 0xFF);
        outMask11[2] = uint8_t(bestIt->code & 0xFF);
        return true;
    }

    void solveOneRole(
        const uint8_t rawTgt[15][33],
        int nCycles,
        const AcelpAnchor prevAnchors[15],
        const LsfSnap prevSnaps[15],
        const AcelpAnchor nextR0[15],
        const bool hasNext[15],
        float wPrev,
        float wNext,
        uint8_t outMask11[11]
    ) {
        std::vector<int> lsfSlots;
        std::vector<int> acSlots;
        for (int s = 0; s < nCycles; ++s) {
            if (!prevAnchors[s].valid || prevAnchors[s].ber) continue;
            if (isAcelpOrGscHdr(rawTgt[s][0])) {
                lsfSlots.push_back(s);
                if (isAcelpHdr(rawTgt[s][0])) {
                    acSlots.push_back(s);
                }
            }
        }
        if (acSlots.empty()) {
            std::memset(outMask11, 0, 11);
            return;
        }

        // Stage 1: p0 in 0..255 (earlyStage = 1)
        struct CandScore {
            float score;
            uint32_t code;
        };
        std::vector<CandScore> s1(256);
        auto evalBatchS1S2 = [&](const std::vector<uint32_t>& codes, const std::vector<int>& slots, int stage, std::vector<CandScore>& out) {
            const size_t n = codes.size();
            out.resize(n);
            std::thread threads[kWorkers];
            for (int tid = 0; tid < kWorkers; ++tid) {
                threads[tid] = std::thread([&, tid]() {
                    Decoder_State& st = stPool[tid];
                    float localPcm[L_FRAME48k];
                    uint8_t m11[11]{};
                    uint8_t word[33]{};
                    const size_t begin = (n * size_t(tid)) / kWorkers;
                    const size_t end = (n * size_t(tid + 1)) / kWorkers;
                    for (size_t idx = begin; idx < end; ++idx) {
                        uint32_t c = codes[idx];
                        m11[0] = uint8_t((c >> 16) & 0xFF);
                        m11[1] = uint8_t((c >> 8) & 0xFF);
                        m11[2] = uint8_t(c & 0xFF);

                        double lsfSum = 0.0;
                        double pitSum = 0.0;
                        double esSum = 0.0;
                        int berCnt = 0;

                        for (int s : slots) {
                            restoreSnap(st, prevSnaps[s]);
                            applyMask(rawTgt[s], m11, word);
                            resetCaptureVars(stage);
                            read_indices_from_djb(&st, word, 264, 0, 0);
                            evs_dec(&st, localPcm, st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
                            sdrpp_evs_early_stage = 0;

                            if (!sdrpp_evs_captured_valid || sdrpp_evs_captured_ber || st.BER_detect || st.bfi) {
                                ++berCnt;
                            }
                            float dPrev = lsfL2(sdrpp_evs_captured_lsf, prevAnchors[s].lsf);
                            float d = dPrev;
                            if (hasNext[s] && nextR0[s].valid && !nextR0[s].ber) {
                                float dNext = lsfL2(sdrpp_evs_captured_lsf, nextR0[s].lsf);
                                d = wPrev * dPrev + wNext * dNext;
                            }
                            lsfSum += double(d);

                            if (stage == 2) {
                                float pPrev = prevAnchors[s].sf0Pit;
                                float dp = std::fabs(sdrpp_evs_captured_sf0_pit - pPrev) / (pPrev + 8.0f);
                                if (hasNext[s] && nextR0[s].valid && !nextR0[s].ber) {
                                    float dn = std::fabs(sdrpp_evs_captured_sf0_pit - nextR0[s].sf0Pit) / (nextR0[s].sf0Pit + 8.0f);
                                    dp = wPrev * dp + wNext * dn;
                                }
                                pitSum += double(dp);
                                esSum += double(std::fabs(sdrpp_evs_captured_es - prevAnchors[s].esPred)) / 10.0;
                            }
                        }

                        const double invN = 1.0 / double(slots.size());
                        const double berPen = 10.0 * double(berCnt) * invN;
                        double sc = -(lsfSum * invN) / 400.0 - berPen;
                        if (stage == 2) {
                            sc -= 1.5 * (pitSum * invN) + 0.4 * (esSum * invN);
                        }
                        out[idx] = {float(sc), c};
                    }
                });
            }
            for (int tid = 0; tid < kWorkers; ++tid) threads[tid].join();
        };

        std::vector<uint32_t> c1(256);
        for (int p0 = 0; p0 < 256; ++p0) c1[p0] = uint32_t(p0) << 16;
        evalBatchS1S2(c1, lsfSlots, 1, s1);
        std::sort(s1.begin(), s1.end(), [](const CandScore& a, const CandScore& b) { return a.score > b.score; });

        // Stage 2: top B0=20 p0 x 256 p3
        constexpr int B0 = 20;
        std::vector<uint32_t> c2;
        c2.reserve(B0 * 256);
        for (int i = 0; i < B0; ++i) {
            uint32_t base = s1[i].code & 0xFF0000U;
            for (int p3 = 0; p3 < 256; ++p3) {
                c2.push_back(base | (uint32_t(p3) << 8));
            }
        }
        std::vector<CandScore> s2;
        evalBatchS1S2(c2, lsfSlots, 1, s2);
        std::sort(s2.begin(), s2.end(), [](const CandScore& a, const CandScore& b) { return a.score > b.score; });

        // Stage 3: top B1=6 (p0, p3) x 256 p6 (earlyStage = 2)
        constexpr int B1 = 6;
        std::vector<uint32_t> c3;
        c3.reserve(B1 * 256);
        for (int i = 0; i < B1; ++i) {
            uint32_t base = s2[i].code & 0xFFFF00U;
            for (int p6 = 0; p6 < 256; ++p6) {
                c3.push_back(base | uint32_t(p6));
            }
        }
        std::vector<CandScore> s3;
        evalBatchS1S2(c3, acSlots, 2, s3);
        auto bestIt = std::max_element(s3.begin(), s3.end(), [](const CandScore& a, const CandScore& b) { return a.score < b.score; });

        std::memset(outMask11, 0, 11);
        if (bestIt != s3.end()) {
            outMask11[0] = uint8_t((bestIt->code >> 16) & 0xFF);
            outMask11[1] = uint8_t((bestIt->code >> 8) & 0xFF);
            outMask11[2] = uint8_t(bestIt->code & 0xFF);
        }
    }

    bool checkGscSafe(const uint8_t word33[33], int pMode = 3) {
        Decoder_State& st = stPool[0];
        restoreSnap(st, cleanSnap);
        uint8_t buf[33];
        std::memcpy(buf, word33, 33);
        resetCaptureVars(0);
        sdrpp_evs_partial_mode = pMode;
        read_indices_from_djb(&st, buf, 264, 0, 0);
        evs_dec(&st, dummyPcm, st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
        sdrpp_evs_partial_mode = 0;
        if (st.BER_detect || st.bfi || sdrpp_evs_captured_ber) return false;
        float pk = 0.0f;
        for (int i = 0; i < L_FRAME48k; ++i) {
            float av = std::fabs(dummyPcm[i]);
            if (av > pk) pk = av;
        }
        return pk < 12000.0f;
    }

    void runSeqGroupFeed(
        Decoder_State& st,
        const uint8_t frames[60][33],
        const bool good[60],
        int nFrames,
        const bool captureSnap[60],
        LsfSnap* outSnaps,
        float realLsf[60][16],
        bool realValid[60]
    ) {
        restoreSnap(st, cleanSnap);
        float localPcm[L_FRAME48k];
        for (int s = 0; s < nFrames; ++s) {
            realValid[s] = false;
            if (captureSnap && captureSnap[s] && outSnaps) {
                saveSnap(st, outSnaps[s]);
            }
            if (good[s]) {
                read_indices_from_djb(&st, const_cast<uint8_t*>(frames[s]), 264, 0, 0);
            } else {
                uint8_t dummy[33]{};
                read_indices_from_djb(&st, dummy, 0, 0, 0);
                st.bfi = 1;
                st.m_frame_type = ACTIVE_FRAME;
            }
            sdrpp_evs_early_stage = 0;
            sdrpp_evs_partial_mode = 0;
            sdrpp_evs_captured_valid = 0;
            sdrpp_evs_captured_ber = 0;
            sdrpp_evs_lsf_sweep_out = nullptr;
            evs_dec(&st, localPcm, (!good[s] || st.bfi) ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
            if (good[s] && sdrpp_evs_captured_valid) {
                realValid[s] = true;
                std::memcpy(realLsf[s], sdrpp_evs_captured_lsf, 16 * sizeof(float));
            }
        }
    }

    int solveGainRole(const uint8_t fr[60][33], const uint8_t cipher[60][33], int nFrames, int r, const bool knownGain[60]) {
        float gScore[8192]{};
        int gnCnt = 0;
        for (int s = r; s < nFrames; s += 4) {
            const uint8_t m = fr[s][0];
            if (!isGenPure(m) && !isVoiMode(m)) continue;
            ++gnCnt;
            const bool gen = isGenPure(m);
            const int i0 = extractBits(fr[s], gen ? 93 : 91, 6);
            const int i1Base = gen ? extractBits(fr[s], 136, 4) : extractBits(fr[s], 139, 6);
            const int bit184 = extractBit(fr[s], 184);
            const int bit232 = extractBit(fr[s], 232);
            const float es = gen ? Es_pred_qua_4b[extractBits(fr[s], 50, 4)]
                                 : Es_pred_qua_5b[extractBits(fr[s], 47, 5)];
            const float esTerm = es * 0.05f;
            const int c5 = cipher[s][1 + 15];
            const int c7 = cipher[s][1 + 21];
            const int c9 = cipher[s][1 + 27];

            const bool hasNext = (s + 1 < nFrames) && (isGenPure(fr[s + 1][0]) || isVoiMode(fr[s + 1][0]));
            float gpNext = 0.0f, gnNext = 0.0f;
            if (hasNext) {
                const bool ng = isGenPure(fr[s + 1][0]);
                const int ni0 = extractBits(fr[s + 1], ng ? 93 : 91, 6);
                const float nes = ng ? Es_pred_qua_4b[extractBits(fr[s + 1], 50, 4)]
                                     : Es_pred_qua_5b[extractBits(fr[s + 1], 47, 5)];
                gpNext = gain_qua_mless_6b[2 * ni0];
                gnNext = std::log10(std::max(gain_qua_mless_6b[2 * ni0 + 1], 1e-6f)) + nes * 0.05f;
            }
            const bool hasPrev = (s >= 1 && knownGain[s - 1]) && (isGenPure(fr[s - 1][0]) || isVoiMode(fr[s - 1][0]));
            float gpPrev = 0.0f, gnPrev = 0.0f;
            if (hasPrev) {
                const bool pg = isGenPure(fr[s - 1][0]);
                const int pi3 = extractBits(fr[s - 1], 227, 6);
                const float pes = pg ? Es_pred_qua_4b[extractBits(fr[s - 1], 50, 4)]
                                     : Es_pred_qua_5b[extractBits(fr[s - 1], 47, 5)];
                gpPrev = gain_qua_mless_6b[2 * pi3];
                gnPrev = std::log10(std::max(gain_qua_mless_6b[2 * pi3 + 1], 1e-6f)) + pes * 0.05f;
            }

            const float gp0 = gain_qua_mless_6b[2 * i0];
            const float gn0 = std::log10(std::max(gain_qua_mless_6b[2 * i0 + 1], 1e-6f)) + esTerm;

            for (int k = 0; k < 8192; ++k) {
                const int p5 = (c5 ^ (k >> 11)) & 3;
                const int p7 = (c7 ^ (k >> 5)) & 63;
                const int p9 = (c9 ^ k) & 31;
                const int i1 = gen ? ((p5 << 4) | i1Base) : i1Base;
                const int i2 = gen ? p7 : (((p7 & 31) << 1) | bit184);
                const int i3 = (p9 << 1) | bit232;

                const float gp1 = gain_qua_mless_6b[2 * i1];
                const float gp2 = gain_qua_mless_6b[2 * i2];
                const float gp3 = gain_qua_mless_6b[2 * i3];
                const float gn1 = std::log10(std::max(gain_qua_mless_6b[2 * i1 + 1], 1e-6f)) + esTerm;
                const float gn2 = std::log10(std::max(gain_qua_mless_6b[2 * i2 + 1], 1e-6f)) + esTerm;
                const float gn3 = std::log10(std::max(gain_qua_mless_6b[2 * i3 + 1], 1e-6f)) + esTerm;

                float sc = 0.0f;
                sc += gainLogp(drm::acelp_tbl::kGainDgpLogp, 0, gp1 - gp0, -1.3f, 1.3f);
                sc += gainLogp(drm::acelp_tbl::kGainDgpLogp, 0, gp2 - gp1, -1.3f, 1.3f);
                sc += gainLogp(drm::acelp_tbl::kGainDgpLogp, 0, gp3 - gp2, -1.3f, 1.3f);
                sc += gainLogp(drm::acelp_tbl::kGainDgnLogp, 0, gn1 - gn0, -2.0f, 2.0f);
                sc += gainLogp(drm::acelp_tbl::kGainDgnLogp, 0, gn2 - gn1, -2.0f, 2.0f);
                sc += gainLogp(drm::acelp_tbl::kGainDgnLogp, 0, gn3 - gn2, -2.0f, 2.0f);
                if (hasNext) {
                    sc += gainLogp(drm::acelp_tbl::kGainDgpLogp, 1, gpNext - gp3, -1.3f, 1.3f);
                    sc += gainLogp(drm::acelp_tbl::kGainDgnLogp, 1, gnNext - gn3, -2.0f, 2.0f);
                }
                if (hasPrev) {
                    sc += gainLogp(drm::acelp_tbl::kGainDgpLogp, 1, gp0 - gpPrev, -1.3f, 1.3f);
                    sc += gainLogp(drm::acelp_tbl::kGainDgnLogp, 1, gn0 - gnPrev, -2.0f, 2.0f);
                }
                gScore[k] += sc;
            }
        }
        if (gnCnt == 0) return -1;
        return int(std::max_element(gScore, gScore + 8192) - gScore);
    }

    int solvePitchRole(
        const uint8_t fr[60][33],
        const uint8_t cipher[60][33],
        int nFrames,
        int r,
        const bool knownSf3[60],
        const float sf3Val[60],
        const bool knownSf0[60],
        const float sf0Val[60]
    ) {
        float score[256]{};
        int n = 0;
        for (int s = r; s < nFrames; s += 4) {
            const uint8_t m = fr[s][0];
            if (!isGenMode(m) && !isVoiMode(m)) continue;
            ++n;
            const int mcls = isGenMode(m) ? 0 : 1;
            const bool hasLeft = (s >= 1 && knownSf3[s - 1]);
            const int lcls = (s >= 1 && isGenMode(fr[s - 1][0])) ? 0 : 1;
            int rightU = -1;
            int rightLag = 1;
            for (int lag = 1; lag <= 2; ++lag) {
                int u = s + lag;
                if (u < nFrames && knownSf0[u]) {
                    rightU = u;
                    rightLag = lag;
                    break;
                }
            }
            const int rcls = (rightU >= 0 && isGenMode(fr[rightU][0])) ? 0 : 1;
            for (int k = 0; k < 256; ++k) {
                const int p = int(cipher[s][7]) ^ k;
                float c[4]{};
                framePitchContour(fr[s], p, c);
                if (hasLeft) {
                    score[k] += pitLogp(lcls * 2 + mcls, c[0] - sf3Val[s - 1]);
                }
                if (rightU >= 0) {
                    score[k] += pitLogp(mcls * 2 + rcls, (sf0Val[rightU] - c[3]) / float(rightLag));
                }
                if (isGenMode(m)) {
                    score[k] += pitLogp(4, c[2] - c[1]);
                }
            }
        }
        if (n == 0) return -1;
        return int(std::max_element(score, score + 256) - score);
    }

    void solveLsfRole(
        int r,
        uint8_t fr[60][33],
        const uint8_t cipher[60][33],
        int nFrames,
        const bool goodBase[60],
        bool roleAccepted[4],
        float roleConf[4],
        uint8_t outMask[11],
        const AcelpHqCrossHint* hqHint,
        bool& outRescued,
        bool& outRejected
    ) {
        roleAccepted[r] = false;
        roleConf[r] = 0.0f;
        outRescued = false;
        outRejected = false;

        uint8_t rf[60][33];
        std::memcpy(rf, fr, sizeof(rf));
        for (int s = r; s < nFrames; s += 4) {
            const int nb = (r == 2) ? bestAcelpNb(fr, nFrames, s, -1, -1)
                                    : bestAcelpNb(fr, nFrames, s, +1, -3);
            for (int j = 0; j < 11; ++j) {
                if (r == 3 && j == 10) continue; // Role 3 j10 is clear on air
                rf[s][1 + 3 * j] = fr[nb][1 + 3 * j];
            }
        }

        bool g2[60]{};
        bool exact[60]{};
        bool captureSnap[60]{};
        std::vector<int> slots;
        slots.reserve(15);
        for (int s = 0; s < nFrames; ++s) {
            g2[s] = goodBase[s];
            if ((s & 3) < 2 && (s & 3) != r) exact[s] = true;
            if ((s & 3) == r) {
                g2[s] = true;
                if (isAcelpMode(rf[s][0])) {
                    captureSnap[s] = true;
                    slots.push_back(s);
                }
            }
        }
        if (slots.empty()) return;

        const int nSl = int(slots.size());
        uint8_t c0[15]{}, c1[15]{};
        for (int i = 0; i < nSl; ++i) {
            c0[i] = cipher[slots[i]][1];
            c1[i] = cipher[slots[i]][4];
        }

        LsfSnap slotSnaps[60];
        float realLsf[60][16]{};
        bool realValid[60]{};
        int bestKey = 0;

        for (int rnd = 0; rnd < 2; ++rnd) {
            runSeqGroupFeed(stPool[0], rf, g2, nFrames, captureSnap, slotSnaps, realLsf, realValid);

            std::atomic<int> nextSlot{0};
            std::thread workers[kWorkers];
            for (int wid = 0; wid < kWorkers; ++wid) {
                workers[wid] = std::thread([&, wid]() {
                    Decoder_State& st = stPool[wid];
                    float localPcm[L_FRAME48k];
                    float* swBuf = sweepPool[wid].data();
                    std::fill(workerScoreGrid[wid].begin(), workerScoreGrid[wid].end(), 0.0f);

                    while (true) {
                        const int i = nextSlot.fetch_add(1);
                        if (i >= nSl) break;
                        const int s = slots[i];

                        restoreSnap(st, slotSnaps[s]);
                        read_indices_from_djb(&st, rf[s], 264, 0, 0);
                        sdrpp_evs_early_stage = 1;
                        sdrpp_evs_partial_mode = 0;
                        sdrpp_evs_captured_valid = 0;
                        sdrpp_evs_captured_ber = 0;
                        sdrpp_evs_lsf_captured_inv = 0;
                        sdrpp_evs_lsf_sweep_out = swBuf;
                        evs_dec(&st, localPcm, st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
                        sdrpp_evs_lsf_sweep_out = nullptr;
                        sdrpp_evs_early_stage = 0;

                        int aLag[2]{};
                        float aLsf[2][16]{};
                        int nAnch = 0;
                        for (int sign : {-1, 1}) {
                            for (int lag = 1; lag <= 3; ++lag) {
                                int u = s + sign * lag;
                                if (u >= 0 && u < nFrames && exact[u]) {
                                    if (isAcelpMode(rf[u][0]) && realValid[u]) {
                                        aLag[nAnch] = lag;
                                        std::memcpy(aLsf[nAnch], realLsf[u], 16 * sizeof(float));
                                        ++nAnch;
                                    }
                                    break;
                                }
                            }
                        }

                        int invCnt = 0;
                        for (int v = 0; v < 65536; ++v) {
                            if (swBuf[18 * v + 17] > 0.0f) ++invCnt;
                        }
                        const float q = std::clamp(float(invCnt) / 65536.0f, 1e-3f, 0.999f);
                        const float pInv = drm::acelp_tbl::kEmpInvTrue;
                        const float invYes = std::log(pInv / q);
                        const float invNo = std::log((1.0f - pInv) / (1.0f - q));
                        const int fam = lsfFamily(rf[s][0]);

                        float* tab = tabPool[i].data();
                        uint8_t* flg = flagPool[i].data();
                        for (int v = 0; v < 65536; ++v) {
                            const float* rv = swBuf + 18 * v;
                            const bool berFlag = (rv[16] > 0.0f);
                            const bool invFlag = (rv[17] > 0.0f);
                            flg[v] = uint8_t((berFlag ? 1 : 0) | (invFlag ? 2 : 0));
                            float val = berFlag ? -6.907755f : 0.0f;
                            val += invFlag ? invYes : invNo;
                            if (fam < 4) {
                                val += drm::acelp_tbl::kLsfPrior[fam * 512 + (v >> 8)]
                                     + drm::acelp_tbl::kLsfPrior[fam * 512 + 256 + (v & 255)];
                            }
                            for (int a = 0; a < nAnch; ++a) {
                                const float* sc = &drm::acelp_tbl::kLsfScales[(aLag[a] - 1) * 16];
                                for (int d = 0; d < 16; ++d) {
                                    val += lapScore(rv[d] - aLsf[a][d], sc[d]);
                                }
                            }
                            tab[v] = val;
                        }

                        const int a = c0[i], b = c1[i];
                        float* wg = workerScoreGrid[wid].data();
                        for (int k0 = 0; k0 < 256; ++k0) {
                            const float* tRow = tab + ((a ^ k0) << 8);
                            float* sRow = wg + (k0 << 8);
                            for (int k1 = 0; k1 < 256; ++k1) {
                                sRow[k1] += tRow[b ^ k1];
                            }
                        }
                    }
                });
            }
            for (int wid = 0; wid < kWorkers; ++wid) workers[wid].join();

            std::fill(scoreGrid.begin(), scoreGrid.end(), 0.0f);
            for (int wid = 0; wid < kWorkers; ++wid) {
                const float* wg = workerScoreGrid[wid].data();
                for (int k = 0; k < 65536; ++k) scoreGrid[k] += wg[k];
            }
            bestKey = int(std::max_element(scoreGrid.begin(), scoreGrid.end()) - scoreGrid.begin());
            if (rnd == 0) {
                for (int i = 0; i < nSl; ++i) {
                    rf[slots[i]][1] = uint8_t(c0[i] ^ (bestKey >> 8));
                    rf[slots[i]][4] = uint8_t(c1[i] ^ (bestKey & 255));
                }
            }
        }

        const float smax = scoreGrid[bestKey];
        float workerNullMax[kWorkers];
        std::fill(workerNullMax, workerNullMax + kWorkers, -1e30f);
        {
            std::thread workers[kWorkers];
            for (int wid = 0; wid < kWorkers; ++wid) {
                workers[wid] = std::thread([&, wid]() {
                    const int repStart = (100 * wid) / kWorkers;
                    const int repEnd = (100 * (wid + 1)) / kWorkers;
                    float* sNull = workerScoreGrid[wid].data();
                    float mx = -1e30f;
                    for (int rep = repStart; rep < repEnd; ++rep) {
                        uint64_t rng = uint64_t(rep + 1) * 0x9E3779B97F4A7C15ULL ^ uint64_t(r + 1);
                        auto nextB = [&]() {
                            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                            return uint8_t(rng & 255);
                        };
                        std::fill(sNull, sNull + 65536, 0.0f);
                        for (int i = 0; i < nSl; ++i) {
                            const float* tPtr = tabPool[i].data();
                            const int a = c0[i] ^ nextB(), b = c1[i] ^ nextB();
                            for (int k0 = 0; k0 < 256; ++k0) {
                                const float* tRow = tPtr + ((a ^ k0) << 8);
                                float* sRow = sNull + (k0 << 8);
                                for (int k1 = 0; k1 < 256; ++k1) sRow[k1] += tRow[b ^ k1];
                            }
                        }
                        mx = std::max(mx, *std::max_element(sNull, sNull + 65536));
                    }
                    workerNullMax[wid] = mx;
                });
            }
            for (int wid = 0; wid < kWorkers; ++wid) workers[wid].join();
        }
        const float nullMax = *std::max_element(workerNullMax, workerNullMax + kWorkers);

        auto halfBest = [&](int startIdx) {
            if (startIdx >= nSl) return -1;
            float* sh = workerScoreGrid[0].data();
            std::fill(sh, sh + 65536, 0.0f);
            for (int i = startIdx; i < nSl; i += 2) {
                const float* tPtr = tabPool[i].data();
                const int a = c0[i], b = c1[i];
                for (int k0 = 0; k0 < 256; ++k0) {
                    const float* tRow = tPtr + ((a ^ k0) << 8);
                    float* sRow = sh + (k0 << 8);
                    for (int k1 = 0; k1 < 256; ++k1) sRow[k1] += tRow[b ^ k1];
                }
            }
            return int(std::max_element(sh, sh + 65536) - sh);
        };
        const int evBest = halfBest(0);
        const int odBest = halfBest(1);

        constexpr int kMaxK = 64;
        const int K = (r == 3) ? 64 : 32;
        std::array<int, kMaxK> topKeys{};
        {
            std::vector<int> order(65536);
            std::iota(order.begin(), order.end(), 0);
            std::partial_sort(order.begin(), order.begin() + K, order.end(),
                              [&](int a, int b) { return scoreGrid[a] > scoreGrid[b]; });
            for (int ci = 0; ci < K; ++ci) topKeys[ci] = order[ci];
        }

        float candFeats[kMaxK][7]{};
        {
            std::atomic<int> nextCand{0};
            std::thread workers[kWorkers];
            for (int wid = 0; wid < kWorkers; ++wid) {
                workers[wid] = std::thread([&, wid]() {
                    Decoder_State& st = stPool[wid];
                    uint8_t trial[60][33];
                    float kLsf[60][16]{};
                    bool kValid[60]{};
                    while (true) {
                        const int ci = nextCand.fetch_add(1);
                        if (ci >= K) break;
                        const int key = topKeys[ci];
                        const int k0 = key >> 8, k1 = key & 255;
                        std::memcpy(trial, rf, sizeof(trial));
                        for (int i = 0; i < nSl; ++i) {
                            trial[slots[i]][1] = uint8_t(c0[i] ^ k0);
                            trial[slots[i]][4] = uint8_t(c1[i] ^ k1);
                        }
                        runSeqGroupFeed(st, trial, g2, nFrames, nullptr, nullptr, kLsf, kValid);

                        int frIdx[60];
                        int nFr = 0;
                        for (int f = 0; f < nFrames; ++f) {
                            if (g2[f] && kValid[f] && isAcelpMode(trial[f][0])) {
                                frIdx[nFr++] = f;
                            }
                        }
                        float chain = 0.0f;
                        for (int a = 0; a + 1 < nFr; ++a) {
                            int u = frIdx[a], w = frIdx[a + 1];
                            int lag = w - u;
                            if (lag <= 3) {
                                const float* sc = &drm::acelp_tbl::kLsfScales[(lag - 1) * 16];
                                for (int d = 0; d < 16; ++d) chain += lapScore(kLsf[w][d] - kLsf[u][d], sc[d]);
                            }
                        }
                        float priorSum = 0.0f;
                        int nber = 0, ninv = 0;
                        for (int i = 0; i < nSl; ++i) {
                            const int p0 = c0[i] ^ k0, p1 = c1[i] ^ k1;
                            const uint8_t flg = flagPool[i][(p0 << 8) | p1];
                            if (flg & 1) { ++nber; chain += -6.907755f; }
                            if (flg & 2) ++ninv;
                            const int fam = lsfFamily(rf[slots[i]][0]);
                            if (fam < 4) {
                                priorSum += drm::acelp_tbl::kLsfPrior[fam * 512 + p0]
                                          + drm::acelp_tbl::kLsfPrior[fam * 512 + 256 + p1];
                            }
                        }
                        float stScores[60]{};
                        float stSum = 0.0f, pairSum = 0.0f;
                        for (int a = 0; a < nFr; ++a) {
                            float vec[16];
                            for (int d = 0; d < 16; ++d) vec[d] = kLsf[frIdx[a]][d] * 0.001f;
                            stScores[a] = evalGmmLogProb<16>(vec, drm::acelp_tbl::kGmmStMean,
                                                             drm::acelp_tbl::kGmmStLinv, drm::acelp_tbl::kGmmStLcon);
                            stSum += stScores[a];
                        }
                        for (int a = 0; a + 1 < nFr; ++a) {
                            int u = frIdx[a], w = frIdx[a + 1];
                            int lag = w - u;
                            const float *pm = nullptr, *pl = nullptr, *pc = nullptr;
                            if (lag == 1) {
                                pm = drm::acelp_tbl::kGmmP1Mean; pl = drm::acelp_tbl::kGmmP1Linv; pc = drm::acelp_tbl::kGmmP1Lcon;
                            } else if (lag == 2 || lag == 3) {
                                pm = drm::acelp_tbl::kGmmP3Mean; pl = drm::acelp_tbl::kGmmP3Linv; pc = drm::acelp_tbl::kGmmP3Lcon;
                            } else if (lag == 4) {
                                pm = drm::acelp_tbl::kGmmP4Mean; pl = drm::acelp_tbl::kGmmP4Linv; pc = drm::acelp_tbl::kGmmP4Lcon;
                            }
                            if (pm) {
                                float vec[32];
                                for (int d = 0; d < 16; ++d) {
                                    vec[d] = kLsf[u][d] * 0.001f;
                                    vec[16 + d] = kLsf[w][d] * 0.001f;
                                }
                                pairSum += evalGmmLogProb<32>(vec, pm, pl, pc) - stScores[a];
                            }
                        }

                        candFeats[ci][0] = scoreGrid[key];
                        candFeats[ci][1] = chain;
                        candFeats[ci][2] = priorSum;
                        candFeats[ci][3] = stSum;
                        candFeats[ci][4] = pairSum;
                        candFeats[ci][5] = float(nber);
                        candFeats[ci][6] = float(ninv);
                    }
                });
            }
            for (int wid = 0; wid < kWorkers; ++wid) workers[wid].join();
        }

        int v1Pick = topKeys[0];
        float bestChain = -1e30f;
        for (int ci = 0; ci < K; ++ci) {
            if (candFeats[ci][1] > bestChain) {
                bestChain = candFeats[ci][1];
                v1Pick = topKeys[ci];
            }
        }
        const bool v1Accept = (smax > nullMax) && (evBest == v1Pick) && (odBest == v1Pick);

        int chosenKey = v1Pick;
        float chosenConf = v1Accept ? 1.0f : 0.0f;
        bool accepted = v1Accept;

        if (rerankEnabled) {
            float logits[kMaxK]{};
            float maxLogit = -1e30f;
            int bestCi = 0;
            for (int ci = 0; ci < K; ++ci) {
                float s = 0.0f;
                for (int f = 0; f < 7; ++f) s += candFeats[ci][f] * drm::acelp_tbl::kRerankW[f];
                logits[ci] = s;
                if (s > maxLogit) { maxLogit = s; bestCi = ci; }
            }
            float sumExp = 0.0f;
            for (int ci = 0; ci < K; ++ci) sumExp += std::exp(logits[ci] - maxLogit);
            chosenKey = topKeys[bestCi];
            chosenConf = 1.0f / sumExp;
            accepted = (chosenConf >= acceptConfThr) || (v1Accept && chosenKey == v1Pick);
        }

        // Cross-mode HQ verification & rescue (from dec04 hq-beam Q2):
        // Path A: Strong HQ Stage-1 anchor (>=5 HQ frames) verifies or rescues (j0, j1).
        // Path B: Sparse (2..4) stationary 0xF8 HQ frames reject contradicted !v1Accept picks.
        if (hqHint && hqHint->roleAccepted[r] && hqHint->roleHqCount[r] >= 5) {
            const int hqKey = (int(hqHint->stage1J01[r][0]) << 8) | int(hqHint->stage1J01[r][1]);
            if (chosenKey != hqKey) {
                int hqBer = 0;
                for (int i = 0; i < nSl; ++i) {
                    const int v = ((c0[i] ^ (hqKey >> 8)) << 8) | (c1[i] ^ (hqKey & 255));
                    if (flagPool[i][v] & 1) ++hqBer;
                }
                if (hqBer * 2 <= nSl) {
                    chosenKey = hqKey;
                    accepted = true;
                    outRescued = true;
                } else if (!v1Accept) {
                    accepted = false;
                    outRejected = true;
                }
            }
        } else if (accepted && !v1Accept) {
            std::vector<int> hqStatSlots;
            for (int s = r; s < nFrames; s += 4) {
                if (cipher[s][0] == 0xF8) hqStatSlots.push_back(s);
            }
            if (int(hqStatSlots.size()) >= 2) {
                static constexpr uint8_t kHqProbe[4][4] = {
                    {0x00, 0x00, 0x00, 0x00},
                    {0xFF, 0xFF, 0xFF, 0xFF},
                    {0x55, 0xAA, 0x55, 0xAA},
                    {0xAA, 0x55, 0xAA, 0x55},
                };
                int validHq = 0;
                Decoder_State& st = stPool[0];
                for (int s : hqStatSlots) {
                    const uint8_t* tailSrc = nullptr;
                    for (int cand : {s - 1, s + 1, s - 2, s + 2, s - 3, s + 3}) {
                        if (cand >= 0 && cand < nFrames && (cand & 3) < 2 &&
                            fr[cand][0] >= 0xF8 && fr[cand][0] <= 0xFA) {
                            tailSrc = fr[cand];
                            break;
                        }
                    }
                    bool okOne = false;
                    const int nProbes = tailSrc ? 5 : 4;
                    for (int pi = 0; pi < nProbes && !okOne; ++pi) {
                        uint8_t trialHq[33];
                        std::memcpy(trialHq, cipher[s], 33);
                        trialHq[1] = uint8_t(cipher[s][1] ^ (chosenKey >> 8));
                        trialHq[4] = uint8_t(cipher[s][4] ^ (chosenKey & 255));
                        if (pi == 0 && tailSrc) {
                            for (int j = 2; j < 11; ++j) trialHq[1 + 3 * j] = tailSrc[1 + 3 * j];
                        } else {
                            const int q = tailSrc ? (pi - 1) : pi;
                            for (int j = 2; j < 11; ++j) {
                                trialHq[1 + 3 * j] = uint8_t(cipher[s][1 + 3 * j] ^ kHqProbe[q][(j - 2) & 3]);
                            }
                        }
                        restoreSnap(st, cleanSnap);
                        st.BER_detect = 0;
                        read_indices_from_djb(&st, trialHq, 264, 0, 0);
                        sdrpp_evs_early_stage = 3;
                        sdrpp_evs_partial_mode = 0;
                        sdrpp_evs_hq_env_only = 1;
                        sdrpp_evs_hq_valid = 0;
                        sdrpp_evs_hq_sweep_out = nullptr;
                        evs_dec(&st, dummyPcm, FRAMEMODE_NORMAL);
                        sdrpp_evs_early_stage = 0;
                        sdrpp_evs_hq_env_only = 0;
                        if (sdrpp_evs_hq_valid && sdrpp_evs_hq_clas != 1) {
                            okOne = true;
                        }
                    }
                    if (okOne) ++validHq;
                }
                if (validHq == 0) {
                    accepted = false;
                    outRejected = true;
                }
            }
        }

        roleAccepted[r] = accepted;
        roleConf[r] = chosenConf;
        outMask[0] = uint8_t(chosenKey >> 8);
        outMask[1] = uint8_t(chosenKey & 255);

        if (accepted) {
            for (int i = 0; i < nSl; ++i) {
                rf[slots[i]][1] = uint8_t(c0[i] ^ (chosenKey >> 8));
                rf[slots[i]][4] = uint8_t(c1[i] ^ (chosenKey & 255));
            }
            std::memcpy(fr, rf, sizeof(rf));
        }
    }

    void solveDec03(
        const uint8_t rawRoles[4][15][33],
        int nCycles,
        const uint8_t ks16[16],
        AcelpRtOutput& out,
        const AcelpHqCrossHint* hqHint
    ) {
        ensureDec03Buffers();
        out.partialMode = partialMode;
        const int nFrames = 4 * nCycles;

        uint8_t cipher[60][33]{};
        uint8_t fr[60][33]{};
        for (int c = 0; c < nCycles; ++c) {
            for (int r = 0; r < 4; ++r) {
                std::memcpy(cipher[4 * c + r], rawRoles[r][c], 33);
            }
        }
        std::memcpy(fr, cipher, sizeof(fr));

        std::memcpy(out.masks[0], ks16, 11);
        std::memcpy(out.masks[1], ks16 + 11, 5);
        out.roleAccepted[0] = true;
        out.roleAccepted[1] = true;
        out.roleConf[0] = 1.0f;
        out.roleConf[1] = 1.0f;

        for (int s = 0; s < nFrames; s += 4) {
            for (int j = 0; j < 11; ++j) fr[s][1 + 3 * j] ^= ks16[j];
        }
        for (int s = 1; s < nFrames; s += 4) {
            for (int j = 0; j < 5; ++j) fr[s][1 + 3 * j] ^= ks16[11 + j];
            const int nb = bestAcelpNb(fr, nFrames, s, -1, -1);
            for (int j = 5; j < 11; ++j) fr[s][1 + 3 * j] = fr[nb][1 + 3 * j];
        }

        bool goodBase[60]{};
        for (int s = 0; s < nFrames; ++s) {
            if ((s & 3) == 0 || (s & 3) == 1) goodBase[s] = true;
        }

        solveLsfRole(2, fr, cipher, nFrames, goodBase, out.roleAccepted, out.roleConf, out.masks[2],
                     hqHint, out.hqCrossRescued[2], out.hqCrossRejected[2]);
        if (out.roleAccepted[2]) {
            for (int s = 2; s < nFrames; s += 4) goodBase[s] = true;
        }
        solveLsfRole(3, fr, cipher, nFrames, goodBase, out.roleAccepted, out.roleConf, out.masks[3],
                     hqHint, out.hqCrossRescued[3], out.hqCrossRejected[3]);

        bool knownSf3[60]{}, knownSf0[60]{};
        float sf3Val[60]{}, sf0Val[60]{};
        for (int s = 0; s < nFrames; ++s) {
            const uint8_t m = fr[s][0];
            if ((s & 3) < 2 && (isGenMode(m) || isVoiMode(m))) {
                float c[4]{};
                framePitchContour(fr[s], -1, c);
                knownSf0[s] = true; sf0Val[s] = c[0];
                knownSf3[s] = true; sf3Val[s] = c[3];
            } else if ((s & 3) >= 2 && isGenMode(m)) {
                float c[4]{};
                framePitchContour(fr[s], 0, c);
                knownSf3[s] = true; sf3Val[s] = c[3];
            }
        }
        for (int r : {2, 3}) {
            if (!out.roleAccepted[r]) continue;
            const int j2 = solvePitchRole(fr, cipher, nFrames, r, knownSf3, sf3Val, knownSf0, sf0Val);
            if (j2 >= 0) {
                out.masks[r][2] = uint8_t(j2);
                for (int s = r; s < nFrames; s += 4) {
                    const uint8_t m = fr[s][0];
                    if (isGenMode(m) || isVoiMode(m)) {
                        fr[s][7] = uint8_t(cipher[s][7] ^ j2);
                        if (r == 2) {
                            float c[4]{};
                            framePitchContour(fr[s], -1, c);
                            knownSf3[s] = true;
                            sf3Val[s] = c[3];
                        }
                    }
                }
            }
        }

        bool knownGain[60]{};
        for (int s = 0; s < nFrames; s += 4) knownGain[s] = true;
        for (int r : {1, 2, 3}) {
            if (r >= 2 && !out.roleAccepted[r]) continue;
            const int k13 = solveGainRole(fr, cipher, nFrames, r, knownGain);
            if (k13 >= 0) {
                for (int s = r; s < nFrames; s += 4) {
                    if (isGenPure(fr[s][0]) || isVoiMode(fr[s][0])) {
                        putGain13(fr[s], cipher[s], k13);
                    }
                }
            }
        }

        for (int c = 0; c < nCycles; ++c) {
            for (int r = 0; r < 4; ++r) {
                const int s = 4 * c + r;
                std::memcpy(out.solvedFrames[r][c], fr[s], 33);
                const uint8_t hdr = out.solvedFrames[r][c][0];
                if (r == 0) {
                    out.frameAccepted[r][c] = true;
                } else {
                    out.frameAccepted[r][c] = out.roleAccepted[r] && isAcelpMode(hdr);
                    if (out.frameAccepted[r][c] && !(hdr >= 0x50 && hdr <= 0x63)) {
                        out.gscSafe[r][c] = checkGscSafe(out.solvedFrames[r][c], partialMode);
                    }
                }
            }
        }

        sdrpp_evs_early_stage = 0;
        sdrpp_evs_partial_mode = 0;
        sdrpp_evs_lsf_sweep_out = nullptr;
        out.usedDec03 = true;
    }
};

DprkAcelpRtSolver::DprkAcelpRtSolver() : impl_(std::make_unique<Impl>()) {}
DprkAcelpRtSolver::~DprkAcelpRtSolver() = default;

bool DprkAcelpRtSolver::solveSuperframe(
    const uint8_t rawRoles[4][15][33],
    int nCycles,
    const uint8_t ks16[16],
    bool role1Known5B,
    uint8_t outMasks[4][11],
    bool outGscSafe[4][15],
    double& outElapsedMs
) {
    AcelpRtOutput out;
    const bool ok = solveSuperframe(rawRoles, nCycles, ks16, role1Known5B, out, outElapsedMs);
    std::memcpy(outMasks, out.masks, 4 * 11);
    std::memcpy(outGscSafe, out.gscSafe, 4 * 15);
    return ok;
}

bool DprkAcelpRtSolver::solveSuperframe(
    const uint8_t rawRoles[4][15][33],
    int nCycles,
    const uint8_t ks16[16],
    bool role1Known5B,
    AcelpRtOutput& out,
    double& outElapsedMs,
    const AcelpHqCrossHint* hqHint
) {
    const auto t0 = std::chrono::steady_clock::now();
    out = AcelpRtOutput{};
    if (nCycles <= 0 || nCycles > 15) {
        outElapsedMs = 0.0;
        return false;
    }

    if (ks16 != nullptr && role1Known5B) {
        impl_->solveDec03(rawRoles, nCycles, ks16, out, hqHint);
        outElapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return true;
    }
    uint8_t (&outMasks)[4][11] = out.masks;
    bool (&outGscSafe)[4][15] = out.gscSafe;

    if (ks16 != nullptr) {
        std::memcpy(outMasks[0], ks16, 11);
        if (role1Known5B) {
            std::memcpy(outMasks[1], ks16 + 11, 5);
        }
    } else {
        if (!impl_->solveRole0Blind(rawRoles[0], nCycles, outMasks[0])) {
            sdrpp_evs_early_stage = 0;
            sdrpp_evs_partial_mode = 0;
            outElapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            return false;
        }
        role1Known5B = false;
    }

    AcelpAnchor r0Anchors[15]{};
    LsfSnap r0Snaps[15]{};
    uint8_t plain[33]{};
    const int r0PartialMode = (ks16 == nullptr) ? 3 : 0;
    for (int s = 0; s < nCycles; ++s) {
        applyMask(rawRoles[0][s], outMasks[0], plain);
        impl_->decodeRefAndSnap(plain, r0Anchors[s], r0Snaps[s], r0PartialMode);
    }

    AcelpAnchor nextR0[15]{};
    bool hasNext[15]{};
    for (int s = 0; s + 1 < nCycles; ++s) {
        nextR0[s] = r0Anchors[s + 1];
        hasNext[s] = true;
    }

    if (!role1Known5B) {
        impl_->solveOneRole(rawRoles[1], nCycles, r0Anchors, r0Snaps, nextR0, hasNext, 0.80f, 0.20f, outMasks[1]);
    }

    AcelpAnchor r1Anchors[15]{};
    LsfSnap r1Snaps[15]{};
    for (int s = 0; s < nCycles; ++s) {
        applyMask(rawRoles[1][s], outMasks[1], plain);
        impl_->decodeRefAndSnap(plain, r1Anchors[s], r1Snaps[s], 3);
    }

    impl_->solveOneRole(rawRoles[2], nCycles, r1Anchors, r1Snaps, nextR0, hasNext, 0.65f, 0.35f, outMasks[2]);

    AcelpAnchor r2Anchors[15]{};
    LsfSnap r2Snaps[15]{};
    for (int s = 0; s < nCycles; ++s) {
        applyMask(rawRoles[2][s], outMasks[2], plain);
        impl_->decodeRefAndSnap(plain, r2Anchors[s], r2Snaps[s], 3);
    }

    impl_->solveOneRole(rawRoles[3], nCycles, r2Anchors, r2Snaps, nextR0, hasNext, 0.45f, 0.55f, outMasks[3]);

    // Safety-gate GSC frames on Roles 0-3 (or Roles 1-3 when Role 0 is crib-keyed)
    out.roleAccepted[0] = true;
    for (int s = 0; s < nCycles; ++s) {
        applyMask(rawRoles[0][s], outMasks[0], out.solvedFrames[0][s]);
        const uint8_t hdr = out.solvedFrames[0][s][0];
        if (ks16 == nullptr && isGscHdr(hdr)) {
            outGscSafe[0][s] = impl_->checkGscSafe(out.solvedFrames[0][s], 3);
        }
        out.frameAccepted[0][s] = (ks16 != nullptr) || (hdr >= 0x50 && hdr <= 0x63) || outGscSafe[0][s];
    }
    for (int r = 1; r < 4; ++r) {
        out.roleAccepted[r] = true;
        for (int s = 0; s < nCycles; ++s) {
            applyMask(rawRoles[r][s], outMasks[r], out.solvedFrames[r][s]);
            const uint8_t hdr = out.solvedFrames[r][s][0];
            if (isGscHdr(hdr)) {
                outGscSafe[r][s] = impl_->checkGscSafe(out.solvedFrames[r][s], 3);
            }
            out.frameAccepted[r][s] = ((hdr >= 0x50 && hdr <= 0x63) || outGscSafe[r][s]);
        }
    }

    // Restore thread-local globals cleanly before returning
    sdrpp_evs_early_stage = 0;
    sdrpp_evs_partial_mode = 0;

    const auto t1 = std::chrono::steady_clock::now();
    outElapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

} // namespace drm
