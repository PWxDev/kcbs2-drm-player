#pragma once

#include "iq_source.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace player {

class FileSource : public IqSource {
public:
    explicit FileSource(FileSourceConfig cfg);
    ~FileSource() override;

    const char* name() const override { return "IQ File"; }
    bool start(IqCallback cb) override;
    void stop() override;

    bool setFrequency(double hz) override;
    bool setGain(double gainDb) override;

    double sampleRate() const override { return sampleRate_.load(std::memory_order_relaxed); }
    double frequency() const override { return centerHz_.load(std::memory_order_relaxed); }
    bool isRunning() const override { return running_.load(std::memory_order_relaxed); }

    bool isSeekable() const override { return true; }
    float progress() const override { return progress_.load(std::memory_order_relaxed); }
    bool seek(float norm01) override;
    void setPaused(bool paused) override { paused_.store(paused, std::memory_order_relaxed); }
    bool isPaused() const override { return paused_.load(std::memory_order_relaxed); }
    void setLoop(bool loop) override { loop_.store(loop, std::memory_order_relaxed); }
    void setPlaybackSpeed(float speed) override { speed_.store(speed, std::memory_order_relaxed); }

    void setEofCallback(std::function<void()> cb) { eofCb_ = std::move(cb); }
    std::string statusText() const override;

    static bool isSndfileAvailable();

private:
    enum class Format { Cf32, Cs16, Cs8, Cu8, Sndfile };

    Format format() const;
    void runLoop();
    void setStatus(const std::string& s);

    FileSourceConfig cfg_;
    IqCallback cb_;
    std::function<void()> eofCb_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> loop_{true};
    std::atomic<float> speed_{1.0f};
    std::atomic<float> progress_{0.0f};
    std::atomic<double> sampleRate_{48000.0};
    std::atomic<double> centerHz_{3205000.0};
    std::atomic<double> gain_{1.0};

    std::mutex seekMtx_;
    bool seekPending_ = false;
    float seekTarget_ = 0.0f;

    std::thread worker_;
    mutable std::mutex statusMtx_;
    std::string status_{"Idle"};
};

} // namespace player
