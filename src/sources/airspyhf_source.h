#pragma once

#include "iq_source.h"

#include <atomic>
#include <mutex>
#include <string>

namespace player {

class AirspyHfSource : public IqSource {
public:
    explicit AirspyHfSource(AirspyHfConfig cfg);
    ~AirspyHfSource() override;

    const char* name() const override { return "Airspy HF+"; }
    bool start(IqCallback cb) override;
    void stop() override;

    bool setFrequency(double hz) override;
    bool setGain(double gainDb) override;

    double sampleRate() const override { return cfg_.sampleRate; }
    double frequency() const override { return cfg_.centerHz; }
    bool isRunning() const override { return running_.load(std::memory_order_relaxed); }
    std::string statusText() const override;

    static bool isAvailable();
    static std::vector<uint64_t> listDevices();

private:
    struct Transfer {
        void* device;
        void* ctx;
        std::complex<float>* samples;
        int sample_count;
        uint64_t dropped_samples;
    };
    static int rxCallback(Transfer* transfer);
    void setStatus(const std::string& s);

    AirspyHfConfig cfg_;
    IqCallback cb_;
    void* dev_ = nullptr;
    std::atomic<bool> running_{false};
    mutable std::mutex statusMtx_;
    std::string status_{"Idle"};
};

} // namespace player
