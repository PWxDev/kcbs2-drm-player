#include "dprk_tcx_rt.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <numeric>
#include <thread>
#include <tuple>
#include <vector>

extern "C" {
#include "options.h"
#include "cnst.h"
#include "prot.h"
#include "rom_com.h"
void ACcontextMapping_encode2_no_mem_s17_LC(
    Encoder_State* st, int* values, int nt, int lastnz, int nbbits, int resQMaxBits, CONTEXT_HM_CONFIG* hm_cfg
);
}
#undef min
#undef max
#undef SWAP

extern "C" {
thread_local int sdrpp_tcx_probe_mode = 0;
thread_local void (*sdrpp_tcx_tree_cap_cb)(const Decoder_State*, int, int, int, const CONTEXT_HM_CONFIG*) = nullptr;
thread_local void (*sdrpp_tcx_raw_cap_cb)(int, int, int, int, int, const int*) = nullptr;
thread_local void (*sdrpp_tcx_lpd_cap_cb)(const Decoder_State*, int, const float*) = nullptr;
}

namespace drm {

namespace {

constexpr int kMaskByteOffsets[11] = {1, 4, 7, 10, 13, 16, 19, 22, 25, 28, 31};
constexpr int kMaskOffsetsTree[6] = {16, 19, 22, 25, 28, 31}; // p15, p18, p21, p24, p27, p30

constexpr uint8_t kSuffs2[2][11] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF},
};
constexpr uint8_t kSuffs4[4][11] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF},
    {0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55},
    {0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA},
};

inline bool isTcx20Hdr(uint8_t h) { return h >= 0xFD && h <= 0xFF; }

inline void unmaskFrame(const uint8_t raw[33], const uint8_t mask11[11], uint8_t out[33]) {
    std::memcpy(out, raw, 33);
    for (int i = 0; i < 11; ++i) {
        out[kMaskByteOffsets[i]] ^= mask11[i];
    }
}

struct TcxHdrInfo {
    bool valid = false;
    bool ber = false;
    int16_t core = 0;
    int16_t lastCore = 0;
    int16_t overlapMode = 0;
    int16_t blockStart = 0;
    int16_t lastnz = 0;
    int16_t nt = 0;
    int16_t tcxGainIdx = 0;
    int16_t igfAllZero = 0;
    int16_t igfNSfb = 0;
    int16_t ltpActive = 0;
    int16_t igfCurr[12]{};
    float ltpPitch = -1.0f;
    float ltpGain = 0.0f;
    float lsf[16]{};
    int16_t xRaw[320]{};
};

struct CapturedTree {
    bool captured = false;
    bool ber = false;
    bool mapped = false;
    int codecMode = MODE2;
    int start = 0;
    int nbbits = 0;
    int nt = 0;
    int residual = 0;
    int peaks = 0;
    int holes = 0;
    std::array<int, N_MAX + 1> order{};
    std::array<uint8_t, 296> bits{};
};

struct LsfCtx {
    float mem_MA[M]{};
    float mem_AR[M]{};
    float lsf_old[M]{};
    float lsp_old[M]{};
    float lsfold_uw[M]{};
    float lspold_uw[M]{};
    short envWeighted = 0;
};

struct ThreadCapture {
    TcxHdrInfo* hdr = nullptr;
    CapturedTree* tree = nullptr;
    bool gotRaw = false;
    bool gotLpd = false;
};

thread_local ThreadCapture g_tlCap{};

void onTreeCapture(const Decoder_State* st, int nt, int nbbits, int resQMaxBits, const CONTEXT_HM_CONFIG* hmCfg) {
    CapturedTree* dst = g_tlCap.tree;
    if (!dst || dst->captured) return;
    dst->captured = true;
    dst->ber = (st->BER_detect != 0);
    dst->codecMode = st->codec_mode;
    dst->start = st->next_bit_pos;
    dst->nbbits = nbbits;
    dst->nt = nt;
    dst->residual = resQMaxBits;
    std::copy_n(st->bit_stream, 296, dst->bits.begin());
    if (hmCfg) {
        dst->mapped = true;
        dst->peaks = hmCfg->numPeakIndices;
        dst->holes = hmCfg->numHoleIndices;
        std::copy_n(hmCfg->indexBuffer, nt + 1, dst->order.begin());
    }
}

void onRawCapture(int nt, int lastnz, int startBitPos, int /*signStart*/, int /*minLsbs*/, const int* x) {
    TcxHdrInfo* dst = g_tlCap.hdr;
    if (!dst) return;
    g_tlCap.gotRaw = true;
    dst->nt = int16_t(nt);
    dst->lastnz = int16_t(lastnz);
    dst->blockStart = int16_t(startBitPos);
    const int lim = std::min(nt, 320);
    for (int i = 0; i < lim; ++i) {
        int v = x[i];
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        dst->xRaw[i] = int16_t(v);
    }
}

void onLpdCapture(const Decoder_State* st, int gainIdx, const float* lsfCur) {
    TcxHdrInfo* dst = g_tlCap.hdr;
    if (!dst) return;
    g_tlCap.gotLpd = true;
    dst->core = st->core;
    dst->lastCore = st->last_core;
    dst->overlapMode = st->tcx_cfg.tcx_curr_overlap_mode;
    dst->tcxGainIdx = int16_t(gainIdx);
    dst->ltpActive = (st->tcxltp && st->tcxltp_gain > 0.0f) ? 1 : 0;
    dst->ltpGain = st->tcxltp_gain;
    dst->ltpPitch = st->tcxltp
        ? (float(st->tcxltp_pitch_int) + float(st->tcxltp_pitch_fr) / float(std::max<short>(st->pit_res_max, 1)))
        : -1.0f;
    for (int i = 0; i < 16; ++i) dst->lsf[i] = lsfCur[i];

    const int gridIdx = (st->last_core == ACELP_CORE) ? IGF_GRID_LB_TRAN : IGF_GRID_LB_NORM;
    const auto& igfPriv = st->hIGFDec.igfData;
    const auto& grid = igfPriv.igfInfo.grid[gridIdx];
    const int sfb0 = std::max(0, int(grid.startSfb));
    const int sfb1 = std::min(IGF_MAX_SFB, int(grid.stopSfb));
    const int nSfb = std::max(0, std::min(12, sfb1 - sfb0));
    dst->igfAllZero = int16_t(st->hIGFDec.infoIGFAllZero);
    dst->igfNSfb = int16_t(nSfb);
    for (int i = 0; i < nSfb; ++i) {
        dst->igfCurr[i] = int16_t(igfPriv.igf_curr[sfb0 + i]);
    }
}

void saveLsfCtx(const Decoder_State& st, LsfCtx& ctx) {
    std::copy_n(st.mem_MA, M, ctx.mem_MA);
    std::copy_n(st.mem_AR, M, ctx.mem_AR);
    std::copy_n(st.lsf_old, M, ctx.lsf_old);
    std::copy_n(st.lsp_old, M, ctx.lsp_old);
    std::copy_n(st.lsfold_uw, M, ctx.lsfold_uw);
    std::copy_n(st.lspold_uw, M, ctx.lspold_uw);
    ctx.envWeighted = st.envWeighted;
}

void applyLsfCtx(Decoder_State& st, const LsfCtx& ctx) {
    std::copy_n(ctx.mem_MA, M, st.mem_MA);
    std::copy_n(ctx.mem_AR, M, st.mem_AR);
    std::copy_n(ctx.lsf_old, M, st.lsf_old);
    std::copy_n(ctx.lsp_old, M, st.lsp_old);
    std::copy_n(ctx.lsfold_uw, M, st.lsfold_uw);
    std::copy_n(ctx.lspold_uw, M, st.lspold_uw);
    st.envWeighted = ctx.envWeighted;
}

class LsfLogSpectrum {
public:
    static constexpr size_t kBins = 128;
    using Values = std::array<double, kBins>;

    LsfLogSpectrum() {
        for (size_t i = 0; i < kBins; ++i) {
            const double angle = -kPi * double(i) / double(kBins - 1);
            const double zr = 0.92 * std::cos(angle);
            const double zi = 0.92 * std::sin(angle);
            const double z2r = zr * zr - zi * zi;
            const double z2i = 2.0 * zr * zi;
            bins_[i] = {zr, zi, 1.0 + z2r, z2i};
        }
    }

    Values compute(const float* lsf) const {
        std::array<double, M> cosine{};
        for (size_t k = 0; k < M; ++k) cosine[k] = std::cos(2.0 * kPi * double(lsf[k]) / 12800.0);
        Values values{};
        for (size_t i = 0; i < kBins; ++i) {
            const auto& bin = bins_[i];
            double pr = 1.0 + bin.real, pi = bin.imag;
            double qr = 1.0 - bin.real, qi = -bin.imag;
            for (size_t k = 0; k < M; k += 2) {
                const double a = -2.0 * cosine[k], b = -2.0 * cosine[k + 1];
                mul(pr, pi, bin.baseReal + a * bin.real, bin.baseImag + a * bin.imag);
                mul(qr, qi, bin.baseReal + b * bin.real, bin.baseImag + b * bin.imag);
            }
            const double real = 0.5 * (pr + qr);
            const double imag = 0.5 * (pi + qi);
            values[i] = -std::log(std::sqrt(real * real + imag * imag) + 1e-6);
        }
        return values;
    }

private:
    struct Bin { double real, imag, baseReal, baseImag; };
    std::array<Bin, kBins> bins_{};
    static constexpr double kPi = 3.141592653589793238462643383279502884;

    static inline void mul(double& real, double& imag, double rr, double ri) {
        const double nr = real * rr - imag * ri;
        imag = real * ri + imag * rr;
        real = nr;
    }
};

const LsfLogSpectrum& sharedLogSpec() {
    static const LsfLogSpectrum inst;
    return inst;
}

void smooth3(const double in[320], double out[320]) {
    out[0] = 0.75 * in[0] + 0.25 * in[1];
    for (int i = 1; i < 319; ++i) {
        out[i] = 0.25 * in[i - 1] + 0.5 * in[i] + 0.25 * in[i + 1];
    }
    out[319] = 0.25 * in[318] + 0.75 * in[319];
}

double cosine320(const double a[320], const double b[320]) {
    double num = 0.0, da = 0.0, db = 0.0;
    for (int i = 0; i < 320; ++i) {
        num += a[i] * b[i];
        da += a[i] * a[i];
        db += b[i] * b[i];
    }
    return num / (std::sqrt(da * db) + 1e-12);
}

void zscoreVec(const std::vector<double>& v, std::vector<double>& out) {
    out.resize(v.size());
    if (v.empty()) return;
    double sum = 0.0;
    for (double x : v) sum += x;
    double mean = sum / double(v.size());
    double var = 0.0;
    for (double x : v) {
        double d = x - mean;
        var += d * d;
    }
    double sd = std::sqrt(var / double(v.size()));
    if (sd < 1e-12) {
        std::fill(out.begin(), out.end(), 0.0);
        return;
    }
    for (size_t i = 0; i < v.size(); ++i) {
        out[i] = (v[i] - mean) / sd;
    }
}

// =====================================================================
// Arithmetic tree search (exact parity with evs_tcx_arith_tree.cpp)
// =====================================================================
using Frame33 = std::array<uint8_t, 33>;

struct AcFrameCfg {
    int slot = -1;
    Frame33 raw{};
    bool ber = false;
    bool mapped = false;
    int codecMode = MODE2;
    int maxFwdBit = 280;
    int startBitPos = 0;
    int nbbits = 0;
    int nt = 0;
    int residual = 0;
    int nLenBits = 0;
    int peaks = 0;
    int holes = 0;
    std::array<int, N_MAX + 1> origOrder{};
    std::array<uint8_t, 296> baseBits{};
};

struct AcState {
    uint64_t low = 0;
    uint64_t high = 0;
    uint64_t vobf = 0;
    int32_t bitPos = 0;
    int32_t lsbsBitPos = 0;
    int32_t overflowBitPos = 0;
    int32_t restBits = 0;
    int32_t restBitsOverflow = 0;
    int16_t k = 0;
    int16_t lastnz = 0;
    int16_t ntHalf = 0;
    int16_t nbbitsM2 = 0;
    int16_t rateFlag = 0;
    int16_t c[2] = {0, 0};
    int16_t ii[2] = {0, 0};
    int16_t numPeakIndicesOrig = 0;
    int16_t numHoleIndices = 0;
    int16_t nWrites = 0;
    uint8_t p1 = 0;
    uint8_t p2 = 0;
    bool started = false;
    bool done = false;
    bool rejected = false;
    bool overflowBroke = false;
    bool touchedP30 = false;
    bool verified = false;
};

struct FrameScratch {
    std::array<int, N_MAX> x{};
    std::array<int16_t, N_MAX> widx{};
};

inline void rollbackWrites(FrameScratch& fs, int curWrites, int targetWrites) {
    while (curWrites > targetWrites) {
        fs.x[fs.widx[--curWrites]] = 0;
    }
}

