#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

struct SpeexResamplerState_;

namespace player {

// Frequency-translates (DDC NCO), low-pass decimates high-rate SDR streams, and
// resamples complex IQ cleanly to 48,000 Hz for drm::Engine.
class DspDdc {
public:
    DspDdc();
    ~DspDdc();

    DspDdc(const DspDdc&) = delete;
    DspDdc& operator=(const DspDdc&) = delete;

    void configure(double inputSampleRate, double shiftHz);
    void setShiftHz(double shiftHz);
    void setChannelBandwidthHz(double halfBwHz);
    void reset();

    double inputSampleRate() const { return inRate_; }
    double shiftHz() const { return shiftHz_; }
    double channelBandwidthHz() const { return chanHalfBwHz_; }

    // Processes `in` at `inputSampleRate` and appends 48 kHz baseband IQ to `out48`.
    void process(const std::complex<float>* in, size_t count, std::vector<std::complex<float>>& out48);

private:
    struct DecimStage {
        int factor = 1;
        std::vector<float> taps;
        std::vector<std::complex<float>> history;
        int phase = 0;
    };

    void rebuildChain();
    static DecimStage makeFirStage(int factor, double cutoffNorm, int forcedTaps = 0);

    double inRate_ = 48000.0;
    double shiftHz_ = 0.0;
    double resampInRate_ = 48000.0;
    double chanHalfBwHz_ = 7500.0;

    std::complex<double> ncoPhase_{1.0, 0.0};
    std::complex<double> ncoStep_{1.0, 0.0};
    uint64_t ncoSampleCounter_ = 0;

    std::vector<DecimStage> stages_;
    DecimStage channelLpf_;
    std::vector<std::complex<float>> stageBufA_;
    std::vector<std::complex<float>> stageBufB_;
    std::vector<std::complex<float>> stageWork_;
    std::vector<std::complex<float>> chanWork_;

    SpeexResamplerState_* resampler_ = nullptr;
};

} // namespace player
