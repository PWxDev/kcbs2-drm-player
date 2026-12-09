#include "dprk_hq_rt.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numeric>
#include <thread>
#include <vector>

#include "dprk_acelp_rt.h"

extern "C" {
#include "options.h"
#include "cnst.h"
#include "prot.h"
}
#undef min
#undef max
#undef SWAP

namespace drm {

namespace {

constexpr int kMaxCycles = 15;
constexpr int kMaxThreads = 8;
constexpr int kBeamWidths[4] = {12, 12, 8, 4};
constexpr int kMaxTakePerParent = 24;
constexpr float kFailPenalty = 12.0f;

constexpr uint8_t kProbeSuffix[4][4] = {
    {0x00, 0x00, 0x00, 0x00},
    {0xFF, 0xFF, 0xFF, 0xFF},
    {0x55, 0xAA, 0x55, 0xAA},
    {0xAA, 0x55, 0xAA, 0x55},
};

inline bool isHqHdr(uint8_t h) {
    return h >= 0xF8 && h <= 0xFA;
}

void initEvs132(Decoder_State& st) {
    std::memset(&st, 0, sizeof(st));
    st.output_Fs = 48000;
    st.codec_mode = MODE1;
    st.bitstreamformat = MIME;
    st.total_brate = ACELP_13k20;
    init_decoder(&st);
    st.ini_frame = 0;
}

// Decode only the 22/32-band spectral envelope from a candidate 33B EVS HQ frame.
bool decodeHqEnv(const Decoder_State& stProto, const uint8_t frame33[33], float envOut[32], int& clasOut) {
    Decoder_State tmp = stProto;
    tmp.BER_detect = 0;
    read_indices_from_djb(&tmp, const_cast<uint8_t*>(frame33), 264, 0, 0);
    sdrpp_evs_early_stage = 3;
    sdrpp_evs_partial_mode = 0;
    sdrpp_evs_hq_env_only = 1;
    sdrpp_evs_hq_valid = 0;
    sdrpp_evs_hq_sweep_out = nullptr;
    float dummy[L_FRAME48k]{};
    evs_dec(&tmp, dummy, FRAMEMODE_NORMAL);
    sdrpp_evs_early_stage = 0;
    sdrpp_evs_hq_env_only = 0;
    if (!sdrpp_evs_hq_valid) {
        return false;
    }
    std::memcpy(envOut, sdrpp_evs_hq_env, 32 * sizeof(float));
    clasOut = sdrpp_evs_hq_clas;
    return true;
}

// Sweep all 256 possible plaintext values at payload byte index j (bits 8+24*j .. 15+24*j).
void sweepHqByte(const Decoder_State& stProto, const uint8_t base33[33], int j, float* out256x35) {
    Decoder_State tmp = stProto;
    tmp.BER_detect = 0;
    read_indices_from_djb(&tmp, const_cast<uint8_t*>(base33), 264, 0, 0);
    sdrpp_evs_early_stage = 3;
    sdrpp_evs_partial_mode = 0;
    sdrpp_evs_hq_env_only = 1;
    sdrpp_evs_hq_sweep_j = j;
    sdrpp_evs_hq_sweep_out = out256x35;
    float dummy[L_FRAME48k]{};
    evs_dec(&tmp, dummy, FRAMEMODE_NORMAL);
    sdrpp_evs_early_stage = 0;
    sdrpp_evs_hq_env_only = 0;
    sdrpp_evs_hq_sweep_out = nullptr;
}

struct RoleAnchors {
    std::vector<const uint8_t*> frames;
    std::vector<const float*> leftEnv;
    std::vector<const float*> rightEnv;
    std::vector<const uint8_t*> tailRaw;
};

struct BeamState {
    uint8_t p[4]{};
    float cost = 0.0f;
    int validF = 0;
};

struct BeamResult {
    uint8_t p[4]{};
    float meanMad = 99.0f;
    float marginJ01 = 0.0f;
    int validF = 0;
    int nF = 0;
    bool accepted = false;
};

} // namespace

struct DprkHqRtSolver::Impl {
    std::array<Decoder_State, kMaxThreads> stPool{};
    int nThreads = 1;

    Impl() {
        const unsigned hw = std::thread::hardware_concurrency();
        nThreads = std::clamp(int(hw ? hw : 4), 1, kMaxThreads);
        for (int i = 0; i < kMaxThreads; ++i) {
            initEvs132(stPool[i]);
        }
    }

