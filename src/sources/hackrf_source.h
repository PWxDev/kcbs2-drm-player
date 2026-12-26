#pragma once

#include "iq_source.h"

#include <atomic>
#include <mutex>
#include <string>

namespace player {

class HackRfSource : public IqSource {
public:
    explicit HackRfSource(HackRfConfig cfg);
    ~HackRfSource() override;

    const char* name() const override { return "HackRF One"; }
    bool start(IqCallback cb) override;
    void stop() override;

    bool setFrequency(double hz) override;
    bool setGain(double gainDb) override;

    double sampleRate() const override { return cfg_.sampleRate; }
    double frequency() const override { return cfg_.centerHz; }
    bool isRunning() const override { return running_.load(std::memory_order_relaxed); }
    std::string statusText() const override;

    static bool isAvailable();
    static std::string availabilityError();
    static std::vector<std::string> listDevices();

private:
    struct Transfer {
        void* device;
        uint8_t* buffer;
        int buffer_length;
        int valid_length;
        void* rx_ctx;
        void* tx_ctx;
    };
    static int rxCallback(Transfer* transfer);
    void setStatus(const std::string& s);

    HackRfConfig cfg_;
    IqCallback cb_;
    void* dev_ = nullptr;
    std::atomic<bool> running_{false};
    mutable std::mutex statusMtx_;
    std::string status_{"Idle"};
};

} // namespace player