inline void applyTreeMaskByte(std::array<uint8_t, 296>& bits, const Frame33& raw, int offsetIdx, uint8_t maskVal) {
    const int byteOff = kMaskOffsetsTree[offsetIdx];
    const uint8_t v = raw[byteOff] ^ maskVal;
    uint8_t* dst = bits.data() + byteOff * 8;
    for (int b = 0; b < 8; ++b) {
        dst[b] = (v >> (7 - b)) & 1U;
    }
}

inline int mappedIndexAt(const AcFrameCfg& cfg, const AcState& s, int idx) {
    int v = cfg.origOrder[idx];
    if (idx >= cfg.peaks + s.numHoleIndices && idx < cfg.nt) {
        v += cfg.nt;
    }
    return v;
}

inline int getNextCoeffMapped(AcState& s, const AcFrameCfg& cfg, uint8_t* pp, int* idx) {
    const int idxHole = s.ii[0];
    const int idxPeak = s.ii[1];
    const int vHole = mappedIndexAt(cfg, s, idxHole);
    const int vPeak = mappedIndexAt(cfg, s, idxPeak);
    unsigned int p = static_cast<unsigned int>((idxPeak - s.numPeakIndicesOrig) & (vPeak - vHole));
    p >>= (sizeof(p) * 8 - 1);
    *pp = static_cast<uint8_t>(p);
    *idx = s.ii[p];
    s.ii[p]++;
    return p ? vPeak : vHole;
}

inline int getNextCoeffUnmapped(AcState& s, int* idx) {
    *idx = s.ii[0];
    s.ii[0]++;
    return *idx;
}

inline int mulSbc14(int r, int c) {
    return (r * c) >> stat_bitsnew;
}

bool verifyCanonical(const AcFrameCfg& cfg, AcState& s, const std::array<uint8_t, 296>& bits, const FrameScratch& fs) {
    if (s.rejected || !s.done) return false;
    if (s.lastnz <= 1 || s.lastnz > cfg.nt) return false;

    if (!cfg.mapped) {
        if (s.overflowBroke) return false;
        if (s.lastnz > 2 && fs.x[s.lastnz - 1] == 0 && fs.x[s.lastnz - 2] == 0) return false;
    }

    int bitPos = s.bitPos - (cbitsnew - 2);
    if (s.overflowBroke) {
        const int rb = s.restBits + s.nbbitsM2;
        bitPos = cfg.startBitPos + cfg.nbbits - rb;
    }
    if (bitPos < 0 || bitPos > cfg.maxFwdBit) return false;

    std::array<int, N_MAX + NPRM_RESQ> values{};
    std::copy_n(fs.x.begin(), cfg.nt, values.begin());
    const int nSign = cfg.mapped ? cfg.nt : s.lastnz;
    for (int k = 0; k < nSign; ++k) {
        if (values[k] > 0) {
            if (bitPos >= cfg.maxFwdBit) return false;
            if (bitPos >= 248 && bitPos < 256) s.touchedP30 = true;
            values[k] *= 1 - 2 * static_cast<int>(bits[bitPos++]);
        }
    }
    const int resQBits = std::min(cfg.residual, s.lsbsBitPos + 1 - bitPos);
    if (resQBits < 0 || resQBits > NPRM_RESQ) return false;
    for (int k = 0; k < resQBits; ++k) {
        const int pos = s.lsbsBitPos - k;
        if (pos >= 248 && pos < 256) s.touchedP30 = true;
        if (pos < 0 || pos >= 264) return false;
        values[cfg.nt + k] = static_cast<int>(bits[pos]);
    }

    auto order = cfg.origOrder;
    CONTEXT_HM_CONFIG stockCfg{order.data(), order.data(), order.data() + cfg.peaks, cfg.peaks, cfg.holes};
    Encoder_State encoder{};
    std::array<Indice, MAX_NUM_INDICES> indices{};
    encoder.ind_list = indices.data();
    encoder.next_ind = 0;
    encoder.nb_bits_tot = 0;
    ACcontextMapping_encode2_no_mem_s17_LC(
        &encoder,
        values.data(),
        cfg.nt,
        s.lastnz,
        cfg.nbbits,
        cfg.residual,
        cfg.mapped ? &stockCfg : nullptr
    );
    if (encoder.nb_bits_tot != cfg.nbbits) return false;

    int pos = cfg.startBitPos;
    for (int i = 0; i < encoder.next_ind; ++i) {
        const auto& word = encoder.ind_list[i];
        for (int bit = word.nb_bits - 1; bit >= 0; --bit) {
            if (((word.value >> bit) & 1) != bits[pos]) return false;
            ++pos;
        }
    }
    return pos == cfg.startBitPos + cfg.nbbits;
}

inline bool isUnassignedMaskBit(int pos, int limitBit) {
    return pos >= limitBit && pos < 248 && (((pos >> 3) - 16) % 3 == 0);
}

bool advanceUntilBit(
    AcState& s,
    const AcFrameCfg& cfg,
    const std::array<uint8_t, 296>& bits,
    FrameScratch& fs,
    int limitBit,
    bool finalize,
    bool skipP30Touched
) {
    if (s.rejected) return false;
    if (s.done) {
        if (finalize && !s.verified) {
            s.verified = verifyCanonical(cfg, s, bits, fs);
            if (!s.verified && !(skipP30Touched && s.touchedP30)) {
                s.rejected = true;
                return false;
            }
            s.verified = true;
        }
        return true;
    }

    auto readFwd = [&](int nbits, uint64_t& val, bool& paused, bool& ber) -> bool {
        if (!finalize && s.bitPos + nbits > limitBit) { paused = true; return false; }
        if (s.bitPos + nbits > 264) { ber = true; return false; }
        uint64_t v = 0;
        for (int i = 0; i < nbits; ++i) v = (v << 1) | bits[s.bitPos++];
        val = v;
        return true;
    };

    auto readFwd1 = [&](bool& paused, bool& ber) -> int {
        if (!finalize && s.bitPos >= limitBit) { paused = true; return 0; }
        if (s.bitPos >= cfg.maxFwdBit) { ber = true; return 0; }
        if (s.bitPos >= 248 && s.bitPos < 256) s.touchedP30 = true;
        return static_cast<int>(bits[s.bitPos++]);
    };

    auto readRev1 = [&](bool& paused, bool& ber) -> int {
        const int p = s.lsbsBitPos;
        if (p < 0 || p >= 264) { ber = true; return 0; }
        if (!finalize && isUnassignedMaskBit(p, limitBit)) { paused = true; return 0; }
        s.lsbsBitPos = p - 1;
        if (p >= 248 && p < 256) s.touchedP30 = true;
        return static_cast<int>(bits[p]);
    };

    if (!s.started) {
        AcState snap = s;
        bool paused = false, ber = false;
        if (cfg.ber) { s.rejected = true; return false; }
        s.bitPos = cfg.startBitPos;
        s.lsbsBitPos = cfg.startBitPos + cfg.nbbits - 1;
        s.rateFlag = (cfg.nbbits > 400) ? (2 << NBITS_CONTEXT) : 0;
        s.ntHalf = static_cast<int16_t>(cfg.nt >> 1);

        uint64_t nVal = 0;
        if (!readFwd(cfg.nLenBits, nVal, paused, ber)) {
            if (paused) { s = snap; return true; }
            s.rejected = true;
            return false;
        }
        const int n = static_cast<int>(nVal) + 1;
        s.lastnz = static_cast<int16_t>(n << 1);
        if (s.lastnz <= 1 || s.lastnz > cfg.nt) { s.rejected = true; return false; }

        s.c[0] = s.c[1] = 0;
        if (cfg.mapped) {
            const int npk = std::min<int>(cfg.peaks, s.lastnz);
            const int nhl = s.lastnz - npk;
            s.numHoleIndices = static_cast<int16_t>(nhl);
            s.ii[0] = static_cast<int16_t>(cfg.peaks);
            s.ii[1] = 0;
            s.numPeakIndicesOrig = static_cast<int16_t>(npk);
            s.p1 = s.p2 = 0;
        } else {
            s.ii[0] = 0;
            s.p1 = s.p2 = 0;
        }

        uint64_t val16 = 0;
        if (!readFwd(cbitsnew, val16, paused, ber)) {
            if (paused) { s = snap; return true; }
            s.rejected = true;
            return false;
        }
        s.low = 0;
        s.high = ari_q4new;
        s.vobf = val16;
        s.overflowBitPos = s.bitPos;
        s.nbbitsM2 = static_cast<int16_t>(cfg.nbbits + cbitsnew - 2);
        s.restBitsOverflow = s.restBits = -s.nbbitsM2;
        s.k = 0;
        s.started = true;
    }

    while (s.k < s.lastnz) {
        AcState snap = s;
        bool paused = false, ber = false;
        int a1_i, b1_i, idx1, idx2;
        if (cfg.mapped) {
            a1_i = getNextCoeffMapped(s, cfg, &s.p1, &idx1);
            b1_i = getNextCoeffMapped(s, cfg, &s.p2, &idx2);
        } else {
            a1_i = getNextCoeffUnmapped(s, &idx1);
            b1_i = getNextCoeffUnmapped(s, &idx2);
        }
        const int idx = std::min(idx1, idx2);
        int16_t* ctx = &s.c[s.p1 | s.p2];
        int t = *ctx + s.rateFlag;
        t -= ((s.ntHalf - idx) >> (sizeof(int) * 8 - 1)) << NBITS_CONTEXT;

        if (t < 0 || s.lsbsBitPos <= 0) { s.rejected = true; return false; }

        int escNb = 0, r = 0, a = 0, b = 0, lev = 0;
        for (lev = 0; lev < 15 && s.lsbsBitPos > 0; ++lev) {
            escNb = std::min(lev, 3);
            const int pki = ari_lookup_s17_LC[t + (escNb << (NBITS_CONTEXT + NBITS_RATEQ))];
            const unsigned short* cumFreq = ari_pk_s17_LC_ext[pki];

            uint64_t low = s.low, high = s.high, value = s.vobf;
            const uint64_t range = high - low + 1;
            const uint64_t cum = static_cast<uint64_t>((static_cast<int32_t>(value - low + 1) << stat_bitsnew) - 1);
            const unsigned short* p = cumFreq;
            if (static_cast<uint64_t>(p[8]) * range > cum) p += 8;
            if (static_cast<uint64_t>(p[4]) * range > cum) p += 4;
            if (static_cast<uint64_t>(p[2]) * range > cum) p += 2;
            if (static_cast<uint64_t>(p[1]) * range > cum) {
                p += 1;
                if ((p == cumFreq + 15) && (static_cast<uint64_t>(p[1]) * range > cum)) p += 1;
            }
            const int sym = static_cast<int>(p - cumFreq);
            high = low + static_cast<uint64_t>(mulSbc14(static_cast<int>(range), cumFreq[sym])) - 1;
            low += static_cast<uint64_t>(mulSbc14(static_cast<int>(range), cumFreq[sym + 1]));

            for (;;) {
                if (high >= ari_q2new) {
                    if (low >= ari_q2new) {
                        value -= ari_q2new; low -= ari_q2new; high -= ari_q2new;
                    } else if (low >= ari_q1new && high < ari_q3new) {
                        value -= ari_q1new; low -= ari_q1new; high -= ari_q1new;
                    } else {
                        break;
                    }
                }
                low += low;
                high += high + 1;
                const int bit = readFwd1(paused, ber);
                if (paused) { s = snap; return true; }
                if (ber) { s.rejected = true; return false; }
                value = (value << 1) | static_cast<uint64_t>(bit);
            }
            s.low = low; s.high = high; s.vobf = value;
            r = sym;
            if (r < VAL_ESC) break;

            const int lsbA = readRev1(paused, ber);
            if (paused) { s = snap; return true; }
            if (ber) { s.rejected = true; return false; }
            const int lsbB = readRev1(paused, ber);
            if (paused) { s = snap; return true; }
            if (ber) { s.rejected = true; return false; }
            a += lsbA << lev;
            b += lsbB << lev;
        }

        if ((s.lsbsBitPos < -1 && r >= VAL_ESC) || (lev > 14)) {
            s.rejected = true;
            return false;
        }

        const int b1 = r >> 2;
        const int a1 = r & 0x3;
        a += a1 << lev;
        b += b1 << lev;

        s.restBits += 2 * lev + std::min(a, 1) + std::min(b, 1);
        if (s.bitPos - cfg.startBitPos + s.restBits > 0) {
            s.bitPos = s.overflowBitPos;
            s.restBits = s.restBitsOverflow;
            s.overflowBroke = true;
            s.done = true;
            break;
        }
        s.overflowBitPos = s.bitPos;
        s.restBitsOverflow = s.restBits;

        if (a != 0) { fs.x[a1_i] = a; fs.widx[s.nWrites++] = static_cast<int16_t>(a1_i); }
        if (b != 0) { fs.x[b1_i] = b; fs.widx[s.nWrites++] = static_cast<int16_t>(b1_i); }

        if (s.p1 == s.p2) {
            const int lv = escNb - 1;
            const int tt = (lv <= 0) ? (1 + (a1 + b1) * (lv + 2)) : (13 + lv);
            *ctx = static_cast<int16_t>((*ctx & 0xf) * 16 + tt);
        } else {
            if (idx1 & 1) s.c[s.p1] = static_cast<int16_t>(update_mixed_context(s.c[s.p1], a));
            if (idx2 & 1) s.c[s.p2] = static_cast<int16_t>(update_mixed_context(s.c[s.p2], b));
        }
        s.k += 2;
    }

    s.done = true;
    if (finalize) {
        s.verified = verifyCanonical(cfg, s, bits, fs);
        if (!s.verified && !(skipP30Touched && s.touchedP30)) {
            s.rejected = true;
            return false;
        }
        s.verified = true;
    }
    return true;
}