    ~Impl() {
        for (int i = 0; i < kMaxThreads; ++i) {
            destroy_decoder(&stPool[i]);
        }
    }

    // Evaluate one (beamParent, frame) work item across probe suffixes for keyed byte j = t.
    void evalWorkItem(
        int tid,
        int t,
        const BeamState& parent,
        int fi,
        const RoleAnchors& anchors,
        std::vector<float>& sweepBuf,
        float outCost[256],
        int outValid[256]
    ) const {
        const Decoder_State& stProto = stPool[tid];
        const uint8_t* f = anchors.frames[fi];
        const bool isStationary = (f[0] == 0xF8);

        std::array<float, 256> bestMad;
        bestMad.fill(1e9f);
        std::array<uint8_t, 256> bestOk{};
        std::array<float, 256> firstEnd{};

        uint8_t work[33];
        const int maxProbes = anchors.tailRaw[fi] ? 5 : 4;
        for (int pi = 0; pi < maxProbes; ++pi) {
            // Byte j4..j10 only affects band_energy_dequant when env_end exceeds bit 104.
            if (t == 3 && pi > 0) {
                bool anyNeedsJ4 = false;
                for (int cb = 0; cb < 256; ++cb) {
                    if (firstEnd[cb] > 103.5f || firstEnd[cb] <= 0.5f) {
                        anyNeedsJ4 = true;
                        break;
                    }
                }
                if (!anyNeedsJ4) {
                    break;
                }
            }

            std::memcpy(work, f, 33);
            for (int k = 0; k < t; ++k) {
                work[1 + 3 * k] = uint8_t(f[1 + 3 * k] ^ parent.p[k]);
            }
            if (pi == 0 && anchors.tailRaw[fi]) {
                for (int k = t + 1; k < 11; ++k) {
                    work[1 + 3 * k] = anchors.tailRaw[fi][1 + 3 * k];
                }
            } else {
                const int q = anchors.tailRaw[fi] ? (pi - 1) : pi;
                for (int k = t + 1; k < 11; ++k) {
                    work[1 + 3 * k] = uint8_t(f[1 + 3 * k] ^ kProbeSuffix[q][(k - t - 1) & 3]);
                }
            }

            sweepHqByte(stProto, work, t, sweepBuf.data());
            for (int cb = 0; cb < 256; ++cb) {
                const float* row = &sweepBuf[cb * 35];
                if (pi == 0) {
                    firstEnd[cb] = row[34];
                }
                if (row[32] < 0.5f) {
                    continue;
                }
                if (int(row[33] + 0.5f) == 1) {
                    // Exclude HQ_TRANSIENT frames from stationary 22-band MAD scoring.
                    continue;
                }
                float num = 0.0f;
                float den = 0.0f;
                if (anchors.leftEnv[fi]) {
                    float mad = 0.0f;
                    for (int b = 0; b < 22; ++b) {
                        mad += std::fabs(row[b] - anchors.leftEnv[fi][b]);
                    }
                    num += mad / 22.0f;
                    den += 1.0f;
                }
                if (anchors.rightEnv[fi]) {
                    float mad = 0.0f;
                    for (int b = 0; b < 22; ++b) {
                        mad += std::fabs(row[b] - anchors.rightEnv[fi][b]);
                    }
                    num += mad / 22.0f;
                    den += 1.0f;
                }
                if (den > 0.0f) {
                    const float mad = num / den;
                    if (mad < bestMad[cb]) {
                        bestMad[cb] = mad;
                        bestOk[cb] = 1;
                    }
                }
            }
        }

        for (int kt = 0; kt < 256; ++kt) {
            const uint8_t pb = uint8_t(f[1 + 3 * t] ^ kt);
            if (bestOk[pb]) {
                outCost[kt] += bestMad[pb];
                outValid[kt] += 1;
            } else if (isStationary) {
                outCost[kt] += kFailPenalty;
            }
        }
    }

