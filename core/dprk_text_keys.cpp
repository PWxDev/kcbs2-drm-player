#include "dprk_text_keys.h"
#include "kcbs_text_keys_data.h"
#include "dprk_acelp_rt.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <numeric>
#include <vector>
#include <zlib.h>

extern "C" {
#include "options.h"
#include "cnst.h"
#include "prot.h"
#include "rom_com.h"
extern thread_local int sdrpp_tcx_probe_mode;
}

namespace drm {
namespace {

constexpr int kNUnits = 8;
constexpr uint16_t kFillUnit = 0xBBBB;
constexpr uint16_t kZeroUnit = 0x0000;
constexpr int kBeam = 192;
constexpr int kCycleBeam = 32;
constexpr int kAlternatives = 6;
constexpr uint32_t kBlobMagic = 0x4B544B31u; // 'KTK1'
constexpr size_t kNCodeUnits = 65536;
constexpr size_t kVocabSize = 6000;
constexpr float kInvPmiScale = 1.0f / 1024.0f;

const uint8_t kIdleMessage[27] = {
    0x68, 0xf0,
    'T','e','x','t','M','e','s','s','a','g','e',' ',
    'i','s',' ','s','e','n','d','i','n','g','.','.','.'
};

uint16_t crc16HqXor(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= uint16_t(data[i]) << 8;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x8000u) ? uint16_t((crc << 1) ^ 0x1021u) : uint16_t(crc << 1);
        }
    }
    return uint16_t(crc ^ 0xFFFFu);
}

bool tryIdleKey(const uint8_t dus[3][716], int nPhases, uint8_t outKs[16]) {
    if (nPhases != 3) return false;
    uint8_t k[16];
    for (int j = 0; j < 16; ++j) {
        k[j] = uint8_t(dus[0][698 + j] ^ 0xFFu);
    }
    uint8_t msg[32];
    for (int j = 0; j < 16; ++j) {
        msg[j] = uint8_t(dus[1][698 + j] ^ k[j]);
        msg[16 + j] = uint8_t(dus[2][698 + j] ^ k[j]);
    }
    if (std::memcmp(msg, kIdleMessage, sizeof(kIdleMessage)) != 0) return false;
    const uint16_t expectedCrc = crc16HqXor(msg, sizeof(kIdleMessage));
    const uint16_t actualCrc = uint16_t((uint16_t(msg[27]) << 8) | uint16_t(msg[28]));
    if (expectedCrc != actualCrc) return false;
    std::memcpy(outKs, k, 16);
    return true;
}

struct TextModel {
    std::vector<float> lpUnit;       // 65536
    std::vector<float> lpUnit0;      // 65536
    std::vector<uint16_t> vocabIdx;  // 65536
    std::vector<int16_t> pmiQ;       // 6000 * 6000
    uint16_t fillV = 0;
    uint16_t zeroV = 0;
    bool ok = false;

    float transPmi(uint16_t a, uint16_t b) const {
        return float(pmiQ[size_t(a) * kVocabSize + size_t(b)]) * kInvPmiScale;
    }

    float crossPmi(uint16_t a, uint16_t b) const {
        if (a == fillV || a == zeroV || b == fillV || b == zeroV) return 0.0f;
        return float(pmiQ[size_t(a) * kVocabSize + size_t(b)]) * kInvPmiScale;
    }
};

std::shared_ptr<const TextModel> getSharedTextModel() {
    static std::once_flag once;
    static std::shared_ptr<const TextModel> model;
    std::call_once(once, []() {
        std::vector<uint8_t> raw(kKcbsTextKeysRawBytes);
        uLongf destLen = uLongf(raw.size());
        if (uncompress(raw.data(), &destLen, kKcbsTextKeysZlib, uLong(kKcbsTextKeysZlibBytes)) != Z_OK ||
            destLen != kKcbsTextKeysRawBytes) {
            return;
        }
        uint32_t hdr[4]{};
        std::memcpy(hdr, raw.data(), sizeof(hdr));
        if (hdr[0] != kBlobMagic || hdr[1] != kNCodeUnits || hdr[2] != kVocabSize || hdr[3] != 1024u) {
            return;
        }
        auto m = std::make_shared<TextModel>();
        m->lpUnit.resize(kNCodeUnits);
        m->lpUnit0.resize(kNCodeUnits);
        m->vocabIdx.resize(kNCodeUnits);
        m->pmiQ.resize(kVocabSize * kVocabSize);

        size_t off = sizeof(hdr);
        std::memcpy(m->lpUnit.data(), raw.data() + off, kNCodeUnits * sizeof(float));
        off += kNCodeUnits * sizeof(float);
        std::memcpy(m->lpUnit0.data(), raw.data() + off, kNCodeUnits * sizeof(float));
        off += kNCodeUnits * sizeof(float);
        std::memcpy(m->vocabIdx.data(), raw.data() + off, kNCodeUnits * sizeof(uint16_t));
        off += kNCodeUnits * sizeof(uint16_t);
        std::memcpy(m->pmiQ.data(), raw.data() + off, kVocabSize * kVocabSize * sizeof(int16_t));

        m->fillV = m->vocabIdx[kFillUnit];
        m->zeroV = m->vocabIdx[kZeroUnit];
        m->ok = true;
        model = std::move(m);
    });
    return model;
}

} // namespace

