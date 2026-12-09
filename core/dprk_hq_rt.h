#pragma once

#include <cstdint>
#include <memory>

namespace drm {

struct HqRtOutput {
    uint8_t stage1Masks[4][4]{};   // Recovered Stage-1 bytes (p0, p3, p6, p9) per role
    uint8_t solvedFrames[4][15][33]{};
    bool frameAccepted[4][15]{};
    bool roleAccepted[4]{};
    float roleMad[4]{};
    float roleMargin[4]{};
    int roleHqCount[4]{};
    bool ranBeamSearch = false;
};

// Real-time C++17 Stage-1 (p0, p3, p6, p9) HQ_CORE solver & Role 1..3 partial envelope reconstructor.
// Role 1 reconstructs HQ envelopes from exact ks16[11..15] (j0..j4) with adjacent Role-0 tail fill.
// Roles 2 & 3 run an 8-thread beam search over j0..j3 scored by 22-band log2 envelope MAD against
// adjacent decoded Role 0 / Role 1 (and accepted Role 2) frames, gated by validity fraction and MAD ceiling.
class DprkHqRtSolver {
public:
    DprkHqRtSolver();
    ~DprkHqRtSolver();

    DprkHqRtSolver(const DprkHqRtSolver&) = delete;
    DprkHqRtSolver& operator=(const DprkHqRtSolver&) = delete;

    bool solveSuperframe(
        const uint8_t rawRoles[4][15][33],
        int nCycles,
        const uint8_t ks16[16],
        HqRtOutput& out,
        double& outElapsedMs
    );

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drm