    BeamResult solveRoleStage1(const RoleAnchors& anchors) const {
        BeamResult res{};
        const int nF = int(anchors.frames.size());
        res.nF = nF;
        if (nF < 4) {
            return res;
        }

        std::vector<BeamState> beam(1);
        float t1MarginJ01 = 0.0f;
        float t3MarginJ01 = 0.0f;
        for (int t = 0; t < 4; ++t) {
            const int B = int(beam.size());
            const int totalWork = B * nF;
            std::vector<std::array<float, 256>> costs(B);
            std::vector<std::array<int, 256>> valids(B);
            for (int bi = 0; bi < B; ++bi) {
                costs[bi].fill(0.0f);
                valids[bi].fill(0);
            }

            const int useThreads = std::min(nThreads, totalWork);
            if (useThreads <= 1) {
                std::vector<float> sweepBuf(256 * 35);
                for (int wi = 0; wi < totalWork; ++wi) {
                    const int bi = wi / nF;
                    const int fi = wi % nF;
                    evalWorkItem(0, t, beam[bi], fi, anchors, sweepBuf, costs[bi].data(), valids[bi].data());
                }
            } else {
                std::vector<std::array<float, 256>> localCosts(size_t(useThreads) * B);
                std::vector<std::array<int, 256>> localValids(size_t(useThreads) * B);
                for (size_t i = 0; i < localCosts.size(); ++i) {
                    localCosts[i].fill(0.0f);
                    localValids[i].fill(0);
                }
                std::atomic<int> nextItem{0};
                std::vector<std::thread> workers;
                workers.reserve(useThreads);
                for (int tid = 0; tid < useThreads; ++tid) {
                    workers.emplace_back([&, tid]() {
                        std::vector<float> sweepBuf(256 * 35);
                        for (;;) {
                            const int wi = nextItem.fetch_add(1, std::memory_order_relaxed);
                            if (wi >= totalWork) {
                                break;
                            }
                            const int bi = wi / nF;
                            const int fi = wi % nF;
                            const size_t slot = size_t(tid) * B + bi;
                            evalWorkItem(tid, t, beam[bi], fi, anchors, sweepBuf,
                                         localCosts[slot].data(), localValids[slot].data());
                        }
                    });
                }
                for (auto& th : workers) {
                    th.join();
                }
                for (int tid = 0; tid < useThreads; ++tid) {
                    for (int bi = 0; bi < B; ++bi) {
                        const size_t slot = size_t(tid) * B + bi;
                        for (int kt = 0; kt < 256; ++kt) {
                            costs[bi][kt] += localCosts[slot][kt];
                            valids[bi][kt] += localValids[slot][kt];
                        }
                    }
                }
            }

            std::vector<BeamState> nextAll;
            const int take = std::min(kBeamWidths[t], kMaxTakePerParent);
            nextAll.reserve(size_t(B) * take);
            std::array<int, 256> order{};
            for (int bi = 0; bi < B; ++bi) {
                std::iota(order.begin(), order.end(), 0);
                std::partial_sort(order.begin(), order.begin() + take, order.end(),
                                  [&](int a, int b) { return costs[bi][a] < costs[bi][b]; });
                for (int r = 0; r < take; ++r) {
                    const int kt = order[r];
                    BeamState ns = beam[bi];
                    ns.p[t] = uint8_t(kt);
                    ns.cost = costs[bi][kt];
                    ns.validF = valids[bi][kt];
                    nextAll.push_back(ns);
                }
            }

            std::sort(nextAll.begin(), nextAll.end(), [](const BeamState& a, const BeamState& b) {
                return a.cost < b.cost;
            });
            if (t == 1 && nextAll.size() >= 2) {
                t1MarginJ01 = (nextAll[1].cost - nextAll[0].cost) / float(nF);
            }
            if (t == 3 && !nextAll.empty()) {
                const auto& top = nextAll[0];
                bool foundRunner = false;
                for (size_t i = 1; i < nextAll.size(); ++i) {
                    if (nextAll[i].p[0] != top.p[0] || nextAll[i].p[1] != top.p[1]) {
                        t3MarginJ01 = (nextAll[i].cost - top.cost) / float(nF);
                        foundRunner = true;
                        break;
                    }
                }
                if (!foundRunner) {
                    t3MarginJ01 = t1MarginJ01;
                }
            }
            const int keep = std::min(int(nextAll.size()), kBeamWidths[t]);
            beam.assign(nextAll.begin(), nextAll.begin() + keep);
        }

        if (!beam.empty()) {
            std::memcpy(res.p, beam[0].p, 4);
            res.meanMad = beam[0].cost / float(nF);
            res.marginJ01 = t3MarginJ01;
            res.validF = beam[0].validF;
            const float validFrac = float(res.validF) / float(nF);
            const float madCeil = (nF < 6) ? 1.45f : 1.75f;
            const float marginMin = (nF < 6) ? 0.30f : 0.25f;
            res.accepted = (validFrac >= 0.80f && res.meanMad <= madCeil && res.marginJ01 >= marginMin);
        }
        return res;
    }
};

DprkHqRtSolver::DprkHqRtSolver() : impl_(new Impl()) {}
DprkHqRtSolver::~DprkHqRtSolver() = default;

bool DprkHqRtSolver::solveSuperframe(
    const uint8_t rawRoles[4][15][33],
    int nCycles,
    const uint8_t ks16[16],
    HqRtOutput& out,
    double& outElapsedMs
) {
    out = HqRtOutput{};
    outElapsedMs = 0.0;
    if (!ks16 || nCycles <= 0) {
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();
    const int nC = std::clamp(nCycles, 1, kMaxCycles);

    for (int r = 0; r < 4; ++r) {
        int cnt = 0;
        for (int c = 0; c < nC; ++c) {
            if (isHqHdr(rawRoles[r][c][0])) {
                ++cnt;
            }
        }
        out.roleHqCount[r] = cnt;
    }

    // Role 0 exact frames and stationary 22-band anchors.
    uint8_t fed0[kMaxCycles][33]{};
    float env0[kMaxCycles][32]{};
    bool env0Valid[kMaxCycles]{};
    bool raw0Valid[kMaxCycles]{};
    for (int c = 0; c < nC; ++c) {
        std::memcpy(fed0[c], rawRoles[0][c], 33);
        for (int j = 0; j < 11; ++j) {
            fed0[c][1 + 3 * j] ^= ks16[j];
        }
        if (isHqHdr(fed0[c][0])) {
            int clas = 0;
            if (decodeHqEnv(impl_->stPool[0], fed0[c], env0[c], clas)) {
                raw0Valid[c] = true;
                env0Valid[c] = (clas != 1);
            }
        }
    }

    auto findNearestRole0Tail = [&](int cHint) -> const uint8_t* {
        if (cHint >= 0 && cHint < nC && raw0Valid[cHint]) {
            return fed0[cHint];
        }
        for (int d = 1; d < nC; ++d) {
            if (cHint + d < nC && raw0Valid[cHint + d]) return fed0[cHint + d];
            if (cHint - d >= 0 && raw0Valid[cHint - d]) return fed0[cHint - d];
        }
        return nullptr;
    };

    // Role 1 exact Stage-1 + j4 (ks16[11..15]) with Role-0 neighbor tail fill.
    uint8_t fed1[kMaxCycles][33]{};
    float env1[kMaxCycles][32]{};
    bool env1Valid[kMaxCycles]{};
    bool raw1Valid[kMaxCycles]{};
    if (out.roleHqCount[1] > 0) {
        std::memcpy(out.stage1Masks[1], ks16 + 11, 4);
        int valid1 = 0;
        for (int c = 0; c < nC; ++c) {
            if (!isHqHdr(rawRoles[1][c][0])) {
                continue;
            }
            std::memcpy(fed1[c], rawRoles[1][c], 33);
            for (int j = 0; j < 5; ++j) {
                fed1[c][1 + 3 * j] ^= ks16[11 + j];
            }
            const uint8_t* tail = findNearestRole0Tail(c);
            for (int j = 5; j < 11; ++j) {
                fed1[c][1 + 3 * j] = tail ? tail[1 + 3 * j] : 0;
            }
            int clas = 0;
            if (decodeHqEnv(impl_->stPool[0], fed1[c], env1[c], clas)) {
                std::memcpy(out.solvedFrames[1][c], fed1[c], 33);
                out.frameAccepted[1][c] = true;
                raw1Valid[c] = true;
                env1Valid[c] = (clas != 1);
                ++valid1;
            }
        }
        out.roleAccepted[1] = (valid1 > 0);
    }

    // Helper to populate solvedFrames & stationary anchors after Stage-1 beam solve on Role 2 or 3.
    uint8_t fed2[kMaxCycles][33]{};
    float env2[kMaxCycles][32]{};
    bool env2Valid[kMaxCycles]{};

    auto applyStage1Role = [&](int role, const uint8_t p[4], bool recordEnv2) {
        int validCnt = 0;
        for (int c = 0; c < nC; ++c) {
            if (!isHqHdr(rawRoles[role][c][0])) {
                continue;
            }
            uint8_t fr[33];
            std::memcpy(fr, rawRoles[role][c], 33);
            for (int j = 0; j < 4; ++j) {
                fr[1 + 3 * j] ^= p[j];
            }
            const uint8_t* tail = raw1Valid[c] ? fed1[c] : findNearestRole0Tail(c);
            for (int j = 4; j < 11; ++j) {
                fr[1 + 3 * j] = tail ? tail[1 + 3 * j] : 0;
            }
            float tmpEnv[32]{};
            int clas = 0;
            if (decodeHqEnv(impl_->stPool[0], fr, tmpEnv, clas)) {
                std::memcpy(out.solvedFrames[role][c], fr, 33);
                out.frameAccepted[role][c] = true;
                ++validCnt;
                if (recordEnv2) {
                    std::memcpy(fed2[c], fr, 33);
                    std::memcpy(env2[c], tmpEnv, 32 * sizeof(float));
                    env2Valid[c] = (clas != 1);
                }
            }
        }
        return validCnt > 0;
    };

    // Role 2 Stage-1 (p0, p3, p6, p9) search anchored by Role 1 (s-1) and Role 0 (s+2).
    if (out.roleHqCount[2] >= 4) {
        RoleAnchors a2;
        for (int c = 0; c < nC; ++c) {
            if (!isHqHdr(rawRoles[2][c][0])) {
                continue;
            }
            const float* l = env1Valid[c] ? env1[c] : (env0Valid[c] ? env0[c] : nullptr);
            const float* rt = (c + 1 < nC && env0Valid[c + 1]) ? env0[c + 1] : nullptr;
            if (!l && !rt) {
                continue;
            }
            a2.frames.push_back(rawRoles[2][c]);
            a2.leftEnv.push_back(l);
            a2.rightEnv.push_back(rt);
            a2.tailRaw.push_back(raw1Valid[c] ? fed1[c] : findNearestRole0Tail(c));
        }
        if (int(a2.frames.size()) >= 4) {
            out.ranBeamSearch = true;
            BeamResult b2 = impl_->solveRoleStage1(a2);
            out.roleMad[2] = b2.meanMad;
            out.roleMargin[2] = b2.marginJ01;
            if (b2.accepted) {
                std::memcpy(out.stage1Masks[2], b2.p, 4);
                out.roleAccepted[2] = applyStage1Role(2, b2.p, true);
            }
        }
    }

    // Role 3 Stage-1 (p0, p3, p6, p9) search anchored by accepted Role 2 / Role 1 (left) and Role 0 next (right).
    if (out.roleHqCount[3] >= 4) {
        RoleAnchors a3;
        for (int c = 0; c < nC; ++c) {
            if (!isHqHdr(rawRoles[3][c][0])) {
                continue;
            }
            const float* l = (out.roleAccepted[2] && env2Valid[c]) ? env2[c]
                             : (env1Valid[c] ? env1[c] : nullptr);
            const float* rt = (c + 1 < nC && env0Valid[c + 1]) ? env0[c + 1] : nullptr;
            if (!l && !rt) {
                continue;
            }
            a3.frames.push_back(rawRoles[3][c]);
            a3.leftEnv.push_back(l);
            a3.rightEnv.push_back(rt);
            a3.tailRaw.push_back(raw1Valid[c] ? fed1[c] : findNearestRole0Tail(c + 1));
        }
        if (int(a3.frames.size()) >= 4) {
            out.ranBeamSearch = true;
            BeamResult b3 = impl_->solveRoleStage1(a3);
            out.roleMad[3] = b3.meanMad;
            out.roleMargin[3] = b3.marginJ01;
            if (b3.accepted) {
                std::memcpy(out.stage1Masks[3], b3.p, 4);
                out.roleAccepted[3] = applyStage1Role(3, b3.p, false);
            }
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    outElapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return out.roleAccepted[1] || out.roleAccepted[2] || out.roleAccepted[3];
}

} // namespace drm