struct DprkTextKeySolver::Impl {
    std::shared_ptr<const TextModel> model;
    Decoder_State cleanSt{};
    Decoder_State workSt{};
    float pcmBuf[L_FRAME48k]{};
    bool evsReady = false;

    // Reusable scratch buffers to keep solveGroup allocation-free in steady state
    std::vector<float> colScores;
    std::vector<int> colOrder;

    Impl() : model(getSharedTextModel()), colScores(kNCodeUnits), colOrder(kNCodeUnits) {
        std::memset(&cleanSt, 0, sizeof(Decoder_State));
        cleanSt.output_Fs = 48000;
        cleanSt.codec_mode = MODE1;
        cleanSt.bitstreamformat = MIME;
        cleanSt.total_brate = ACELP_13k20;
        init_decoder(&cleanSt);
        cleanSt.prev_bfi = 1;
        cleanSt.ini_frame = 0;
        evsReady = true;
    }

    ~Impl() {
        if (evsReady) {
            destroy_decoder(&cleanSt);
            evsReady = false;
        }
    }

    bool auditRole0Clean(const uint8_t dus[3][716], int nPhases, const uint8_t ks[16]) {
        if (!evsReady) return false;
        std::memcpy(&workSt, &cleanSt, sizeof(Decoder_State));
        sdrpp_evs_early_stage = 0;
        sdrpp_evs_partial_mode = 0;
        sdrpp_tcx_probe_mode = 0;

        uint8_t dummy[33]{};
        uint8_t fr[33]{};
        for (int p = 0; p < nPhases; ++p) {
            const uint8_t* u = dus[p];
            for (int c = 0; c < 5; ++c) {
                // Role 0 (unmasked with ks[0..10])
                fr[0] = u[2 + c];
                std::memcpy(fr + 1, u + 7 + 131 * c, 32);
                for (int j = 0; j < 11; ++j) {
                    fr[1 + 3 * j] ^= ks[j];
                }
                read_indices_from_djb(&workSt, fr, 264, 0, 0);
                if (workSt.bfi) {
                    evs_dec(&workSt, pcmBuf, FRAMEMODE_MISSING);
                    return false;
                }
                evs_dec(&workSt, pcmBuf, FRAMEMODE_NORMAL);
                if (workSt.bfi || workSt.BER_detect) {
                    return false;
                }
                if (workSt.ini_frame < MAX_FRAME_COUNTER) {
                    workSt.ini_frame++;
                }

                // Roles 1..3 missing (exact replica of group_key_audit.py keep[:60:4]=True)
                for (int r = 1; r < 4; ++r) {
                    read_indices_from_djb(&workSt, dummy, 0, 0, 0);
                    evs_dec(&workSt, pcmBuf, FRAMEMODE_MISSING);
                    if (workSt.ini_frame < MAX_FRAME_COUNTER) {
                        workSt.ini_frame++;
                    }
                }
            }
        }
        return true;
    }
};

DprkTextKeySolver::DprkTextKeySolver() : impl_(std::make_unique<Impl>()) {}
DprkTextKeySolver::~DprkTextKeySolver() = default;

