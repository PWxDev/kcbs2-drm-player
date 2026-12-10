#include "fft_waterfall.h"

#include <fftw3.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace player {

namespace {
uint32_t packRgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    return uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24);
}
} // namespace

FftWaterfall::FftWaterfall() {
    fftIn_ = reinterpret_cast<std::complex<float>*>(fftwf_malloc(sizeof(std::complex<float>) * kFftSize));
    fftOut_ = reinterpret_cast<std::complex<float>*>(fftwf_malloc(sizeof(std::complex<float>) * kFftSize));
    plan_ = fftwf_plan_dft_1d(
        kFftSize,
        reinterpret_cast<fftwf_complex*>(fftIn_),
        reinterpret_cast<fftwf_complex*>(fftOut_),
        FFTW_FORWARD,
        FFTW_ESTIMATE
    );

    window_.resize(kFftSize);
    double wsum = 0.0;
    for (int i = 0; i < kFftSize; ++i) {
        const float w = 0.5f * (1.0f - std::cos(2.0f * float(M_PI) * float(i) / float(kFftSize - 1)));
        window_[size_t(i)] = w;
        wsum += double(w) * double(w);
    }
    windowNorm_ = float(wsum);

    smoothedDb_.assign(kFftSize, -110.0f);
    wfRing_.assign(size_t(kFftSize) * size_t(kWfRows), packRgba(3, 5, 12));
    accum_.reserve(kFftSize * 2);

    // Deep blue-black noise floor -> royal blue -> warm yellow -> orange -> crimson red peaks
    struct Stop { float t; uint8_t r, g, b; };
    static constexpr Stop kStops[] = {
        {0.00f,   3,   5,  12},
        {0.20f,   7,  19,  51},
        {0.42f,  15,  46, 117},
        {0.60f,  28,  86, 181},
        {0.76f, 242, 201,  46},
        {0.88f, 245, 106,  20},
        {0.96f, 224,  31,  26},
        {1.00f, 255, 244, 194}
    };
    for (int i = 0; i < 256; ++i) {
        const float t = float(i) / 255.0f;
        int s = 0;
        while (s + 1 < int(sizeof(kStops) / sizeof(kStops[0])) && t > kStops[s + 1].t) ++s;
        const Stop& a = kStops[s];
        const Stop& b = kStops[std::min(s + 1, int(sizeof(kStops) / sizeof(kStops[0])) - 1)];
        const float u = (b.t > a.t) ? std::clamp((t - a.t) / (b.t - a.t), 0.0f, 1.0f) : 0.0f;
        const uint8_t r = uint8_t(a.r + u * (b.r - a.r));
        const uint8_t g = uint8_t(a.g + u * (b.g - a.g));
        const uint8_t bl = uint8_t(a.b + u * (b.b - a.b));
        lut_[i] = packRgba(r, g, bl);
    }
}

FftWaterfall::~FftWaterfall() {
    if (plan_) fftwf_destroy_plan(plan_);
    if (fftIn_) fftwf_free(fftIn_);
    if (fftOut_) fftwf_free(fftOut_);
}

void FftWaterfall::setDisplayRange(float minDb, float maxDb) {
    std::lock_guard<std::mutex> lk(mtx_);
    minDb_ = std::min(minDb, maxDb - 5.0f);
    maxDb_ = maxDb;
}

void FftWaterfall::setSmoothing(float alpha) {
    std::lock_guard<std::mutex> lk(mtx_);
    smoothAlpha_ = std::clamp(alpha, 0.05f, 1.0f);
}

void FftWaterfall::reset() {
    std::lock_guard<std::mutex> lk(mtx_);
    accum_.clear();
    strideSkip_ = 0;
    std::fill(smoothedDb_.begin(), smoothedDb_.end(), minDb_);
    std::fill(wfRing_.begin(), wfRing_.end(), packRgba(3, 5, 12));
    wfHead_ = 0;
    frameCount_ = 0;
}