void searchTreeTriples(
    const std::vector<AcFrameCfg>& cfgs,
    const std::vector<std::array<uint8_t, 3>>& triples,
    bool skipP30Touched,
    std::chrono::steady_clock::time_point deadline,
    std::vector<std::array<uint8_t, 5>>& outHits
) {
    outHits.clear();
    if (cfgs.empty() || triples.empty()) return;
    const int K = static_cast<int>(cfgs.size());
    std::vector<AcState> st1(K), st2(K);
    std::vector<std::array<uint8_t, 296>> bits(K);
    std::vector<FrameScratch> scratch(K);

    for (const auto& tr : triples) {
        if (std::chrono::steady_clock::now() >= deadline) break;
        const uint8_t p15 = tr[0], p18 = tr[1], p21 = tr[2];
        int maxF1 = -1;
        bool ok1 = true;
        for (int f = 0; f < K; ++f) {
            bits[f] = cfgs[f].baseBits;
            applyTreeMaskByte(bits[f], cfgs[f].raw, 0, p15);
            applyTreeMaskByte(bits[f], cfgs[f].raw, 1, p18);
            applyTreeMaskByte(bits[f], cfgs[f].raw, 2, p21);
            st1[f] = AcState{};
            if (!advanceUntilBit(st1[f], cfgs[f], bits[f], scratch[f], 200, false, skipP30Touched)) {
                rollbackWrites(scratch[f], st1[f].nWrites, 0);
                ok1 = false;
                break;
            }
            maxF1 = f;
        }

        if (ok1) {
            for (int p24 = 0; p24 < 256; ++p24) {
                if ((p24 & 15) == 0 && std::chrono::steady_clock::now() >= deadline) break;
                int maxF2 = -1;
                bool ok2 = true;
                for (int f = 0; f < K; ++f) {
                    st2[f] = st1[f];
                    applyTreeMaskByte(bits[f], cfgs[f].raw, 3, uint8_t(p24));
                    if (!advanceUntilBit(st2[f], cfgs[f], bits[f], scratch[f], 224, false, skipP30Touched)) {
                        rollbackWrites(scratch[f], st2[f].nWrites, st1[f].nWrites);
                        ok2 = false;
                        break;
                    }
                    maxF2 = f;
                }
                if (ok2) {
                    for (int p27 = 0; p27 < 256; ++p27) {
                        bool ok3 = true;
                        for (int f = 0; f < K; ++f) {
                            AcState leaf = st2[f];
                            applyTreeMaskByte(bits[f], cfgs[f].raw, 4, uint8_t(p27));
                            const bool passed = advanceUntilBit(leaf, cfgs[f], bits[f], scratch[f], 296, true, skipP30Touched);
                            rollbackWrites(scratch[f], leaf.nWrites, st2[f].nWrites);
                            if (!passed) {
                                ok3 = false;
                                break;
                            }
                        }
                        if (ok3) {
                            outHits.push_back({p15, p18, p21, uint8_t(p24), uint8_t(p27)});
                        }
                    }
                }
                for (int r = 0; r <= maxF2; ++r) {
                    rollbackWrites(scratch[r], st2[r].nWrites, st1[r].nWrites);
                }
            }
        }

        for (int r = 0; r <= maxF1; ++r) {
            rollbackWrites(scratch[r], st1[r].nWrites, 0);
        }
    }
}

struct Mask10Cmp {
    bool operator()(const std::array<uint8_t, 10>& a, const std::array<uint8_t, 10>& b) const {
        return std::memcmp(a.data(), b.data(), 10) < 0;
    }
};

struct Pref5Cmp {
    bool operator()(const std::array<uint8_t, 5>& a, const std::array<uint8_t, 5>& b) const {
        return std::memcmp(a.data(), b.data(), 5) < 0;
    }
};

double corrVec(const float* a, const float* b, int n) {
    double sa = 0, sb = 0;
    for (int i = 0; i < n; ++i) { sa += a[i]; sb += b[i]; }
    double ma = sa / n, mb = sb / n;
    double num = 0, da = 0, db = 0;
    for (int i = 0; i < n; ++i) {
        double xa = a[i] - ma, xb = b[i] - mb;
        num += xa * xb; da += xa * xa; db += xb * xb;
    }
    return num / (std::sqrt(da * db) + 1e-12);
}

std::vector<int> pickSubSlots(const std::vector<int>& slots, size_t maxCount) {
    if (slots.size() <= maxCount) return slots;
    std::vector<int> out;
    out.reserve(maxCount);
    for (size_t i = 0; i < maxCount; ++i) {
        size_t idx = (i * (slots.size() - 1)) / (maxCount - 1);
        out.push_back(slots[idx]);
    }
    return out;
}

std::vector<int> pickContigSlots(const std::vector<int>& slots, size_t maxCount) {
    if (slots.size() <= maxCount) return slots;
    size_t bestStart = 0, bestLen = 1, curStart = 0;
    for (size_t i = 1; i < slots.size(); ++i) {
        if (slots[i] != slots[i - 1] + 1) curStart = i;
        if (i - curStart + 1 > bestLen) {
            bestLen = i - curStart + 1;
            bestStart = curStart;
        }
    }
    if (bestLen >= 3) {
        const size_t take = std::min(bestLen, maxCount);
        const size_t start = bestStart + (bestLen - take) / 2;
        return std::vector<int>(slots.begin() + ptrdiff_t(start), slots.begin() + ptrdiff_t(start + take));
    }
    return pickSubSlots(slots, maxCount);
}

} // namespace

struct DprkTcxRtSolver::Impl {
    static constexpr int kThreads = 8;

    std::vector<Decoder_State> cleanPool;
    std::vector<Decoder_State> workPool;
    std::vector<std::array<float, L_FRAME48k>> pcmPool;
    std::vector<std::thread> workers;

    std::mutex qMtx;
    std::condition_variable qCv;
    std::condition_variable doneCv;
    std::function<void(int, int)> currentTask;
    int nextItem = 0;
    int totalItems = 0;
    int activeWorkers = 0;
    uint64_t generation = 0;
    bool stopPool = false;
    int budgetMs = 550;
    bool deadlineActive = false;
    std::chrono::steady_clock::time_point deadline{};

    bool timedOut() const {
        return deadlineActive && std::chrono::steady_clock::now() >= deadline;
    }

    static void initFreshState(Decoder_State& st, bool allocHeap) {
        if (allocHeap) {
            std::memset(&st, 0, sizeof(Decoder_State));
        }
        st.output_Fs = 48000;
        st.bitstreamformat = MIME;
        st.total_brate = ACELP_13k20;
        st.codec_mode = MODE1;
        if (allocHeap) {
            init_decoder(&st);
        }
        st.prev_bfi = 1;
    }

