#pragma once

#include "audio_out.h"
#include "dsp_ddc.h"
#include "engine.h"
#include "fft_waterfall.h"
#include "sources/iq_source.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace player {

struct TextLogEntry {
    std::string timestamp;
    std::string body;
};

struct UiSnapshot {
    bool running = false;
    std::string sourceName;
    std::string sourceStatus;
    double sampleRate = 48000.0;
    double centerHz = 3205000.0;
    double tuneOffsetHz = 0.0;
    bool seekable = false;
    bool paused = false;
    float progress = 0.0f;

    drm::Status drmStatus;
    FftWaterfall::Snapshot fft;

    std::vector<std::array<uint8_t, 4>> evsHistory; // up to 120 recent columns (4 roles each)
    uint64_t evsTotalFrames = 0;
    uint64_t evsHq = 0;
    uint64_t evsTcx = 0;
    uint64_t evsAcelp = 0;
    uint64_t evsInact = 0;
    uint64_t evsDecoded = 0;

    std::string latestTextHeader;
    std::string latestKoreanText;
    std::vector<TextLogEntry> textLog;

    std::string audioStatus;
    bool recordingWav = false;
    std::string recordingPath;
    uint64_t clippedSamples = 0;
    double outputRms = 0.0;
    uint64_t inputChunksDropped = 0;
};

class PlayerController {
public:
    PlayerController();
    ~PlayerController();

    PlayerController(const PlayerController&) = delete;
    PlayerController& operator=(const PlayerController&) = delete;

    bool startFile(const FileSourceConfig& cfg, bool enableAudio = true, std::optional<double> initialTuneOffsetHz = std::nullopt);
    bool startRtlSdr(const RtlSdrConfig& cfg, bool enableAudio = true, std::optional<double> initialTuneOffsetHz = std::nullopt);
    bool startUhd(const UhdConfig& cfg, bool enableAudio = true, std::optional<double> initialTuneOffsetHz = std::nullopt);
    bool startAirspyHf(const AirspyHfConfig& cfg, bool enableAudio = true, std::optional<double> initialTuneOffsetHz = std::nullopt);
    bool startHackRf(const HackRfConfig& cfg, bool enableAudio = true, std::optional<double> initialTuneOffsetHz = std::nullopt);
    bool startNetwork(const NetIqConfig& cfg, bool enableAudio = true, std::optional<double> initialTuneOffsetHz = std::nullopt);
    void stop();

    void setCenterFrequency(double hz);
    void setDisplayCenterHz(double hz) { centerHz_.store(hz, std::memory_order_relaxed); }
    void setLoOffsetHz(double hz, bool applyToSource = true);
    void setTuneOffsetHz(double offsetHz);
    void setChannelBandwidthHz(double halfBwHz);
    void setGainDb(double gainDb);
    void setPaused(bool paused);
    void setLoop(bool loop);
    void setPlaybackSpeed(float speed);
    void seek(float norm01);

    void setAudioVolume(float v) { audio_.setVolume(v); }
    void setAudioMuted(bool m) { audio_.setMuted(m); }
    void setAudioOutputDevice(int deviceIndex);
    int audioOutputDevice() const { return audio_.outputDevice(); }
    bool startWavRecording(const std::string& path) { return audio_.startWavRecording(path); }
    void stopWavRecording() { audio_.stopWavRecording(); }
    std::string recordingPath() const { return audio_.recordingPath(); }
    void setFftRange(float minDb, float maxDb) { fft_.setDisplayRange(minDb, maxDb); }

    UiSnapshot snapshot() const;
    bool isRunning() const { return running_.load(std::memory_order_relaxed); }

private:
    struct IqChunk {
        std::vector<std::complex<float>> samples;
        double sampleRate = 48000.0;
    };

    bool startWithSource(std::unique_ptr<IqSource> src, double centerHz, bool enableAudio,
                         std::optional<double> initialTuneOffsetHz = std::nullopt);
    void onIqData(const std::complex<float>* samples, size_t count, double sampleRate);
    void decoderWorker();
    void updateTextAndMetrics(const drm::Status& st);

    DspDdc ddc_;
    FftWaterfall fft_;
    AudioOut audio_;
    std::unique_ptr<IqSource> source_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stopWorker_{false};
    std::atomic<bool> audioEnabled_{true};
    std::atomic<bool> blockOnFullQueue_{false};
    std::atomic<double> centerHz_{3205000.0};
    std::atomic<double> loOffsetHz_{0.0};
    std::atomic<double> tuneOffsetHz_{0.0};
    std::atomic<double> chanHalfBwHz_{7500.0};
    std::atomic<uint64_t> queueDrops_{0};

    std::mutex queueMtx_;
    std::condition_variable queueCv_;
    std::deque<IqChunk> queue_;
    std::thread worker_;

    mutable std::mutex stateMtx_;
    drm::Status lastStatus_;
    std::deque<std::array<uint8_t, 4>> evsHistory_;
    std::vector<uint8_t> evsAccum_;
    uint64_t evsTotalFrames_ = 0;
    uint64_t evsHq_ = 0;
    uint64_t evsTcx_ = 0;
    uint64_t evsAcelp_ = 0;
    uint64_t evsInact_ = 0;
    uint64_t evsDecoded_ = 0;

    std::string latestTextHeader_;
    std::string latestKoreanText_;
    std::string lastRecordedBody_;
    std::deque<TextLogEntry> textLog_;

    uint64_t clippedSamples_ = 0;
    double energySum_ = 0.0;
    uint64_t pcmTotal_ = 0;
};

} // namespace player