uint32_t FftWaterfall::dbToRgba(float db) const {
    const float norm = std::clamp((db - minDb_) / std::max(1.0f, maxDb_ - minDb_), 0.0f, 1.0f);
    return lut_[int(norm * 255.0f + 0.5f)];
}

void FftWaterfall::pushSamples(const std::complex<float>* samples, size_t count, double sampleRate, double centerHz) {
    if (!samples || count == 0) return;

    {
        std::lock_guard<std::mutex> lk(mtx_);
        sampleRate_ = sampleRate;
        centerHz_ = centerHz;
    }

    // Target ~30 waterfall rows per second regardless of input rate (48 kHz .. 4 MSPS).
    const size_t stepSamples = std::max<size_t>(kFftSize, size_t(sampleRate / 30.0));
    size_t i = 0;
    while (i < count) {
        if (strideSkip_ > 0) {
            const size_t take = std::min(strideSkip_, count - i);
            i += take;
            strideSkip_ -= take;
            continue;
        }
        const size_t need = size_t(kFftSize) - accum_.size();
        const size_t take = std::min(need, count - i);
        accum_.insert(accum_.end(), samples + i, samples + i + take);
        i += take;
        if (accum_.size() == size_t(kFftSize)) {
            computeFrame();
            accum_.clear();
            strideSkip_ = (stepSamples > size_t(kFftSize)) ? (stepSamples - size_t(kFftSize)) : 0;
        }
    }
}

void FftWaterfall::computeFrame() {
    for (int i = 0; i < kFftSize; ++i) {
        fftIn_[i] = accum_[size_t(i)] * window_[size_t(i)];
    }
    fftwf_execute(plan_);

    std::lock_guard<std::mutex> lk(mtx_);
    wfHead_ = (wfHead_ - 1 + kWfRows) % kWfRows;
    uint32_t* rowPtr = wfRing_.data() + size_t(wfHead_) * size_t(kFftSize);

    const float alpha = smoothAlpha_;
    const float invNorm = 1.0f / windowNorm_;
    for (int i = 0; i < kFftSize; ++i) {
        const int srcIdx = (i + kFftSize / 2) & (kFftSize - 1);
        const float re = fftOut_[srcIdx].real();
        const float im = fftOut_[srcIdx].imag();
        const float p = (re * re + im * im) * invNorm;
        const float db = 10.0f * std::log10(std::max(p, 1e-13f));
        float& sm = smoothedDb_[size_t(i)];
        if (frameCount_ == 0) sm = db;
        else sm = (1.0f - alpha) * sm + alpha * db;
        const float wfDb = (frameCount_ == 0) ? db : (0.55f * db + 0.45f * sm);
        rowPtr[i] = dbToRgba(wfDb);
    }
    ++frameCount_;
}

FftWaterfall::Snapshot FftWaterfall::snapshot() const {
    std::lock_guard<std::mutex> lk(mtx_);
    Snapshot out;
    out.spectrumDb.resize(smoothedDb_.size());
    const size_t n = smoothedDb_.size();
    for (size_t i = 0; i < n; ++i) {
        const float prev = smoothedDb_[i > 0 ? (i - 1) : 0];
        const float cur = smoothedDb_[i];
        const float next = smoothedDb_[i + 1 < n ? (i + 1) : (n - 1)];
        out.spectrumDb[i] = 0.2f * prev + 0.6f * cur + 0.2f * next;
    }
    out.waterfallRgba.resize(wfRing_.size());
    // Copy newest row first (top of waterfall)
    const size_t rowBytes = size_t(kFftSize) * sizeof(uint32_t);
    for (int r = 0; r < kWfRows; ++r) {
        const int ringRow = (wfHead_ + r) % kWfRows;
        std::memcpy(
            out.waterfallRgba.data() + size_t(r) * size_t(kFftSize),
            wfRing_.data() + size_t(ringRow) * size_t(kFftSize),
            rowBytes
        );
    }
    out.sampleRate = sampleRate_;
    out.centerHz = centerHz_;
    out.minDb = minDb_;
    out.maxDb = maxDb_;
    out.frameCount = frameCount_;
    return out;
}

} // namespace player