    Impl()
        : cleanPool(kThreads), workPool(kThreads), pcmPool(kThreads) {
        if (const char* env = std::getenv("SDRPP_DRM_TCX_BUDGET_MS")) {
            char* endp = nullptr;
            long v = std::strtol(env, &endp, 10);
            if (endp != env) {
                budgetMs = int(std::clamp<long>(v, 50, 5000));
            }
        }
        for (int i = 0; i < kThreads; ++i) {
            initFreshState(cleanPool[i], true);
        }
        workers.reserve(kThreads);
        for (int tid = 0; tid < kThreads; ++tid) {
            workers.emplace_back([this, tid]() {
                uint64_t myGen = 0;
                for (;;) {
                    int idx = -1;
                    std::function<void(int, int)> fn;
                    {
                        std::unique_lock<std::mutex> lk(qMtx);
                        qCv.wait(lk, [&]() {
                            return stopPool || (generation != myGen && nextItem < totalItems);
                        });
                        if (stopPool) break;
                        if (timedOut()) {
                            nextItem = totalItems;
                            myGen = generation;
                            if (activeWorkers == 0) doneCv.notify_all();
                            continue;
                        }
                        if (generation != myGen && nextItem >= totalItems) {
                            myGen = generation;
                            continue;
                        }
                        idx = nextItem++;
                        fn = currentTask;
                        ++activeWorkers;
                    }
                    fn(tid, idx);
                    {
                        std::lock_guard<std::mutex> lk(qMtx);
                        --activeWorkers;
                        if (timedOut()) nextItem = totalItems;
                        if (nextItem >= totalItems && activeWorkers == 0) {
                            myGen = generation;
                            doneCv.notify_all();
                        }
                    }
                }
            });
        }
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lk(qMtx);
            stopPool = true;
            ++generation;
        }
        qCv.notify_all();
        for (auto& th : workers) {
            if (th.joinable()) th.join();
        }
        for (int i = 0; i < kThreads; ++i) {
            destroy_decoder(&cleanPool[i]);
        }
    }

    void parallelFor(int count, const std::function<void(int, int)>& fn) {
        if (count <= 0) return;
        if (count == 1) {
            fn(0, 0);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(qMtx);
            currentTask = fn;
            nextItem = 0;
            totalItems = count;
            activeWorkers = 0;
            ++generation;
        }
        qCv.notify_all();
        {
            std::unique_lock<std::mutex> lk(qMtx);
            doneCv.wait(lk, [&]() { return nextItem >= totalItems && activeWorkers == 0; });
        }
    }

    TcxHdrInfo probeSingleFrame(int tid, const uint8_t frame[33], const LsfCtx* pairCtxOrNull) {
        Decoder_State& st = workPool[tid];
        std::memcpy(&st, &cleanPool[tid], sizeof(Decoder_State));
        if (pairCtxOrNull) {
            applyLsfCtx(st, *pairCtxOrNull);
        }

        TcxHdrInfo info{};
        g_tlCap.hdr = &info;
        g_tlCap.tree = nullptr;
        g_tlCap.gotRaw = false;
        g_tlCap.gotLpd = false;

        sdrpp_tcx_probe_mode = 1;
        sdrpp_tcx_tree_cap_cb = nullptr;
        sdrpp_tcx_raw_cap_cb = onRawCapture;
        sdrpp_tcx_lpd_cap_cb = onLpdCapture;

        uint8_t buf[33];
        std::memcpy(buf, frame, 33);
        read_indices_from_djb(&st, buf, 264, 0, 0);
        evs_dec(&st, pcmPool[tid].data(), st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);

        sdrpp_tcx_probe_mode = 0;
        sdrpp_tcx_raw_cap_cb = nullptr;
        sdrpp_tcx_lpd_cap_cb = nullptr;
        g_tlCap.hdr = nullptr;

        info.ber = (st.BER_detect != 0) || (st.bfi != 0);
        info.valid = g_tlCap.gotRaw && g_tlCap.gotLpd && !info.ber;
        return info;
    }

    AcFrameCfg prepareTreeCfg(int tid, int slot, const uint8_t raw[33], const uint8_t pref5[5]) {
        Decoder_State& st = workPool[tid];
        std::memcpy(&st, &cleanPool[tid], sizeof(Decoder_State));

        CapturedTree cap{};
        g_tlCap.hdr = nullptr;
        g_tlCap.tree = &cap;

        sdrpp_tcx_probe_mode = 2;
        sdrpp_tcx_tree_cap_cb = onTreeCapture;
        sdrpp_tcx_raw_cap_cb = nullptr;
        sdrpp_tcx_lpd_cap_cb = nullptr;

        uint8_t unmask5[11]{};
        std::memcpy(unmask5, pref5, 5);
        uint8_t buf[33];
        unmaskFrame(raw, unmask5, buf);
        read_indices_from_djb(&st, buf, 264, 0, 0);
        evs_dec(&st, pcmPool[tid].data(), st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);

        sdrpp_tcx_probe_mode = 0;
        sdrpp_tcx_tree_cap_cb = nullptr;
        g_tlCap.tree = nullptr;

        AcFrameCfg cfg{};
        cfg.slot = slot;
        std::memcpy(cfg.raw.data(), buf, 33);
        if (!cap.captured || cap.ber || st.BER_detect || st.bfi || cap.start > 128 || cap.start + cap.nbbits != 264) {
            cfg.ber = true;
            return cfg;
        }
        cfg.ber = false;
        cfg.mapped = cap.mapped;
        cfg.codecMode = cap.codecMode;
        cfg.maxFwdBit = (cap.codecMode == MODE2) ? 280 : 264;
        cfg.startBitPos = cap.start;
        cfg.nbbits = cap.nbbits;
        cfg.nt = cap.nt;
        cfg.residual = cap.residual;
        cfg.peaks = cap.peaks;
        cfg.holes = cap.holes;
        cfg.origOrder = cap.order;
        cfg.baseBits = cap.bits;
        applyTreeMaskByte(cfg.baseBits, cfg.raw, 5, 0x00); // p30 = 0x00
        int n = 0, k = 1, nh = cfg.nt >> 1;
        while (k < nh) { ++n; k <<= 1; }
        cfg.nLenBits = n;
        return cfg;
    }

    void buildRefLsfCtxs(const uint8_t rawRef[15][33], int nSlots, const uint8_t maskRef[11], std::vector<LsfCtx>& outCtxs) {
        outCtxs.resize(nSlots);
        Decoder_State st{};
        initFreshState(st, true);
        std::array<float, L_FRAME48k> rpcm{};
        sdrpp_tcx_probe_mode = 0;
        sdrpp_tcx_tree_cap_cb = nullptr;
        sdrpp_tcx_raw_cap_cb = nullptr;
        sdrpp_tcx_lpd_cap_cb = nullptr;
        for (int s = 0; s < nSlots; ++s) {
            std::memcpy(&st, &cleanPool[0], sizeof(Decoder_State));
            uint8_t fr[33];
            unmaskFrame(rawRef[s], maskRef, fr);
            read_indices_from_djb(&st, fr, 264, 0, 0);
            evs_dec(&st, rpcm.data(), st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
            saveLsfCtx(st, outCtxs[s]);
        }
        // Reset cleanPool pointers were not deleted because we memcpy'd cleanPool[0] WITHOUT destroy!
        // Careful: running full evs_dec touches cldfb inside cleanPool[0] pointers; restore cleanPool[0] cleanly:
        destroy_decoder(&cleanPool[0]);
        initFreshState(cleanPool[0], true);
        // st had the same pointers as cleanPool[0], do NOT destroy_decoder(&st).
    }

    struct RefFeat {
        double gidx = 0.0;
        double lsf[16]{};
        double la = 0.0, lp = 0.0, lg = 0.0, iz = 0.0;
        double igf[12]{};
        double refF[320]{};
        double refN[320]{};
    };

    std::array<uint8_t, 10> plcTieBreak(
        const std::vector<std::array<uint8_t, 10>>& cands,
        const uint8_t rawRef[15][33],
        const uint8_t maskRef[11],
        const uint8_t rawTgt[15][33],
        int nSlots
    ) {
        Decoder_State st{};
        std::memcpy(&st, &cleanPool[0], sizeof(Decoder_State));
        sdrpp_tcx_probe_mode = 0;
        sdrpp_tcx_tree_cap_cb = nullptr;
        sdrpp_tcx_raw_cap_cb = nullptr;
        sdrpp_tcx_lpd_cap_cb = nullptr;

        auto decSeq = [&](const std::array<uint8_t, 10>* tgtOrNull) {
            destroy_decoder(&cleanPool[0]);
            initFreshState(cleanPool[0], true);
            std::memcpy(&st, &cleanPool[0], sizeof(Decoder_State));
            std::vector<float> tgtOut(nSlots * L_FRAME48k, 0.0f);
            std::array<float, L_FRAME48k> dummy{};
            uint8_t zero[33]{};
            uint8_t m11[11]{};
            if (tgtOrNull) std::memcpy(m11, tgtOrNull->data(), 10);
            for (int s = 0; s < nSlots; ++s) {
                uint8_t f0[33];
                unmaskFrame(rawRef[s], maskRef, f0);
                read_indices_from_djb(&st, f0, 264, 0, 0);
                evs_dec(&st, dummy.data(), st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
                if (tgtOrNull) {
                    uint8_t f1[33];
                    unmaskFrame(rawTgt[s], m11, f1);
                    read_indices_from_djb(&st, f1, 264, 0, 0);
                    evs_dec(&st, tgtOut.data() + s * L_FRAME48k, st.bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
                } else {
                    read_indices_from_djb(&st, zero, 0, 0, 0);
                    evs_dec(&st, tgtOut.data() + s * L_FRAME48k, FRAMEMODE_MISSING);
                }
                for (int r = 2; r < 4; ++r) {
                    read_indices_from_djb(&st, zero, 0, 0, 0);
                    evs_dec(&st, dummy.data(), FRAMEMODE_MISSING);
                }
            }
            return tgtOut;
        };

        const auto plc = decSeq(nullptr);
        double bestScore = -1e9;
        auto best = cands[0];
        for (size_t hi = 0; hi < std::min<size_t>(cands.size(), 8); ++hi) {
            const auto pcm = decSeq(&cands[hi]);
            double ssum = 0.0;
            for (int s = 0; s < nSlots; ++s) {
                ssum += corrVec(pcm.data() + s * L_FRAME48k, plc.data() + s * L_FRAME48k, 480);
                ssum += corrVec(pcm.data() + s * L_FRAME48k, plc.data() + s * L_FRAME48k, 960);
            }
            ssum /= double(nSlots);
            if (ssum > bestScore) {
                bestScore = ssum;
                best = cands[hi];
            }
        }
        destroy_decoder(&cleanPool[0]);
        initFreshState(cleanPool[0], true);
        return best;
    }

    void peelMdctExpand(
        const std::vector<std::vector<uint8_t>>& prefixes,
        const uint8_t rawSh[][33],
        const std::vector<RefFeat>* refShOrNull,
        int nSh,
        int bi,
        const uint8_t (*suffs)[11],
        int nSuffs,
        int beamOut,
        std::vector<std::tuple<double, double, std::vector<uint8_t>>>& outCands
    ) {
        const int nPref = static_cast<int>(prefixes.size());
        const int N = nPref * 256;
        const int rem = 11 - bi - 1;
        if (refShOrNull == nullptr && nSh < 2) return;

        std::vector<double> berBad(N, 0.0);
        // Store Q[sf][idx][s][320] flat
        std::vector<std::vector<double>> Qs(nSuffs, std::vector<double>(size_t(N) * nSh * 320, 0.0));

        for (int sf = 0; sf < nSuffs; ++sf) {
            std::vector<double> berSf(N, 0.0);
            parallelFor(N, [&](int tid, int idx) {
                const int pI = idx >> 8;
                const int v = idx & 0xFF;
                uint8_t m11[11]{};
                for (int k = 0; k < bi; ++k) m11[k] = prefixes[pI][k];
                m11[bi] = uint8_t(v);
                for (int k = 0; k < rem; ++k) m11[bi + 1 + k] = suffs[sf][k];

                double* qBase = Qs[sf].data() + (size_t(idx) * nSh) * 320;
                int bcnt = 0;
                uint8_t fr[33];
                for (int s = 0; s < nSh; ++s) {
                    unmaskFrame(rawSh[s], m11, fr);
                    TcxHdrInfo hdr = probeSingleFrame(tid, fr, nullptr);
                    if (hdr.ber) ++bcnt;
                    double* q = qBase + s * 320;
                    for (int i = 0; i < 320; ++i) {
                        q[i] = std::log1p(std::abs(double(hdr.xRaw[i])));
                    }
                }
                berSf[idx] = double(bcnt) / double(nSh);
            });
            for (int idx = 0; idx < N; ++idx) berBad[idx] += berSf[idx];
        }

        std::vector<double> avgS(N, 0.0), invC(N, 0.0), invBoth(N, 0.0), hit(N, 0.0);
        const int nItems = refShOrNull ? nSh : (nSh - 1);
        parallelFor(N, [&](int /*tid*/, int idx) {
            double sAvg = 0.0, sInvC = 0.0, sInvBoth = 0.0, sHit = 0.0;
            double sq[320]{}, mBoth[320]{}, qMasked[320]{}, prevSm[320]{}, prevMasked[320]{}, prevNorm[320]{};
            for (int s = (refShOrNull ? 0 : 1); s < nSh; ++s) {
                const size_t off = (size_t(idx) * nSh + s) * 320;
                const double* q0 = Qs[0].data() + off;
                const size_t offPrev = refShOrNull ? 0 : (size_t(idx) * nSh + (s - 1)) * 320;
                const double* qPrev0 = refShOrNull ? nullptr : (Qs[0].data() + offPrev);

                double csAvg = 0.0;
                for (int sf = 0; sf < nSuffs; ++sf) {
                    smooth3(Qs[sf].data() + off, sq);
                    if (refShOrNull) {
                        csAvg += cosine320((*refShOrNull)[s].refF, sq);
                    } else {
                        smooth3(Qs[sf].data() + offPrev, prevSm);
                        csAvg += cosine320(prevSm, sq);
                    }
                }
                sAvg += csAvg / double(nSuffs);

                double invMask[320];
                for (int i = 0; i < 320; ++i) {
                    bool same = true;
                    const double v0 = q0[i];
                    for (int sf = 1; sf < nSuffs; ++sf) {
                        if (Qs[sf][off + i] != v0) { same = false; break; }
                    }
                    if (!refShOrNull && same) {
                        const double p0v = qPrev0[i];
                        for (int sf = 1; sf < nSuffs; ++sf) {
                            if (Qs[sf][offPrev + i] != p0v) { same = false; break; }
                        }
                    }
                    invMask[i] = same ? 1.0 : 0.0;
                    qMasked[i] = q0[i] * invMask[i];
                }
                smooth3(qMasked, sq);
                if (refShOrNull) {
                    sInvC += cosine320((*refShOrNull)[s].refF, sq);
                } else {
                    for (int i = 0; i < 320; ++i) prevMasked[i] = qPrev0[i] * invMask[i];
                    smooth3(prevMasked, prevSm);
                    sInvC += cosine320(prevSm, sq);
                }

                smooth3(invMask, mBoth);
                smooth3(q0, qMasked);
                for (int i = 0; i < 320; ++i) {
                    if (mBoth[i] <= 0.0) qMasked[i] = 0.0;
                }
                double refMasked[320];
                if (refShOrNull) {
                    for (int i = 0; i < 320; ++i) {
                        refMasked[i] = (mBoth[i] > 0.0) ? (*refShOrNull)[s].refF[i] : 0.0;
                    }
                } else {
                    smooth3(qPrev0, prevSm);
                    for (int i = 0; i < 320; ++i) {
                        refMasked[i] = (mBoth[i] > 0.0) ? prevSm[i] : 0.0;
                    }
                }
                sInvBoth += cosine320(refMasked, qMasked);

                if (refShOrNull) {
                    double dot = 0.0, sumSq = 0.0;
                    for (int i = 0; i < 320; ++i) {
                        dot += (*refShOrNull)[s].refN[i] * sq[i];
                        sumSq += sq[i];
                    }
                    sHit += dot / (sumSq + 1e-12);
                } else {
                    smooth3(qPrev0, prevSm);
                    double n2 = 0.0;
                    for (int i = 0; i < 320; ++i) n2 += prevSm[i] * prevSm[i];
                    const double invP = 1.0 / (std::sqrt(n2) + 1e-12);
                    double dot = 0.0, sumSq = 0.0;
                    for (int i = 0; i < 320; ++i) {
                        prevNorm[i] = prevSm[i] * invP;
                        dot += prevNorm[i] * sq[i];
                        sumSq += sq[i];
                    }
                    sHit += dot / (sumSq + 1e-12);
                }
            }
            avgS[idx] = sAvg / double(nItems);
            invC[idx] = sInvC / double(nItems);
            invBoth[idx] = sInvBoth / double(nItems);
            hit[idx] = sHit / double(nItems);
        });

        std::vector<double> zAvg, zInvC, zInvBoth, zHit;
        zscoreVec(avgS, zAvg);
        zscoreVec(invC, zInvC);
        zscoreVec(invBoth, zInvBoth);
        zscoreVec(hit, zHit);

        outCands.resize(N);
        for (int pI = 0; pI < nPref; ++pI) {
            for (int v = 0; v < 256; ++v) {
                const int idx = (pI << 8) + v;
                const double sc = zAvg[idx] + zInvC[idx] + zInvBoth[idx] + zHit[idx] - 0.3 * (berBad[idx] / double(nSuffs));
                std::vector<uint8_t> path = prefixes[pI];
                path.push_back(uint8_t(v));
                outCands[idx] = {sc, invBoth[idx], std::move(path)};
            }
        }
        std::sort(outCands.begin(), outCands.end(), [](const auto& a, const auto& b) {
            return std::get<0>(a) > std::get<0>(b);
        });
        if (beamOut > 0 && int(outCands.size()) > beamOut) {
            outCands.resize(beamOut);
        }
    }

    bool runStageEAndPickGroup(
        const std::vector<std::vector<uint8_t>>& beam,
        const std::vector<int>& tcxTgtSlots,
        const uint8_t rawTgt[15][33],
        const std::map<std::array<uint8_t, 8>, std::pair<double, double>>& p21Scores,
        std::vector<std::array<uint8_t, 10>>& outBestGroup
    ) {
        outBestGroup.clear();
        std::map<std::array<uint8_t, 5>, std::vector<std::array<uint8_t, 3>>, Pref5Cmp> groups;
        for (const auto& path : beam) {
            if (path.size() < 8) continue;
            std::array<uint8_t, 5> p5{};
            std::copy_n(path.begin(), 5, p5.begin());
            groups[p5].push_back({path[5], path[6], path[7]});
        }

        auto runStageE = [&](bool skipP30Touched) {
            std::vector<std::array<uint8_t, 10>> hits;
            for (const auto& kv : groups) {
                if (timedOut()) break;
                const auto& pref5 = kv.first;
                const auto& triples = kv.second;

                std::vector<AcFrameCfg> cfgs;
                for (int sIdx : tcxTgtSlots) {
                    AcFrameCfg cfg = prepareTreeCfg(0, sIdx, rawTgt[sIdx], pref5.data());
                    if (!cfg.ber) cfgs.push_back(std::move(cfg));
                }
                if (cfgs.empty()) continue;
                std::sort(cfgs.begin(), cfgs.end(), [](const AcFrameCfg& a, const AcFrameCfg& b) {
                    if (a.mapped != b.mapped) return !a.mapped;
                    if (a.startBitPos != b.startBitPos) return a.startBitPos < b.startBitPos;
                    return a.slot < b.slot;
                });

                std::vector<std::vector<std::array<uint8_t, 5>>> perTriHits(triples.size());
                parallelFor(int(triples.size()), [&](int /*tid*/, int ti) {
                    if (timedOut()) return;
                    searchTreeTriples(cfgs, {triples[ti]}, skipP30Touched, deadline, perTriHits[ti]);
                });
                for (const auto& hv : perTriHits) {
                    for (const auto& tail5 : hv) {
                        std::array<uint8_t, 10> full{};
                        std::copy_n(pref5.begin(), 5, full.begin());
                        std::copy_n(tail5.begin(), 5, full.begin() + 5);
                        hits.push_back(full);
                    }
                }
            }
            return hits;
        };

        std::vector<std::array<uint8_t, 10>> rawHits = runStageE(false);
        if (rawHits.empty() && !timedOut()) {
            rawHits = runStageE(true);
        }
        if (rawHits.empty()) return false;

        std::sort(rawHits.begin(), rawHits.end(), Mask10Cmp{});
        rawHits.erase(std::unique(rawHits.begin(), rawHits.end()), rawHits.end());

        std::sort(rawHits.begin(), rawHits.end(), [&](const auto& a, const auto& b) {
            std::array<uint8_t, 8> ka{}, kb{};
            std::copy_n(a.begin(), 8, ka.begin());
            std::copy_n(b.begin(), 8, kb.begin());
            auto ita = p21Scores.find(ka);
            auto itb = p21Scores.find(kb);
            std::pair<double, double> sa = (ita != p21Scores.end()) ? ita->second : std::make_pair(-1e9, -1e9);
            std::pair<double, double> sb = (itb != p21Scores.end()) ? itb->second : std::make_pair(-1e9, -1e9);
            return sa > sb;
        });

        std::array<uint8_t, 8> bestPref8{};
        std::copy_n(rawHits[0].begin(), 8, bestPref8.begin());
        for (const auto& h : rawHits) {
            if (std::memcmp(h.data(), bestPref8.data(), 8) == 0) {
                outBestGroup.push_back(h);
            }
        }
        return !outBestGroup.empty();
    }

    bool solveOneRole8Bytes(
        const uint8_t rawRef[15][33],
        const uint8_t maskRef[11],
        const uint8_t rawTgt[15][33],
        int nSlots,
        const uint8_t* known5OrNull,
        uint8_t outMask10[10],
        std::vector<uint8_t>& outP0Class
    ) {
        outP0Class.clear();
        std::vector<int> tcxTgtSlots, sharedAll;
        std::vector<TcxHdrInfo> refAll(nSlots);
        for (int s = 0; s < nSlots; ++s) {
            if (isTcx20Hdr(rawTgt[s][0])) tcxTgtSlots.push_back(s);
            uint8_t fr[33];
            unmaskFrame(rawRef[s], maskRef, fr);
            refAll[s] = probeSingleFrame(0, fr, nullptr);
            if (isTcx20Hdr(rawTgt[s][0]) && isTcx20Hdr(rawRef[s][0]) && refAll[s].valid) {
                sharedAll.push_back(s);
            }
        }
        if (tcxTgtSlots.empty()) return false;
        const std::vector<int> sharedSlots = pickSubSlots(sharedAll.empty() ? tcxTgtSlots : sharedAll, 6);
        const int nSh = static_cast<int>(sharedSlots.size());
        uint8_t rawSh[15][33]{};
        std::vector<RefFeat> refSh(nSh);
        for (int i = 0; i < nSh; ++i) {
            const int s = sharedSlots[i];
            std::memcpy(rawSh[i], rawTgt[s], 33);
            const auto& r = refAll[s];
            refSh[i].gidx = double(r.tcxGainIdx);
            for (int k = 0; k < 16; ++k) refSh[i].lsf[k] = double(r.lsf[k]);
            refSh[i].la = double(r.ltpActive);
            refSh[i].lp = double(r.ltpPitch);
            refSh[i].lg = double(r.ltpGain);
            refSh[i].iz = double(r.igfAllZero);
            for (int k = 0; k < 12; ++k) refSh[i].igf[k] = double(r.igfCurr[k]);
            double rawLog[320]{};
            for (int k = 0; k < 320; ++k) rawLog[k] = std::log1p(std::abs(double(r.xRaw[k])));
            smooth3(rawLog, refSh[i].refF);
            double norm2 = 0.0;
            for (int k = 0; k < 320; ++k) norm2 += refSh[i].refF[k] * refSh[i].refF[k];
            const double invN = 1.0 / (std::sqrt(norm2) + 1e-12);
            for (int k = 0; k < 320; ++k) refSh[i].refN[k] = refSh[i].refF[k] * invN;
        }

        std::map<uint8_t, std::vector<uint8_t>> p0ClassMap;
        std::vector<std::vector<uint8_t>> beam;
        int startBi = 0;

        if (known5OrNull) {
            std::vector<uint8_t> pref(known5OrNull, known5OrNull + 5);
            p0ClassMap[pref[0]] = {pref[0]};
            beam.push_back(std::move(pref));
            startBi = 5;
        } else {
            // Stage A: Partition 256 p0 into (last_core, overlap_mode, tcx_gain_idx) equivalence classes
            std::vector<int> lcCnt(256, 0);
            struct Sig {
                std::vector<int16_t> lc, om, gi;
                bool operator<(const Sig& o) const {
                    return std::tie(lc, om, gi) < std::tie(o.lc, o.om, o.gi);
                }
            };
            std::vector<Sig> sigs256(256);
            std::vector<double> dlsf256(256, 0.0), gd256(256, 0.0);

            parallelFor(256, [&](int tid, int p0) {
                uint8_t m11[11]{};
                m11[0] = uint8_t(p0);
                sigs256[p0].lc.resize(nSh);
                sigs256[p0].om.resize(nSh);
                sigs256[p0].gi.resize(nSh);
                int lc1 = 0;
                double dlsfSum = 0.0, gdSum = 0.0;
                uint8_t fr[33];
                for (int i = 0; i < nSh; ++i) {
                    unmaskFrame(rawSh[i], m11, fr);
                    TcxHdrInfo h = probeSingleFrame(tid, fr, nullptr);
                    sigs256[p0].lc[i] = h.lastCore;
                    sigs256[p0].om[i] = h.overlapMode;
                    sigs256[p0].gi[i] = h.tcxGainIdx;
                    if (h.lastCore == 1) ++lc1;
                    gdSum += std::abs(double(h.tcxGainIdx) - refSh[i].gidx);
                    double l2 = 0.0;
                    for (int k = 0; k < 16; ++k) {
                        double d = double(h.lsf[k]) - refSh[i].lsf[k];
                        l2 += d * d;
                    }
                    dlsfSum += std::sqrt(l2);
                }
                lcCnt[p0] = lc1;
                dlsf256[p0] = dlsfSum / double(nSh);
                gd256[p0] = gdSum / double(nSh);
            });

            const int maxLc = *std::max_element(lcCnt.begin(), lcCnt.end());
            std::map<Sig, std::vector<uint8_t>> groups;
            for (int p0 = 0; p0 < 256; ++p0) {
                if (lcCnt[p0] == maxLc) {
                    groups[sigs256[p0]].push_back(uint8_t(p0));
                }
            }
            struct ClsRep { double gd, dlsf; uint8_t rep; std::vector<uint8_t> plist; };
            std::vector<ClsRep> repsVec;
            for (auto& kv : groups) {
                uint8_t bestP0 = kv.second[0];
                double bestD = dlsf256[bestP0];
                for (uint8_t p0 : kv.second) {
                    if (dlsf256[p0] < bestD) { bestD = dlsf256[p0]; bestP0 = p0; }
                }
                repsVec.push_back({gd256[bestP0], bestD, bestP0, std::move(kv.second)});
            }
            std::sort(repsVec.begin(), repsVec.end(), [](const ClsRep& a, const ClsRep& b) {
                return std::tie(a.gd, a.dlsf) < std::tie(b.gd, b.dlsf);
            });
            if (repsVec.size() > 6) repsVec.resize(6);

            std::vector<uint8_t> reps;
            for (auto& cr : repsVec) {
                reps.push_back(cr.rep);
                p0ClassMap[cr.rep] = std::move(cr.plist);
            }

            if (timedOut()) return false;

            // Stage B: reps x 256 p6 (holding p3 = 0x00)
            const int Nb = int(reps.size()) * 256;
            std::vector<double> laS(Nb, 0.0), lpS(Nb, 0.0), lgS(Nb, 0.0), igS(Nb, 0.0);
            for (int sf = 0; sf < 2; ++sf) {
                std::vector<double> tLa(Nb, 0.0), tLp(Nb, 0.0), tLg(Nb, 0.0), tIg(Nb, 0.0);
                parallelFor(Nb, [&](int tid, int idx) {
                    const uint8_t rp = reps[idx >> 8];
                    const uint8_t p6 = uint8_t(idx & 0xFF);
                    uint8_t m11[11]{};
                    m11[0] = rp; m11[1] = 0x00; m11[2] = p6;
                    std::memcpy(m11 + 3, kSuffs2[sf], 8);
                    double la = 0, lp = 0, lg = 0, ig = 0;
                    uint8_t fr[33];
                    for (int s = 0; s < nSh; ++s) {
                        unmaskFrame(rawSh[s], m11, fr);
                        TcxHdrInfo h = probeSingleFrame(tid, fr, nullptr);
                        if (double(h.ltpActive) == refSh[s].la) la += 1.0;
                        if (h.ltpActive > 0 && refSh[s].la > 0) {
                            lp += std::min(std::abs(double(h.ltpPitch) - refSh[s].lp) / (refSh[s].lp + 1.0), 0.5);
                        } else {
                            lp += 0.25;
                        }
                        lg += std::abs(double(h.ltpGain) - refSh[s].lg);
                        double i2 = 0.0;
                        for (int k = 0; k < 12; ++k) {
                            double d = double(h.igfCurr[k]) - refSh[s].igf[k];
                            i2 += d * d;
                        }
                        ig += std::sqrt(i2);
                    }
                    tLa[idx] = la / nSh; tLp[idx] = lp / nSh; tLg[idx] = lg / nSh; tIg[idx] = ig / nSh;
                });
                for (int i = 0; i < Nb; ++i) {
                    laS[i] += tLa[i]; lpS[i] += tLp[i]; lgS[i] += tLg[i]; igS[i] += tIg[i];
                }
            }
            std::vector<double> zLa, zLp, zLg, zIg;
            zscoreVec(laS, zLa); zscoreVec(lpS, zLp); zscoreVec(lgS, zLg); zscoreVec(igS, zIg);
            std::vector<int> ob(Nb);
            std::iota(ob.begin(), ob.end(), 0);
            std::vector<double> sb(Nb);
            for (int i = 0; i < Nb; ++i) sb[i] = 0.8 * zLa[i] - 1.0 * zLp[i] - 0.8 * zLg[i] - 1.5 * zIg[i];
            std::sort(ob.begin(), ob.end(), [&](int a, int b) { return sb[a] > sb[b]; });

            constexpr int kB6 = 10;
            std::vector<std::vector<uint8_t>> beamP6;
            for (int i = 0; i < std::min(kB6, Nb); ++i) {
                const int idx = ob[i];
                beamP6.push_back({reps[idx >> 8], 0x00, uint8_t(idx & 0xFF)});
            }

            if (timedOut()) return false;

            // Stage C: beam_p6 x 256 p9
            const int Nc = int(beamP6.size()) * 256;
            std::vector<double> izS(Nc, 0.0), igC(Nc, 0.0), blkC(Nc, 0.0), mcC(Nc, 0.0);
            std::vector<std::vector<double>> qSf0(size_t(Nc) * nSh, std::vector<double>(320, 0.0));
            std::vector<std::vector<double>> qSf1(size_t(Nc) * nSh, std::vector<double>(320, 0.0));
            for (int sf = 0; sf < 2; ++sf) {
                std::vector<double> tIz(Nc, 0.0), tIg(Nc, 0.0), tBlk(Nc, 0.0);
                parallelFor(Nc, [&](int tid, int idx) {
                    const auto& pref = beamP6[idx >> 8];
                    const uint8_t p9 = uint8_t(idx & 0xFF);
                    uint8_t m11[11]{};
                    m11[0] = pref[0]; m11[1] = pref[1]; m11[2] = pref[2]; m11[3] = p9;
                    std::memcpy(m11 + 4, kSuffs2[sf], 7);
                    double iz = 0, ig = 0, blk = 0;
                    uint8_t fr[33];
                    for (int s = 0; s < nSh; ++s) {
                        unmaskFrame(rawSh[s], m11, fr);
                        TcxHdrInfo h = probeSingleFrame(tid, fr, nullptr);
                        if (h.blockStart < 68 || h.blockStart > 128 || h.lastnz > h.nt) blk += 1.0;
                        if (double(h.igfAllZero) == refSh[s].iz) iz += 1.0;
                        double i2 = 0.0;
                        for (int k = 0; k < 12; ++k) {
                            double d = double(h.igfCurr[k]) - refSh[s].igf[k];
                            i2 += d * d;
                        }
                        ig += std::sqrt(i2);
                        auto& qdst = (sf == 0 ? qSf0 : qSf1)[size_t(idx) * nSh + s];
                        for (int k = 0; k < 320; ++k) qdst[k] = std::log1p(std::abs(double(h.xRaw[k])));
                    }
                    tIz[idx] = iz / nSh; tIg[idx] = ig / nSh; tBlk[idx] = blk / nSh;
                });
                for (int i = 0; i < Nc; ++i) {
                    izS[i] += tIz[i]; igC[i] += tIg[i]; blkC[i] += tBlk[i];
                }
            }
            parallelFor(Nc, [&](int /*tid*/, int idx) {
                double msum = 0.0;
                double invMask[320]{}, mBoth[320]{}, smQ[320]{}, refM[320]{};
                for (int s = 0; s < nSh; ++s) {
                    const auto& a = qSf0[size_t(idx) * nSh + s];
                    const auto& b = qSf1[size_t(idx) * nSh + s];
                    for (int k = 0; k < 320; ++k) invMask[k] = (a[k] == b[k]) ? 1.0 : 0.0;
                    smooth3(invMask, mBoth);
                    smooth3(a.data(), smQ);
                    for (int k = 0; k < 320; ++k) {
                        if (mBoth[k] <= 0.0) { smQ[k] = 0.0; refM[k] = 0.0; }
                        else { refM[k] = refSh[s].refF[k]; }
                    }
                    msum += cosine320(refM, smQ);
                }
                mcC[idx] = msum / nSh;
            });
            std::vector<double> zIz, zIgC, zMcC;
            zscoreVec(izS, zIz); zscoreVec(igC, zIgC); zscoreVec(mcC, zMcC);
            std::vector<int> oc(Nc);
            std::iota(oc.begin(), oc.end(), 0);
            std::vector<double> sc(Nc);
            for (int i = 0; i < Nc; ++i) sc[i] = 0.6 * zIz[i] - 1.8 * zIgC[i] + 0.8 * zMcC[i] - 2.0 * (blkC[i] * 0.5);
            std::sort(oc.begin(), oc.end(), [&](int a, int b) { return sc[a] > sc[b]; });

            constexpr int kB9 = 8;
            beam.clear();
            for (int i = 0; i < std::min(kB9, Nc); ++i) {
                const int idx = oc[i];
                auto path = beamP6[idx >> 8];
                path.push_back(uint8_t(idx & 0xFF));
                beam.push_back(std::move(path));
            }
            startBi = 4;
        }

        // Stage D: p12 -> p15 -> p18 -> p21 MDCT peeling
        struct PeelSpec { int bi, bw, nSuffs; const uint8_t (*suffs)[11]; };
        const PeelSpec specs[4] = {
            {4, 6, 2, kSuffs2},
            {5, 4, 2, kSuffs2},
            {6, 4, 4, kSuffs4},
            {7, 8, 4, kSuffs4},
        };
        std::map<std::array<uint8_t, 8>, std::pair<double, double>> p21Scores;
        for (const auto& sp : specs) {
            if (timedOut()) return false;
            if (sp.bi < startBi) continue;
            std::vector<std::tuple<double, double, std::vector<uint8_t>>> cands;
            peelMdctExpand(beam, rawSh, &refSh, nSh, sp.bi, sp.suffs, sp.nSuffs, sp.bw, cands);
            beam.clear();
            for (auto& c : cands) {
                if (sp.bi == 7 && std::get<2>(c).size() == 8) {
                    std::array<uint8_t, 8> key{};
                    std::copy_n(std::get<2>(c).begin(), 8, key.begin());
                    p21Scores[key] = {std::get<0>(c), std::get<1>(c)};
                }
                beam.push_back(std::move(std::get<2>(c)));
            }
        }

        // Stage E: (p24, p27) Exact Canonical ACcontextMapping Search across ALL TCX20 slots
        std::vector<std::array<uint8_t, 10>> bestGroup;
        if (!runStageEAndPickGroup(beam, tcxTgtSlots, rawTgt, p21Scores, bestGroup)) {
            return false;
        }

        std::array<uint8_t, 10> winner{};
        if (bestGroup.size() == 1 || timedOut()) {
            winner = bestGroup[0];
        } else {
            winner = plcTieBreak(bestGroup, rawRef, maskRef, rawTgt, nSlots);
        }
        std::memcpy(outMask10, winner.data(), 10);
        auto itCls = p0ClassMap.find(winner[0]);
        if (itCls != p0ClassMap.end()) {
            outP0Class = itCls->second;
        } else {
            outP0Class = {winner[0]};
        }
        return true;
    }

    bool solveRole0Blind(
        const uint8_t rawTgt[15][33],
        int nSlots,
        uint8_t outMask10[10],
        std::vector<uint8_t>& outP0Class
    ) {
        outP0Class.clear();
        std::vector<int> tcxSlots;
        for (int s = 0; s < nSlots; ++s) {
            if (isTcx20Hdr(rawTgt[s][0])) tcxSlots.push_back(s);
        }
        if (tcxSlots.size() < 3) return false;

        const std::vector<int> shSlots = pickContigSlots(tcxSlots, 7);
        const int nSh = static_cast<int>(shSlots.size());
        const int nPairs = nSh - 1;
        uint8_t rawSh[15][33]{};
        for (int i = 0; i < nSh; ++i) std::memcpy(rawSh[i], rawTgt[shSlots[i]], 33);

        std::map<uint8_t, std::vector<uint8_t>> p0ClassMap;
        // Stage A: Partition 256 p0 into (last_core, overlap_mode, tcx_gain_idx) classes scored by slot-to-slot continuity
        std::vector<int> lcCnt(256, 0);
        struct Sig {
            std::vector<int16_t> lc, om, gi;
            bool operator<(const Sig& o) const { return std::tie(lc, om, gi) < std::tie(o.lc, o.om, o.gi); }
        };
        std::vector<Sig> sigs256(256);
        std::vector<double> dlsf256(256, 0.0), gd256(256, 0.0);
        std::vector<int> ber256(256, 0);

        parallelFor(256, [&](int tid, int p0) {
            uint8_t m11[11]{};
            m11[0] = uint8_t(p0);
            sigs256[p0].lc.resize(nSh);
            sigs256[p0].om.resize(nSh);
            sigs256[p0].gi.resize(nSh);
            std::vector<TcxHdrInfo> hs(nSh);
            int lc1 = 0, bcnt = 0;
            uint8_t fr[33];
            for (int i = 0; i < nSh; ++i) {
                unmaskFrame(rawSh[i], m11, fr);
                hs[i] = probeSingleFrame(tid, fr, nullptr);
                sigs256[p0].lc[i] = hs[i].lastCore;
                sigs256[p0].om[i] = hs[i].overlapMode;
                sigs256[p0].gi[i] = hs[i].tcxGainIdx;
                if (hs[i].lastCore == 1) ++lc1;
                if (hs[i].ber || !hs[i].valid) ++bcnt;
            }
            double dlsfSum = 0.0, gdSum = 0.0;
            for (int i = 1; i < nSh; ++i) {
                gdSum += std::abs(double(hs[i].tcxGainIdx) - double(hs[i - 1].tcxGainIdx));
                double l2 = 0.0;
                for (int k = 0; k < 16; ++k) {
                    double d = double(hs[i].lsf[k]) - double(hs[i - 1].lsf[k]);
                    l2 += d * d;
                }
                dlsfSum += std::sqrt(l2);
            }
            lcCnt[p0] = lc1;
            ber256[p0] = bcnt;
            dlsf256[p0] = dlsfSum / double(nPairs);
            gd256[p0] = gdSum / double(nPairs);
        });

        const int maxLc = *std::max_element(lcCnt.begin(), lcCnt.end());
        std::map<Sig, std::vector<uint8_t>> groups;
        for (int p0 = 0; p0 < 256; ++p0) {
            if (lcCnt[p0] == maxLc) groups[sigs256[p0]].push_back(uint8_t(p0));
        }

        struct ClsRep {
            int ber;
            double gd, dlsf;
            uint8_t rep;
            std::vector<uint8_t> plist;
        };
        std::vector<ClsRep> repsVec;
        for (auto& kv : groups) {
            auto& plist = kv.second;
            uint8_t bestP0 = plist[0];
            for (uint8_t p0 : plist) {
                if (std::tie(ber256[p0], gd256[p0], dlsf256[p0]) < std::tie(ber256[bestP0], gd256[bestP0], dlsf256[bestP0])) {
                    bestP0 = p0;
                }
            }
            repsVec.push_back({ber256[bestP0], gd256[bestP0], dlsf256[bestP0], bestP0, std::move(plist)});
        }
        std::sort(repsVec.begin(), repsVec.end(), [](const ClsRep& a, const ClsRep& b) {
            return std::tie(a.ber, a.gd, a.dlsf) < std::tie(b.ber, b.gd, b.dlsf);
        });
        if (repsVec.size() > 6) repsVec.resize(6);

        std::vector<uint8_t> reps;
        for (auto& cr : repsVec) {
            reps.push_back(cr.rep);
            p0ClassMap[cr.rep] = std::move(cr.plist);
        }
        if (reps.empty() || timedOut()) return false;

        // Helper: collapse-proof IGF continuity + spectral smoothness across shSlots
        auto scoreIgfSelf = [nSh, nPairs](const std::vector<TcxHdrInfo>& hs, double& outIgDiff, double& outIgSmooth) {
            auto igfNorm = [](const TcxHdrInfo& h) {
                double n2 = 0.0;
                for (int k = 0; k < 12; ++k) n2 += double(h.igfCurr[k]) * double(h.igfCurr[k]);
                return std::sqrt(n2);
            };
            double smSum = 0.0;
            for (int s = 0; s < nSh; ++s) {
                const double ns = igfNorm(hs[s]);
                if (hs[s].igfAllZero || ns <= 1.0) {
                    smSum += 0.70;
                } else {
                    double d1 = 0.0, mag = 0.0;
                    for (int k = 0; k < 12; ++k) {
                        mag += std::abs(double(hs[s].igfCurr[k]));
                        if (k > 0) d1 += std::abs(double(hs[s].igfCurr[k]) - double(hs[s].igfCurr[k - 1]));
                    }
                    smSum += (d1 / 11.0) / (mag / 12.0 + 1.0);
                }
            }
            outIgSmooth = smSum / double(nSh);

            double diffSum = 0.0;
            for (int s = 1; s < nSh; ++s) {
                const double na = igfNorm(hs[s - 1]);
                const double nb = igfNorm(hs[s]);
                if (hs[s - 1].igfAllZero || hs[s].igfAllZero || na <= 1.0 || nb <= 1.0) {
                    diffSum += 0.70;
                } else {
                    double d2 = 0.0;
                    for (int k = 0; k < 12; ++k) {
                        double d = double(hs[s].igfCurr[k]) - double(hs[s - 1].igfCurr[k]);
                        d2 += d * d;
                    }
                    diffSum += std::sqrt(d2) / (0.5 * (na + nb) + 1.0);
                }
            }
            outIgDiff = diffSum / double(nPairs);
        };

        // Stage B: reps x 256 p6 scored without degenerate zero collapse
        const int Nb = int(reps.size()) * 256;
        std::vector<double> lpS(Nb, 0.0), lgS(Nb, 0.0), igS(Nb, 0.0), igSmB(Nb, 0.0), blkB(Nb, 0.0), berB(Nb, 0.0);
        for (int sf = 0; sf < 2; ++sf) {
            std::vector<double> tLp(Nb, 0.0), tLg(Nb, 0.0), tIg(Nb, 0.0), tIgSm(Nb, 0.0), tBlk(Nb, 0.0), tBer(Nb, 0.0);
            parallelFor(Nb, [&](int tid, int idx) {
                const uint8_t rp = reps[idx >> 8];
                const uint8_t p6 = uint8_t(idx & 0xFF);
                uint8_t m11[11]{};
                m11[0] = rp; m11[1] = 0x00; m11[2] = p6;
                std::memcpy(m11 + 3, kSuffs2[sf], 8);
                std::vector<TcxHdrInfo> hs(nSh);
                double blk = 0.0, ber = 0.0;
                uint8_t fr[33];
                for (int s = 0; s < nSh; ++s) {
                    unmaskFrame(rawSh[s], m11, fr);
                    hs[s] = probeSingleFrame(tid, fr, nullptr);
                    if (hs[s].ber || !hs[s].valid) ber += 1.0;
                    if (hs[s].blockStart < 68 || hs[s].blockStart > 128 || hs[s].lastnz > hs[s].nt) blk += 1.0;
                }
                double lp = 0.0, lg = 0.0;
                for (int s = 1; s < nSh; ++s) {
                    if (hs[s].ltpActive > 0 && hs[s - 1].ltpActive > 0) {
                        lp += std::min(std::abs(double(hs[s].ltpPitch) - double(hs[s - 1].ltpPitch)) / (double(hs[s - 1].ltpPitch) + 1.0), 0.5);
                        lg += std::abs(double(hs[s].ltpGain) - double(hs[s - 1].ltpGain));
                    } else {
                        lp += 0.25;
                        lg += 0.35;
                    }
                }
                double igD = 0.0, igSm = 0.0;
                scoreIgfSelf(hs, igD, igSm);
                tLp[idx] = lp / nPairs; tLg[idx] = lg / nPairs;
                tIg[idx] = igD; tIgSm[idx] = igSm;
                tBlk[idx] = blk / nSh; tBer[idx] = ber / nSh;
            });
            for (int i = 0; i < Nb; ++i) {
                lpS[i] += tLp[i]; lgS[i] += tLg[i]; igS[i] += tIg[i]; igSmB[i] += tIgSm[i]; blkB[i] += tBlk[i]; berB[i] += tBer[i];
            }
        }
        std::vector<double> zLp, zLg, zIg, zIgSmB;
        zscoreVec(lpS, zLp); zscoreVec(lgS, zLg); zscoreVec(igS, zIg); zscoreVec(igSmB, zIgSmB);
        std::vector<int> ob(Nb);
        std::iota(ob.begin(), ob.end(), 0);
        std::vector<double> sb(Nb);
        for (int i = 0; i < Nb; ++i) {
            sb[i] = -1.0 * zLp[i] - 0.8 * zLg[i] - 1.4 * zIg[i] - 0.8 * zIgSmB[i];
        }
        std::sort(ob.begin(), ob.end(), [&](int a, int b) { return sb[a] > sb[b]; });

        constexpr int kB6 = 20;
        std::vector<std::vector<uint8_t>> beamP6;
        for (int i = 0; i < std::min(kB6, Nb); ++i) {
            const int idx = ob[i];
            beamP6.push_back({reps[idx >> 8], 0x00, uint8_t(idx & 0xFF)});
        }
        if (timedOut()) return false;

        // Stage C: beam_p6 x 256 p9
        const int Nc = int(beamP6.size()) * 256;
        std::vector<double> igC(Nc, 0.0), igSmC(Nc, 0.0), blkC(Nc, 0.0), berC(Nc, 0.0), mcC(Nc, 0.0), tiltC(Nc, 0.0);
        std::vector<std::vector<double>> qSf0(size_t(Nc) * nSh, std::vector<double>(320, 0.0));
        std::vector<std::vector<double>> qSf1(size_t(Nc) * nSh, std::vector<double>(320, 0.0));
        for (int sf = 0; sf < 2; ++sf) {
            std::vector<double> tIg(Nc, 0.0), tIgSm(Nc, 0.0), tBlk(Nc, 0.0), tBer(Nc, 0.0), tTilt(Nc, 0.0);
            parallelFor(Nc, [&](int tid, int idx) {
                const auto& pref = beamP6[idx >> 8];
                const uint8_t p9 = uint8_t(idx & 0xFF);
                uint8_t m11[11]{};
                m11[0] = pref[0]; m11[1] = pref[1]; m11[2] = pref[2]; m11[3] = p9;
                std::memcpy(m11 + 4, kSuffs2[sf], 7);
                std::vector<TcxHdrInfo> hs(nSh);
                double blk = 0.0, ber = 0.0, tilt = 0.0;
                uint8_t fr[33];
                for (int s = 0; s < nSh; ++s) {
                    unmaskFrame(rawSh[s], m11, fr);
                    hs[s] = probeSingleFrame(tid, fr, nullptr);
                    if (hs[s].ber || !hs[s].valid) ber += 1.0;
                    if (hs[s].blockStart < 68 || hs[s].blockStart > 128 || hs[s].lastnz > hs[s].nt) blk += 1.0;
                    auto& qdst = (sf == 0 ? qSf0 : qSf1)[size_t(idx) * nSh + s];
                    double lowSum = 0.0, hiSum = 0.0;
                    for (int k = 0; k < 320; ++k) {
                        const double lv = std::log1p(std::abs(double(hs[s].xRaw[k])));
                        qdst[k] = lv;
                        if (k < 96) lowSum += lv;
                        else if (k >= 192) hiSum += lv;
                    }
                    tilt += (lowSum / 96.0) - (hiSum / 128.0);
                }
                double igD = 0.0, igSm = 0.0;
                scoreIgfSelf(hs, igD, igSm);
                tIg[idx] = igD; tIgSm[idx] = igSm;
                tBlk[idx] = blk / nSh; tBer[idx] = ber / nSh; tTilt[idx] = tilt / nSh;
            });
            for (int i = 0; i < Nc; ++i) {
                igC[i] += tIg[i]; igSmC[i] += tIgSm[i]; blkC[i] += tBlk[i]; berC[i] += tBer[i]; tiltC[i] += tTilt[i];
            }
        }
        parallelFor(Nc, [&](int /*tid*/, int idx) {
            double msum = 0.0;
            double invMask[320]{}, mBoth[320]{}, smA[320]{}, smB[320]{};
            for (int s = 1; s < nSh; ++s) {
                const auto& a0 = qSf0[size_t(idx) * nSh + (s - 1)];
                const auto& a1 = qSf1[size_t(idx) * nSh + (s - 1)];
                const auto& b0 = qSf0[size_t(idx) * nSh + s];
                const auto& b1 = qSf1[size_t(idx) * nSh + s];
                for (int k = 0; k < 320; ++k) invMask[k] = (a0[k] == a1[k] && b0[k] == b1[k]) ? 1.0 : 0.0;
                smooth3(invMask, mBoth);
                smooth3(a0.data(), smA);
                smooth3(b0.data(), smB);
                for (int k = 0; k < 320; ++k) {
                    if (mBoth[k] <= 0.0) { smA[k] = 0.0; smB[k] = 0.0; }
                }
                msum += cosine320(smA, smB);
            }
            mcC[idx] = msum / nPairs;
        });
        std::vector<double> zIgC, zIgSmC, zMcC, zTilt;
        zscoreVec(igC, zIgC); zscoreVec(igSmC, zIgSmC); zscoreVec(mcC, zMcC); zscoreVec(tiltC, zTilt);
        std::vector<int> oc(Nc);
        std::iota(oc.begin(), oc.end(), 0);
        std::vector<double> sc(Nc);
        for (int i = 0; i < Nc; ++i) {
            sc[i] = -1.2 * zIgC[i] - 0.8 * zIgSmC[i] + 1.2 * zMcC[i] + 0.8 * zTilt[i]
                  - 2.5 * (blkC[i] * 0.5) - 3.0 * (berC[i] * 0.5);
        }
        std::sort(oc.begin(), oc.end(), [&](int a, int b) { return sc[a] > sc[b]; });

        constexpr int kB9 = 10;
        std::vector<std::vector<uint8_t>> beam;
        for (int i = 0; i < std::min(kB9, Nc); ++i) {
            const int idx = oc[i];
            auto path = beamP6[idx >> 8];
            path.push_back(uint8_t(idx & 0xFF));
            beam.push_back(std::move(path));
        }

        // Stage D: p12 -> p15 -> p18 -> p21 self-consistent MDCT peeling
        struct PeelSpec { int bi, bw, nSuffs; const uint8_t (*suffs)[11]; };
        const PeelSpec specs[4] = {
            {4, 8, 2, kSuffs2},
            {5, 8, 2, kSuffs2},
            {6, 8, 4, kSuffs4},
            {7, 12, 4, kSuffs4},
        };
        std::map<std::array<uint8_t, 8>, std::pair<double, double>> p21Scores;
        for (const auto& sp : specs) {
            if (timedOut()) return false;
            std::vector<std::tuple<double, double, std::vector<uint8_t>>> cands;
            peelMdctExpand(beam, rawSh, nullptr, nSh, sp.bi, sp.suffs, sp.nSuffs, sp.bw, cands);
            beam.clear();
            for (auto& c : cands) {
                if (sp.bi == 7 && std::get<2>(c).size() == 8) {
                    std::array<uint8_t, 8> key{};
                    std::copy_n(std::get<2>(c).begin(), 8, key.begin());
                    p21Scores[key] = {std::get<0>(c), std::get<1>(c)};
                }
                beam.push_back(std::move(std::get<2>(c)));
            }
        }

        // Stage E: Exact canonical ACcontextMapping tree search on Role 0 TCX20 slots
        std::vector<std::array<uint8_t, 10>> bestGroup;
        if (!runStageEAndPickGroup(beam, tcxSlots, rawTgt, p21Scores, bestGroup)) {
            return false;
        }
        const std::array<uint8_t, 10> winner = bestGroup[0];
        std::memcpy(outMask10, winner.data(), 10);
        auto itCls = p0ClassMap.find(winner[0]);
        outP0Class = (itCls != p0ClassMap.end()) ? itCls->second : std::vector<uint8_t>{winner[0]};
        return true;
    }

    // Fast real-time Stage F polish: find best (p0 in p0Class, p3 in 0..255) against Role r-1 & Role 0
    void polishP0P3(
        const uint8_t rawRoles[4][15][33],
        int nSlots,
        int rTgt,
        const std::vector<uint8_t>& p0Class,
        const uint8_t masks[4][11],
        uint8_t outMask[11]
    ) {
        if (timedOut()) return;
        std::vector<int> tcxAll;
        for (int s = 0; s < nSlots; ++s) {
            if (isTcx20Hdr(rawRoles[rTgt][s][0])) tcxAll.push_back(s);
        }
        if (tcxAll.empty() || p0Class.empty()) return;
        const std::vector<int> evalSlots = pickSubSlots(tcxAll, 6);
        const int nEval = static_cast<int>(evalSlots.size());

        std::vector<LsfCtx> prevCtxs;
        buildRefLsfCtxs(rawRoles[rTgt - 1], nSlots, masks[rTgt - 1], prevCtxs);

        // Compute target log spectra of Role r-1 (and Role 0 on next slot if rTgt==3)
        std::vector<LsfLogSpectrum::Values> envPrev(nEval), envR0(nEval);
        std::vector<std::array<float, 16>> lsfPrev(nEval), lsfR0(nEval);
        std::vector<bool> okPrev(nEval, false), okR0(nEval, false);
        const auto& spec = sharedLogSpec();
        for (int i = 0; i < nEval; ++i) {
            const int s = evalSlots[i];
            uint8_t fp[33];
            unmaskFrame(rawRoles[rTgt - 1][s], masks[rTgt - 1], fp);
            TcxHdrInfo hp = probeSingleFrame(0, fp, nullptr);
            if (hp.valid && isTcx20Hdr(rawRoles[rTgt - 1][s][0])) {
                okPrev[i] = true;
                envPrev[i] = spec.compute(hp.lsf);
                std::copy_n(hp.lsf, 16, lsfPrev[i].begin());
            }
            const int sr0 = (rTgt == 3 && s + 1 < nSlots) ? (s + 1) : s;
            uint8_t f0[33];
            unmaskFrame(rawRoles[0][sr0], masks[0], f0);
            TcxHdrInfo h0 = probeSingleFrame(0, f0, nullptr);
            if (h0.valid && isTcx20Hdr(rawRoles[0][sr0][0])) {
                okR0[i] = true;
                envR0[i] = spec.compute(h0.lsf);
                std::copy_n(h0.lsf, 16, lsfR0[i].begin());
            }
        }

        // Rank p0 values in p0Class quickly at p3 = current outMask[1]
        std::vector<uint8_t> topP0 = p0Class;
        if (topP0.size() > 4) {
            std::vector<std::pair<double, uint8_t>> p0Scores(p0Class.size());
            parallelFor(int(p0Class.size()), [&](int tid, int pi) {
                uint8_t m11[11]{};
                std::memcpy(m11, outMask, 11);
                m11[0] = p0Class[pi];
                double dist = 0.0;
                int cnt = 0, ber = 0;
                uint8_t fr[33];
                for (int i = 0; i < nEval; ++i) {
                    const int s = evalSlots[i];
                    unmaskFrame(rawRoles[rTgt][s], m11, fr);
                    TcxHdrInfo h = probeSingleFrame(tid, fr, &prevCtxs[s]);
                    if (h.ber) ++ber;
                    if (h.valid && okPrev[i]) {
                        auto ev = spec.compute(h.lsf);
                        double lsd = 0.0;
                        for (size_t b = 0; b < LsfLogSpectrum::kBins; ++b) {
                            double d = ev[b] - envPrev[i][b];
                            lsd += d * d;
                        }
                        dist += lsd / LsfLogSpectrum::kBins;
                        ++cnt;
                    }
                }
                double sc = (cnt > 0 ? dist / cnt : 1e6) + 100.0 * ber;
                p0Scores[pi] = {sc, p0Class[pi]};
            });
            std::sort(p0Scores.begin(), p0Scores.end());
            topP0.resize(4);
            for (int i = 0; i < 4; ++i) topP0[i] = p0Scores[i].second;
        }

        // Grid search topP0 (<=4) x 256 p3
        const int nP0 = int(topP0.size());
        const int N = nP0 * 256;
        struct GridScore {
            int ber = 999;
            int nonMono = 1;
            double comb = 1e12;
            uint8_t p0 = 0;
            uint8_t p3 = 0;
        };
        std::vector<GridScore> results(N);
        parallelFor(N, [&](int tid, int idx) {
            const uint8_t p0 = topP0[idx >> 8];
            const uint8_t p3 = uint8_t(idx & 0xFF);
            uint8_t m11[11]{};
            std::memcpy(m11, outMask, 11);
            m11[0] = p0;
            m11[1] = p3;

            int berCnt = 0, monoOk = 1, pairCnt = 0;
            double scoreSum = 0.0;
            uint8_t fr[33];
            for (int i = 0; i < nEval; ++i) {
                const int s = evalSlots[i];
                unmaskFrame(rawRoles[rTgt][s], m11, fr);
                TcxHdrInfo h = probeSingleFrame(tid, fr, &prevCtxs[s]);
                if (h.ber) ++berCnt;
                if (!h.valid) continue;
                for (int k = 1; k < 16; ++k) {
                    if (!(h.lsf[k] > h.lsf[k - 1])) monoOk = 0;
                }
                auto ev = spec.compute(h.lsf);
                if (okPrev[i]) {
                    double lsd = 0.0, hz = 0.0;
                    for (size_t b = 0; b < LsfLogSpectrum::kBins; ++b) {
                        double d = ev[b] - envPrev[i][b];
                        lsd += d * d;
                    }
                    for (int k = 0; k < 16; ++k) {
                        double d = (double(h.lsf[k]) - double(lsfPrev[i][k])) / 300.0;
                        hz += d * d;
                    }
                    scoreSum += lsd / LsfLogSpectrum::kBins + 0.25 * (hz / 16.0);
                    ++pairCnt;
                }
                if (rTgt == 3 && okR0[i]) {
                    double lsd = 0.0, hz = 0.0;
                    for (size_t b = 0; b < LsfLogSpectrum::kBins; ++b) {
                        double d = ev[b] - envR0[i][b];
                        lsd += d * d;
                    }
                    for (int k = 0; k < 16; ++k) {
                        double d = (double(h.lsf[k]) - double(lsfR0[i][k])) / 300.0;
                        hz += d * d;
                    }
                    scoreSum += 0.5 * (lsd / LsfLogSpectrum::kBins + 0.25 * (hz / 16.0));
                    ++pairCnt;
                }
            }
            results[idx] = {
                berCnt,
                monoOk ? 0 : 1,
                pairCnt > 0 ? scoreSum / double(pairCnt) : 1e12,
                p0,
                p3
            };
        });

        if (timedOut()) return;

        auto bestIt = std::min_element(results.begin(), results.end(), [](const GridScore& a, const GridScore& b) {
            return std::tie(a.ber, a.nonMono, a.comb) < std::tie(b.ber, b.nonMono, b.comb);
        });
        if (bestIt != results.end() && bestIt->comb < 1e11) {
            outMask[0] = bestIt->p0;
            outMask[1] = bestIt->p3;
        }
    }

    void polishP0P3Self(
        const uint8_t rawR0[15][33],
        int nSlots,
        const std::vector<uint8_t>& p0Class,
        uint8_t outMask[11]
    ) {
        if (timedOut()) return;
        std::vector<int> tcxAll;
        for (int s = 0; s < nSlots; ++s) {
            if (isTcx20Hdr(rawR0[s][0])) tcxAll.push_back(s);
        }
        if (tcxAll.size() < 2 || p0Class.empty()) return;
        const std::vector<int> evalSlots = pickSubSlots(tcxAll, 6);
        const int nEval = static_cast<int>(evalSlots.size());
        const auto& spec = sharedLogSpec();

        std::vector<uint8_t> topP0 = p0Class;
        if (topP0.size() > 4) {
            std::vector<std::pair<double, uint8_t>> p0Scores(p0Class.size());
            parallelFor(int(p0Class.size()), [&](int tid, int pi) {
                uint8_t m11[11]{};
                std::memcpy(m11, outMask, 11);
                m11[0] = p0Class[pi];
                std::vector<LsfLogSpectrum::Values> envs(nEval);
                std::vector<bool> oks(nEval, false);
                int ber = 0;
                uint8_t fr[33];
                for (int i = 0; i < nEval; ++i) {
                    unmaskFrame(rawR0[evalSlots[i]], m11, fr);
                    TcxHdrInfo h = probeSingleFrame(tid, fr, nullptr);
                    if (h.ber) ++ber;
                    if (h.valid) { oks[i] = true; envs[i] = spec.compute(h.lsf); }
                }
                double dist = 0.0;
                int cnt = 0;
                for (int i = 1; i < nEval; ++i) {
                    if (!oks[i] || !oks[i - 1]) continue;
                    double lsd = 0.0;
                    for (size_t b = 0; b < LsfLogSpectrum::kBins; ++b) {
                        double d = envs[i][b] - envs[i - 1][b];
                        lsd += d * d;
                    }
                    dist += lsd / LsfLogSpectrum::kBins;
                    ++cnt;
                }
                p0Scores[pi] = {(cnt > 0 ? dist / cnt : 1e6) + 100.0 * ber, p0Class[pi]};
            });
            std::sort(p0Scores.begin(), p0Scores.end());
            topP0.resize(4);
            for (int i = 0; i < 4; ++i) topP0[i] = p0Scores[i].second;
        }

        const int nP0 = int(topP0.size());
        const int N = nP0 * 256;
        struct GridScore {
            int ber = 999;
            int nonMono = 1;
            double comb = 1e12;
            uint8_t p0 = 0, p3 = 0;
        };
        std::vector<GridScore> results(N);
        parallelFor(N, [&](int tid, int idx) {
            const uint8_t p0 = topP0[idx >> 8];
            const uint8_t p3 = uint8_t(idx & 0xFF);
            uint8_t m11[11]{};
            std::memcpy(m11, outMask, 11);
            m11[0] = p0; m11[1] = p3;

            int berCnt = 0, monoOk = 1;
            std::vector<LsfLogSpectrum::Values> envs(nEval);
            std::vector<std::array<float, 16>> lsfs(nEval);
            std::vector<bool> oks(nEval, false);
            uint8_t fr[33];
            for (int i = 0; i < nEval; ++i) {
                unmaskFrame(rawR0[evalSlots[i]], m11, fr);
                TcxHdrInfo h = probeSingleFrame(tid, fr, nullptr);
                if (h.ber) ++berCnt;
                if (!h.valid) continue;
                for (int k = 1; k < 16; ++k) {
                    if (!(h.lsf[k] > h.lsf[k - 1])) monoOk = 0;
                }
                oks[i] = true;
                envs[i] = spec.compute(h.lsf);
                std::copy_n(h.lsf, 16, lsfs[i].begin());
            }
            double scoreSum = 0.0;
            int pairCnt = 0;
            for (int i = 1; i < nEval; ++i) {
                if (!oks[i] || !oks[i - 1]) continue;
                double lsd = 0.0, hz = 0.0;
                for (size_t b = 0; b < LsfLogSpectrum::kBins; ++b) {
                    double d = envs[i][b] - envs[i - 1][b];
                    lsd += d * d;
                }
                for (int k = 0; k < 16; ++k) {
                    double d = (double(lsfs[i][k]) - double(lsfs[i - 1][k])) / 300.0;
                    hz += d * d;
                }
                scoreSum += lsd / LsfLogSpectrum::kBins + 0.25 * (hz / 16.0);
                ++pairCnt;
            }
            results[idx] = {berCnt, monoOk ? 0 : 1, pairCnt > 0 ? scoreSum / double(pairCnt) : 1e12, p0, p3};
        });
        if (timedOut()) return;

        auto bestIt = std::min_element(results.begin(), results.end(), [](const GridScore& a, const GridScore& b) {
            return std::tie(a.ber, a.nonMono, a.comb) < std::tie(b.ber, b.nonMono, b.comb);
        });
        if (bestIt != results.end() && bestIt->comb < 1e11) {
            outMask[0] = bestIt->p0;
            outMask[1] = bestIt->p3;
        }
    }

    bool verifyRoleClean(const uint8_t rawRole[15][33], int nSlots, const uint8_t mask11[11]) {
        int tcxCnt = 0;
        for (int s = 0; s < nSlots; ++s) {
            if (!isTcx20Hdr(rawRole[s][0])) continue;
            ++tcxCnt;
            uint8_t fr[33];
            unmaskFrame(rawRole[s], mask11, fr);
            TcxHdrInfo h = probeSingleFrame(0, fr, nullptr);
            if (!h.valid || h.ber) return false;
        }
        return tcxCnt > 0;
    }
};

DprkTcxRtSolver::DprkTcxRtSolver() : impl_(std::make_unique<Impl>()) {}
DprkTcxRtSolver::~DprkTcxRtSolver() = default;

bool DprkTcxRtSolver::solveSuperframe(
    const uint8_t rawRoles[4][15][33],
    int nSlots,
    const uint8_t ks16[16],
    uint8_t outMasks[4][11],
    bool outRoleSolved[4],
    double& outElapsedMs
) {
    const auto t0 = std::chrono::steady_clock::now();
    std::memset(outMasks, 0, 4 * 11);
    std::memset(outRoleSolved, 0, 4);
    outElapsedMs = 0.0;
    if (nSlots <= 0 || nSlots > 15) return false;

    impl_->deadline = t0 + std::chrono::milliseconds(impl_->budgetMs);
    impl_->deadlineActive = true;

    const uint8_t* r1Known5 = nullptr;
    if (ks16 != nullptr) {
        std::memcpy(outMasks[0], ks16, 11);
        outRoleSolved[0] = true;
        r1Known5 = ks16 + 11;
    } else {
        std::vector<uint8_t> cls0;
        if (impl_->solveRole0Blind(rawRoles[0], nSlots, outMasks[0], cls0)) {
            if (!impl_->timedOut()) {
                impl_->polishP0P3Self(rawRoles[0], nSlots, cls0, outMasks[0]);
            }
            outRoleSolved[0] = impl_->verifyRoleClean(rawRoles[0], nSlots, outMasks[0]);
        }
    }

    if (outRoleSolved[0]) {
        std::vector<uint8_t> dummyCls;
        // Role 1: known prefix ks16[11..15] when crib-keyed, or blind 8-byte solve when keyless
        if (!impl_->timedOut() &&
            impl_->solveOneRole8Bytes(rawRoles[0], outMasks[0], rawRoles[1], nSlots, r1Known5, outMasks[1], dummyCls)) {
            if (r1Known5 == nullptr && !impl_->timedOut()) {
                impl_->polishP0P3(rawRoles, nSlots, 1, dummyCls, outMasks, outMasks[1]);
            }
            outRoleSolved[1] = impl_->verifyRoleClean(rawRoles[1], nSlots, outMasks[1]);
        }

        // Role 2: chain from Role 1 if solved, else fallback to Role 0
        if (!impl_->timedOut()) {
            const int refForR2 = outRoleSolved[1] ? 1 : 0;
            std::vector<uint8_t> cls2;
            if (impl_->solveOneRole8Bytes(rawRoles[refForR2], outMasks[refForR2], rawRoles[2], nSlots, nullptr, outMasks[2], cls2)) {
                if (!impl_->timedOut()) {
                    impl_->polishP0P3(rawRoles, nSlots, 2, cls2, outMasks, outMasks[2]);
                }
                outRoleSolved[2] = impl_->verifyRoleClean(rawRoles[2], nSlots, outMasks[2]);
            }
        }

        // Role 3: chain from Role 2 if solved, else Role 1 / Role 0
        if (!impl_->timedOut()) {
            const int refForR3 = outRoleSolved[2] ? 2 : (outRoleSolved[1] ? 1 : 0);
            std::vector<uint8_t> cls3;
            if (impl_->solveOneRole8Bytes(rawRoles[refForR3], outMasks[refForR3], rawRoles[3], nSlots, nullptr, outMasks[3], cls3)) {
                if (!impl_->timedOut()) {
                    impl_->polishP0P3(rawRoles, nSlots, 3, cls3, outMasks, outMasks[3]);
                }
                outRoleSolved[3] = impl_->verifyRoleClean(rawRoles[3], nSlots, outMasks[3]);
            }
        }
    }

    impl_->deadlineActive = false;

    sdrpp_tcx_probe_mode = 0;
    sdrpp_tcx_tree_cap_cb = nullptr;
    sdrpp_tcx_raw_cap_cb = nullptr;
    sdrpp_tcx_lpd_cap_cb = nullptr;

    const auto t1 = std::chrono::steady_clock::now();
    outElapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return (ks16 != nullptr) ? (outRoleSolved[1] || outRoleSolved[2] || outRoleSolved[3])
                             : (outRoleSolved[0] || outRoleSolved[1] || outRoleSolved[2] || outRoleSolved[3]);
}

} // namespace drm