bool DprkTextKeySolver::solveGroup(
    const uint8_t dus[3][716],
    int nPhases,
    int32_t prevUnitOrNeg,
    uint8_t outKs[16],
    float& outMargin05,
    bool& outIsIdle,
    int& outChoice
) {
    outMargin05 = 0.0f;
    outIsIdle = false;
    outChoice = -1;
    std::memset(outKs, 0, 16);

    if (nPhases <= 0 || nPhases > 3) return false;
    if (tryIdleKey(dus, nPhases, outKs)) {
        outIsIdle = true;
        outMargin05 = std::numeric_limits<float>::infinity();
        outChoice = impl_->auditRole0Clean(dus, nPhases, outKs) ? 0 : -1;
        return outChoice >= 0;
    }

    const TextModel* m = impl_->model.get();
    if (!m || !m->ok) return false;

    uint16_t cu[3][kNUnits]{};
    for (int p = 0; p < nPhases; ++p) {
        const uint8_t* tail = dus[p] + 698;
        for (int u = 0; u < kNUnits; ++u) {
            cu[p][u] = uint16_t(tail[2 * u]) | (uint16_t(tail[2 * u + 1]) << 8);
        }
    }

    uint16_t cand[kNUnits][kBeam]{};
    double emis[kNUnits][kBeam]{};
    uint16_t viCand[kNUnits][3][kBeam]{};

    for (int u = 0; u < kNUnits; ++u) {
        const float* lp = (u == 0) ? m->lpUnit0.data() : m->lpUnit.data();
        float* scores = impl_->colScores.data();
        for (uint32_t k = 0; k < kNCodeUnits; ++k) {
            float s = 0.0f;
            for (int p = 0; p < nPhases; ++p) {
                s += lp[uint16_t(k) ^ cu[p][u]];
            }
            scores[k] = s;
        }
        if (u == 0 && prevUnitOrNeg >= 0 && prevUnitOrNeg < int(kNCodeUnits)) {
            const uint16_t prevV = m->vocabIdx[uint16_t(prevUnitOrNeg)];
            for (uint32_t k = 0; k < kNCodeUnits; ++k) {
                const uint16_t curV = m->vocabIdx[uint16_t(k) ^ cu[0][0]];
                scores[k] += m->crossPmi(prevV, curV);
            }
        }

        auto& order = impl_->colOrder;
        std::iota(order.begin(), order.end(), 0);
        std::nth_element(order.begin(), order.begin() + kBeam, order.end(), [&](int a, int b) {
            return scores[a] > scores[b];
        });
        std::sort(order.begin(), order.begin() + kBeam, [&](int a, int b) {
            return scores[a] > scores[b];
        });

        for (int b = 0; b < kBeam; ++b) {
            const uint16_t key = uint16_t(order[b]);
            cand[u][b] = key;
            emis[u][b] = double(scores[key]);
            for (int p = 0; p < nPhases; ++p) {
                viCand[u][p][b] = m->vocabIdx[key ^ cu[p][u]];
            }
        }
    }

    // Within-block transition matrices trans[u-1][i][j] and cross-phase matrix cross[i][j]
    std::vector<double> transBuf(size_t(kNUnits - 1) * kBeam * kBeam, 0.0);
    auto transAt = [&](int tm, int i, int j) -> double& {
        return transBuf[(size_t(tm) * kBeam + size_t(i)) * kBeam + size_t(j)];
    };
    for (int u = 1; u < kNUnits; ++u) {
        const int tm = u - 1;
        for (int i = 0; i < kBeam; ++i) {
            for (int j = 0; j < kBeam; ++j) {
                double sum = 0.0;
                for (int p = 0; p < nPhases; ++p) {
                    sum += double(m->transPmi(viCand[tm][p][i], viCand[u][p][j]));
                }
                transAt(tm, i, j) = sum;
            }
        }
    }

    std::vector<double> cross(size_t(kBeam) * kBeam, 0.0);
    for (int i = 0; i < kBeam; ++i) {
        for (int j = 0; j < kBeam; ++j) {
            double sum = 0.0;
            for (int p = 0; p + 1 < nPhases; ++p) {
                sum += double(m->crossPmi(viCand[kNUnits - 1][p][i], viCand[0][p + 1][j]));
            }
            cross[size_t(i) * kBeam + size_t(j)] = sum;
        }
    }

    // Chain max-marginals of column 0 to choose top cycle_beam starts
    double bwd[kBeam]{};
    for (int u = kNUnits - 1; u >= 1; --u) {
        double nextBwd[kBeam]{};
        for (int i = 0; i < kBeam; ++i) {
            double best = -std::numeric_limits<double>::infinity();
            for (int j = 0; j < kBeam; ++j) {
                const double v = transAt(u - 1, i, j) + emis[u][j] + bwd[j];
                if (v > best) best = v;
            }
            nextBwd[i] = best;
        }
        std::memcpy(bwd, nextBwd, sizeof(bwd));
    }
    double chain0[kBeam]{};
    int starts[kBeam]{};
    for (int i0 = 0; i0 < kBeam; ++i0) {
        double maxCross = -std::numeric_limits<double>::infinity();
        for (int i7 = 0; i7 < kBeam; ++i7) {
            const double v = cross[size_t(i7) * kBeam + size_t(i0)];
            if (v > maxCross) maxCross = v;
        }
        chain0[i0] = emis[0][i0] + bwd[i0] + maxCross;
        starts[i0] = i0;
    }
    std::partial_sort(starts, starts + kCycleBeam, starts + kBeam, [&](int a, int b) {
        return chain0[a] > chain0[b];
    });

    double maxmarg[kNUnits][kBeam];
    for (int u = 0; u < kNUnits; ++u) {
        for (int b = 0; b < kBeam; ++b) {
            maxmarg[u][b] = -std::numeric_limits<double>::infinity();
        }
    }

    struct FinalKey {
        double score;
        std::array<uint16_t, kNUnits> keys;
        std::array<int, kNUnits> idxs;
    };
    std::vector<FinalKey> finals;
    finals.reserve(kCycleBeam);

    double fwd[kNUnits][kBeam];
    int args[kNUnits][kBeam];
    double bw[kNUnits][kBeam];

    for (int si = 0; si < kCycleBeam; ++si) {
        const int i0 = starts[si];
        for (int b = 0; b < kBeam; ++b) fwd[0][b] = -std::numeric_limits<double>::infinity();
        fwd[0][i0] = emis[0][i0];

        for (int u = 1; u < kNUnits; ++u) {
            for (int j = 0; j < kBeam; ++j) {
                double best = -std::numeric_limits<double>::infinity();
                int bestI = 0;
                for (int i = 0; i < kBeam; ++i) {
                    const double v = fwd[u - 1][i] + transAt(u - 1, i, j);
                    if (v > best) {
                        best = v;
                        bestI = i;
                    }
                }
                args[u][j] = bestI;
                fwd[u][j] = best + emis[u][j];
            }
        }

        for (int i = 0; i < kBeam; ++i) {
            bw[kNUnits - 1][i] = cross[size_t(i) * kBeam + size_t(i0)];
        }
        for (int u = kNUnits - 2; u >= 0; --u) {
            for (int i = 0; i < kBeam; ++i) {
                double best = -std::numeric_limits<double>::infinity();
                for (int j = 0; j < kBeam; ++j) {
                    const double v = transAt(u, i, j) + emis[u + 1][j] + bw[u + 1][j];
                    if (v > best) best = v;
                }
                bw[u][i] = best;
            }
        }

        for (int u = 0; u < kNUnits; ++u) {
            for (int b = 0; b < kBeam; ++b) {
                const double mval = fwd[u][b] + bw[u][b];
                if (mval > maxmarg[u][b]) maxmarg[u][b] = mval;
            }
        }

        double bestEndScore = -std::numeric_limits<double>::infinity();
        int bestEndIdx = 0;
        for (int i = 0; i < kBeam; ++i) {
            const double v = fwd[kNUnits - 1][i] + cross[size_t(i) * kBeam + size_t(i0)];
            if (v > bestEndScore) {
                bestEndScore = v;
                bestEndIdx = i;
            }
        }

        FinalKey fk;
        fk.score = bestEndScore;
        int cur = bestEndIdx;
        for (int u = kNUnits - 1; u >= 0; --u) {
            fk.idxs[u] = cur;
            fk.keys[u] = cand[u][cur];
            if (u > 0) cur = args[u][cur];
        }
        finals.push_back(fk);
    }

    std::sort(finals.begin(), finals.end(), [](const FinalKey& a, const FinalKey& b) {
        return a.score > b.score;
    });

    const FinalKey& topKey = finals[0];
    float minMargin05 = std::numeric_limits<float>::infinity();
    for (int u = 0; u < 6; ++u) {
        const int bi = topKey.idxs[u];
        double bestOther = -std::numeric_limits<double>::infinity();
        for (int b = 0; b < kBeam; ++b) {
            if (b != bi && maxmarg[u][b] > bestOther) bestOther = maxmarg[u][b];
        }
        const float colMargin = float(maxmarg[u][bi] - bestOther);
        if (colMargin < minMargin05) minMargin05 = colMargin;
    }
    outMargin05 = minMargin05;

    if (nPhases < 3 || minMargin05 < kAcceptMargin) {
        return false;
    }

    int checked = 0;
    for (size_t fi = 0; fi < finals.size() && checked < kAlternatives; ++fi) {
        bool dup = false;
        for (size_t prev = 0; prev < fi; ++prev) {
            if (finals[prev].keys == finals[fi].keys) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        uint8_t candKs[16];
        for (int u = 0; u < kNUnits; ++u) {
            candKs[2 * u] = uint8_t(finals[fi].keys[u] & 0xFFu);
            candKs[2 * u + 1] = uint8_t((finals[fi].keys[u] >> 8) & 0xFFu);
        }
        if (impl_->auditRole0Clean(dus, nPhases, candKs)) {
            std::memcpy(outKs, candKs, 16);
            outChoice = checked;
            return true;
        }
        ++checked;
    }

    return false;
}

} // namespace drm
