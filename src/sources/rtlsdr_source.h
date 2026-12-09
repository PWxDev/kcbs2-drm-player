#pragma once

#include "iq_source.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace player {

class RtlSdrSource : public IqSource {
public:
    explicit RtlSdrSource(RtlSdrConfig cfg);
    ~RtlSdrSource() override;

    const char* name() const override { return "RTL-SDR"; }
    bool start(IqCallback cb) override;
    void stop() override;

    bool setFrequency(double hz) override;
    bool setGain(double gainDb) override;

    double sampleRate() const override { return cfg_.sampleRate; }
    double frequency() const override { return cfg_.centerHz; }
    bool isRunning() const override { return running_.load(std::memory_order_relaxed); }
    std::string statusText() const override;

    static bool isAvailable();
    static std::vector<std::string> listDevices();

private:
    static void asyncCb(unsigned char* buf, uint32_t len, void* ctx);
    void setStatus(const std::string& s);

    RtlSdrConfig cfg_;
    IqCallback cb_;
    void* dev_ = nullptr;
    std::atomic<bool> running_{false};
    std::thread worker_;
    mutable std::mutex statusMtx_;
    std::string status_{"Idle"};
};

} // namespace player
