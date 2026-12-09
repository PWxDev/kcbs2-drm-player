#pragma once

#include "iq_source.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace player {

class UhdSource : public IqSource {
public:
    explicit UhdSource(UhdConfig cfg);
    ~UhdSource() override;

    const char* name() const override { return "USRP B210 (UHD)"; }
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
    void runLoop();
    void setStatus(const std::string& s);

    UhdConfig cfg_;
    IqCallback cb_;
    void* usrp_ = nullptr;
    void* streamer_ = nullptr;
    void* md_ = nullptr;
    std::mutex ctrlMtx_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::thread worker_;
    mutable std::mutex statusMtx_;
    std::string status_{"Idle"};
};

} // namespace player
