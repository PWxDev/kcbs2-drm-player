#pragma once

#include <cstdint>
#include <memory>

extern "C" {
extern thread_local int sdrpp_tcx_probe_mode;
}

namespace drm {

class DprkTcxRtSolver {
public:
    DprkTcxRtSolver();
    ~DprkTcxRtSolver();

    DprkTcxRtSolver(const DprkTcxRtSolver&) = delete;
    DprkTcxRtSolver& operator=(const DprkTcxRtSolver&) = delete;

    // Solve 4-role masks for a TCX20-dominant 15-cycle superframe (4x15x33B).
    // Role 0 uses ks16[0..10], Role 1 uses ks16[11..15] + blind p15..p27,
    // Roles 2 & 3 use chained blind p0..p27 + (p0, p3) LSF polish.
    // Returns true if at least one of Roles 1..3 is canonical-verified solved.
    bool solveSuperframe(
        const uint8_t rawRoles[4][15][33],
        int nSlots,
        const uint8_t ks16[16],
        uint8_t outMasks[4][11],
        bool outRoleSolved[4],
        double& outElapsedMs
    );

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drm
