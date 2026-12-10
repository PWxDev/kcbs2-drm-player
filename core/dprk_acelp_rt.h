#pragma once

#include <cstdint>
#include <memory>

extern "C" {
extern __thread int sdrpp_evs_early_stage;
extern __thread int sdrpp_evs_captured_valid;
extern __thread int sdrpp_evs_captured_ber;
extern __thread int sdrpp_evs_captured_ct;
extern __thread float sdrpp_evs_captured_lsf[16];
extern __thread float sdrpp_evs_captured_es;
extern __thread float sdrpp_evs_captured_sf0_pit;
extern __thread int sdrpp_evs_partial_mode;
extern __thread float* sdrpp_evs_lsf_sweep_out;
extern __thread int sdrpp_evs_lsf_presort_inv;
extern __thread int sdrpp_evs_lsf_captured_inv;
extern __thread int sdrpp_evs_hq_env_only;
extern __thread int sdrpp_evs_hq_valid;
extern __thread int sdrpp_evs_hq_clas;
extern __thread int sdrpp_evs_hq_trans;
extern __thread int sdrpp_evs_hq_bands;
extern __thread int sdrpp_evs_hq_env_end;
extern __thread float sdrpp_evs_hq_env[32];
extern __thread int sdrpp_evs_hq_sweep_j;
extern __thread float* sdrpp_evs_hq_sweep_out;
extern __thread int sdrpp_evs_hq_synth_mode;
extern __thread int sdrpp_evs_hq_ecu_prev_bfi;
extern __thread const float* sdrpp_evs_hq_ecu_mdct_ptr;
}

namespace drm {

struct AcelpHqCrossHint {
    bool roleAccepted[4]{};
    int roleHqCount[4]{};
    uint8_t stage1J01[4][2]{};
};

struct AcelpRtOutput {
    uint8_t masks[4][11]{};
    uint8_t solvedFrames[4][15][33]{};
    bool frameAccepted[4][15]{};
    bool roleAccepted[4]{};
    bool gscSafe[4][15]{};
    float roleConf[4]{};
    bool hqCrossRescued[4]{};
    bool hqCrossRejected[4]{};
    int partialMode = 3;
    bool usedDec03 = false;
};

// Real-time C++17 ACELP superframe blind solver.
// Keyed mode (ks16 != nullptr && role1Known5B) runs the dec03 joint (j0, j1) LSF sweep +
// chain/GMM re-ranker confidence gate + j2 pitch continuity + 13-bit j5/j7/j9 gain solver +
// adjacent-donor FCB fill. Keyless mode retains blind Role-0 search + sequential propagation.
class DprkAcelpRtSolver {
public:
    DprkAcelpRtSolver();
    ~DprkAcelpRtSolver();

    bool solveSuperframe(
        const uint8_t rawRoles[4][15][33],
        int nCycles,
        const uint8_t ks16[16],
        bool role1Known5B,
        uint8_t outMasks[4][11],
        bool outGscSafe[4][15],
        double& outElapsedMs
    );

    bool solveSuperframe(
        const uint8_t rawRoles[4][15][33],
        int nCycles,
        const uint8_t ks16[16],
        bool role1Known5B,
        AcelpRtOutput& out,
        double& outElapsedMs,
        const AcelpHqCrossHint* hqHint = nullptr
    );

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drm
