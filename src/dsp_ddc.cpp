#include "dsp_ddc.h"

#include <speex/speex_resampler.h>

#include <algorithm>
#include <cmath>

namespace player {

namespace {
constexpr double kTargetRate = 48000.0;
constexpr double kTwoPi = 6.283185307179586476925286766559;
} // namespace

DspDdc::DspDdc() {
    configure(48000.0, 0.0);
}

DspDdc::~DspDdc() {
    if (resampler_) {
        speex_resampler_destroy(resampler_);
        resampler_ = nullptr;
    }
}

DspDdc::DecimStage DspDdc::makeFirStage(int factor, double cutoffNorm, int forcedTaps) {
    DecimStage s;
    s.factor = factor;
    int ntaps = (forcedTaps > 0) ? forcedTaps : std::clamp(factor * 8 + 1, 17, 129);
    if ((ntaps & 1) == 0) ntaps += 1;
    s.taps.resize(size_t(ntaps));
    const int half = ntaps / 2;
    double sum = 0.0;
    for (int i = 0; i < ntaps; ++i) {
        const int n = i - half;
        const double sinc = (n == 0) ? (2.0 * cutoffNorm)
                                     : (std::sin(kTwoPi * cutoffNorm * n) / (M_PI * n));
        // 4-term Blackman-Harris window for > 85 dB stopband rejection
        const double x = kTwoPi * double(i) / double(ntaps - 1);
        const double w = 0.35875 - 0.48829 * std::cos(x) + 0.14128 * std::cos(2.0 * x) - 0.01168 * std::cos(3.0 * x);
        const double v = sinc * w;
        s.taps[size_t(i)] = float(v);
        sum += v;
    }
    if (sum > 0.0) {
        const float inv = float(1.0 / sum);
        for (float& t : s.taps) t *= inv;
    }
    s.history.assign(size_t(ntaps - 1), {0.0f, 0.0f});
    s.phase = 0;
    return s;
}

void DspDdc::configure(double inputSampleRate, double shiftHz) {
    if (inputSampleRate < 1000.0) inputSampleRate = 48000.0;
    const bool rateChanged = std::abs(inputSampleRate - inRate_) > 0.5;
    inRate_ = inputSampleRate;
    setShiftHz(shiftHz);
    if (rateChanged || channelLpf_.taps.empty()) {
        rebuildChain();
    }
}

void DspDdc::setShiftHz(double shiftHz) {
    shiftHz_ = shiftHz;
    const double rad = -kTwoPi * shiftHz_ / inRate_;
    ncoStep_ = std::complex<double>(std::cos(rad), std::sin(rad));
}

void DspDdc::setChannelBandwidthHz(double halfBwHz) {
    halfBwHz = std::clamp(halfBwHz, 3000.0, 15000.0);
    if (std::abs(halfBwHz - chanHalfBwHz_) > 1.0) {
        chanHalfBwHz_ = halfBwHz;
        channelLpf_ = makeFirStage(1, chanHalfBwHz_ / kTargetRate, 129);
    }
}

void DspDdc::reset() {
    ncoPhase_ = {1.0, 0.0};
    ncoSampleCounter_ = 0;
    for (auto& s : stages_) {
        std::fill(s.history.begin(), s.history.end(), std::complex<float>{0.0f, 0.0f});
        s.phase = 0;
    }
    std::fill(channelLpf_.history.begin(), channelLpf_.history.end(), std::complex<float>{0.0f, 0.0f});
    channelLpf_.phase = 0;
    if (resampler_) {
        speex_resampler_reset_mem(resampler_);
    }
}

void DspDdc::rebuildChain() {
    stages_.clear();
    // 129-tap DRM channel LPF at 48 kHz keeps +/-5 kHz DRM flat while rejecting adjacent AM carriers.
    channelLpf_ = makeFirStage(1, chanHalfBwHz_ / kTargetRate, 129);
    double cur = inRate_;
    // Cascade clean windowed-sinc FIR decimation stages until <= 192 kHz,
    // leaving plenty of guard bandwidth around the +/-5 kHz DRM signal.
    while (cur > 192000.0 + 1.0) {
        int factor = 2;
        if (cur >= 960000.0 && std::fmod(cur, 10.0) == 0.0 && cur / 10.0 >= 48000.0) {
            factor = 10;
        } else if (cur >= 480000.0 && std::fmod(cur, 5.0) == 0.0 && cur / 5.0 >= 48000.0) {
            factor = 5;
        } else if (cur >= 384000.0 && std::fmod(cur, 4.0) == 0.0 && cur / 4.0 >= 48000.0) {
            factor = 4;
        } else if (cur >= 192000.0 && std::fmod(cur, 3.0) == 0.0 && cur / 3.0 >= 48000.0) {
            factor = 3;
        }
        const double cutoff = std::min(0.42 / double(factor), 0.45);
        stages_.push_back(makeFirStage(factor, cutoff));
        cur /= double(factor);
    }
    resampInRate_ = cur;

    if (resampler_) {
        speex_resampler_destroy(resampler_);
        resampler_ = nullptr;
    }

    const uint32_t inHz = uint32_t(std::llround(resampInRate_));
    const uint32_t outHz = uint32_t(kTargetRate);
    if (inHz != outHz) {
        int err = 0;
        resampler_ = speex_resampler_init(2, inHz, outHz, 6, &err);
        if (err != RESAMPLER_ERR_SUCCESS && resampler_) {
            speex_resampler_destroy(resampler_);
            resampler_ = nullptr;
        }
    }
}

void DspDdc::process(const std::complex<float>* in, size_t count, std::vector<std::complex<float>>& out48) {
    out48.clear();
    if (!in || count == 0) return;

    const bool needMix = std::abs(shiftHz_) > 1e-3;
    const std::complex<float>* curPtr = in;
    size_t curCount = count;

    if (needMix) {
        stageBufA_.resize(count);
        for (size_t i = 0; i < count; ++i) {
            const std::complex<double> x(in[i].real(), in[i].imag());
            const std::complex<double> y = x * ncoPhase_;
            stageBufA_[i] = std::complex<float>(float(y.real()), float(y.imag()));
            ncoPhase_ *= ncoStep_;
            if ((++ncoSampleCounter_ & 1023U) == 0) {
                const double mag = std::abs(ncoPhase_);
                if (mag > 0.0) ncoPhase_ /= mag;
            }
        }
        curPtr = stageBufA_.data();
    } else if (!stages_.empty()) {
        // Copy only if stages will mutate or overwrite stageBufA_
        stageBufA_.assign(in, in + count);
        curPtr = stageBufA_.data();
    }

    for (auto& st : stages_) {
        const size_t ntaps = st.taps.size();
        const size_t histLen = st.history.size();
        stageBufB_.clear();
        stageBufB_.reserve(curCount / size_t(st.factor) + 2);

        // Build contiguous work buffer [history | cur] in reusable scratch buffer
        stageWork_.resize(histLen + curCount);
        std::copy(st.history.begin(), st.history.end(), stageWork_.begin());
        std::copy(curPtr, curPtr + curCount, stageWork_.begin() + std::ptrdiff_t(histLen));

        for (size_t i = 0; i < curCount; ++i) {
            if (st.phase == 0) {
                float accR = 0.0f;
                float accI = 0.0f;
                const size_t base = i + histLen - (ntaps - 1);
                for (size_t k = 0; k < ntaps; ++k) {
                    const float w = st.taps[k];
                    const auto& s = stageWork_[base + k];
                    accR += w * s.real();
                    accI += w * s.imag();
                }
                stageBufB_.emplace_back(accR, accI);
            }
            st.phase = (st.phase + 1) % st.factor;
        }

        const size_t startTail = stageWork_.size() - histLen;
        std::copy(stageWork_.begin() + std::ptrdiff_t(startTail), stageWork_.end(), st.history.begin());

        stageBufA_.swap(stageBufB_);
        curPtr = stageBufA_.data();
        curCount = stageBufA_.size();
        if (curCount == 0) return;
    }

    if (!resampler_) {
        out48.assign(curPtr, curPtr + curCount);
    } else {
        const double ratio = kTargetRate / resampInRate_;
        const size_t maxOut = size_t(std::ceil(double(curCount) * ratio)) + 32;
        out48.resize(maxOut);

        spx_uint32_t inFrames = spx_uint32_t(curCount);
        spx_uint32_t outFrames = spx_uint32_t(maxOut);
        speex_resampler_process_interleaved_float(
            resampler_,
            reinterpret_cast<const float*>(curPtr),
            &inFrames,
            reinterpret_cast<float*>(out48.data()),
            &outFrames
        );
        out48.resize(size_t(outFrames));
    }

    if (out48.empty() || channelLpf_.taps.empty()) return;
    const size_t ntaps = channelLpf_.taps.size();
    const size_t histLen = channelLpf_.history.size();
    const size_t nOut = out48.size();
    chanWork_.resize(histLen + nOut);
    std::copy(channelLpf_.history.begin(), channelLpf_.history.end(), chanWork_.begin());
    std::copy(out48.begin(), out48.end(), chanWork_.begin() + std::ptrdiff_t(histLen));
    for (size_t i = 0; i < nOut; ++i) {
        float accR = 0.0f;
        float accI = 0.0f;
        const size_t base = i + histLen - (ntaps - 1);
        for (size_t k = 0; k < ntaps; ++k) {
            const float w = channelLpf_.taps[k];
            const auto& s = chanWork_[base + k];
            accR += w * s.real();
            accI += w * s.imag();
        }
        out48[i] = {accR, accI};
    }
    const size_t tailStart = chanWork_.size() - histLen;
    std::copy(chanWork_.begin() + std::ptrdiff_t(tailStart), chanWork_.end(), channelLpf_.history.begin());
}

} // namespace player
