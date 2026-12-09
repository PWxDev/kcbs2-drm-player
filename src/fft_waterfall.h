#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

struct fftwf_plan_s;

namespace player {

// Thread-safe real-time 2048-point FFT + 512-row RGBA waterfall engine.
class FftWaterfall {
public:
    static constexpr int kFftSize = 2048;
    static constexpr int kWfRows = 512;

    FftWaterfall();
    ~FftWaterfall();

    FftWaterfall(const FftWaterfall&) = delete;
    FftWaterfall& operator=(const FftWaterfall&) = delete;

    void setDisplayRange(float minDb, float maxDb);
    void setSmoothing(float alpha);
    void reset();

    void pushSamples(const std::complex<float>* samples, size_t count, double sampleRate, double centerHz);

    struct Snapshot {
        std::vector<float> spectrumDb;      // kFftSize bins, DC-centered
        std::vector<uint32_t> waterfallRgba; // kFftSize * kWfRows, newest row at top (row 0)
        double sampleRate = 48000.0;
        double centerHz = 0.0;
        float minDb = -110.0f;
        float maxDb = -10.0f;
        uint64_t frameCount = 0;
    };

    Snapshot snapshot() const;

private:
    void computeFrame();
    uint32_t dbToRgba(float db) const;

    fftwf_plan_s* plan_ = nullptr;
    std::complex<float>* fftIn_ = nullptr;
    std::complex<float>* fftOut_ = nullptr;
    std::vector<float> window_;
    float windowNorm_ = 1.0f;

    std::vector<std::complex<float>> accum_;
    size_t strideSkip_ = 0;

    mutable std::mutex mtx_;
    std::vector<float> smoothedDb_;
    std::vector<uint32_t> wfRing_;
    int wfHead_ = 0;
    uint64_t frameCount_ = 0;
    double sampleRate_ = 48000.0;
    double centerHz_ = 0.0;
    float minDb_ = -110.0f;
    float maxDb_ = -10.0f;
    float smoothAlpha_ = 0.35f;
    uint32_t lut_[256]{};
};

} // namespace player
