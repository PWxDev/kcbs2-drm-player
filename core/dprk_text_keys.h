#pragma once

#include <cstdint>
#include <memory>

namespace drm {

// Non-carousel single-superframe ks[0..15] solver ported from skgsara/kcbs-drm
// (UTF-16LE 3-time-pad column scoring + cycle Viterbi DP + Role-0 EVS syntax audit).
class DprkTextKeySolver {
public:
    static constexpr float kAcceptMargin = 5.0f;

    DprkTextKeySolver();
    ~DprkTextKeySolver();

    DprkTextKeySolver(const DprkTextKeySolver&) = delete;
    DprkTextKeySolver& operator=(const DprkTextKeySolver&) = delete;

    // Attempts to recover ks[0..15] from 3 complete phases (du[p][698..713]) and
    // verify against Role-0 EVS syntax flags.
    // prevUnitOrNeg: last 16-bit LE plaintext unit (phase 2, col 7) of previous keyed group, or -1.
    bool solveGroup(
        const uint8_t dus[3][716],
        int nPhases,
        int32_t prevUnitOrNeg,
        uint8_t outKs[16],
        float& outMargin05,
        bool& outIsIdle,
        int& outChoice
    );

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drm
