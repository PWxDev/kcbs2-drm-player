#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace player {

struct AudioDeviceInfo {
    int index = -1; // -1 = system default
    std::string name;
};

// Stereo 48 kHz PortAudio sink with lock-protected ring buffer + optional WAV recorder.
class AudioOut {
public:
    AudioOut();
    ~AudioOut();

    AudioOut(const AudioOut&) = delete;
    AudioOut& operator=(const AudioOut&) = delete;

    static std::vector<AudioDeviceInfo> listOutputDevices();
    void setOutputDevice(int deviceIndex) { deviceIndex_.store(deviceIndex, std::memory_order_relaxed); }
    int outputDevice() const { return deviceIndex_.load(std::memory_order_relaxed); }

    bool start();
    void stop();
    void clearBuffer();

    void pushPcm(const std::array<float, 2>* frames, size_t count);

    void setVolume(float v) { volume_.store(v, std::memory_order_relaxed); }
    float volume() const { return volume_.load(std::memory_order_relaxed); }
    void setMuted(bool m) { muted_.store(m, std::memory_order_relaxed); }
    bool muted() const { return muted_.load(std::memory_order_relaxed); }

    bool startWavRecording(const std::string& path);
    void stopWavRecording();
    bool isRecording() const { return recording_.load(std::memory_order_relaxed); }
    std::string recordingPath() const;

    std::string statusText() const;
    unsigned underruns() const { return underruns_.load(std::memory_order_relaxed); }
    unsigned overflows() const { return overflows_.load(std::memory_order_relaxed); }
    size_t bufferedFrames() const;

private:
    static int paCallback(const void* input, void* output, unsigned long frameCount,
                          const void* timeInfo, unsigned long statusFlags, void* userData);
    void renderFrames(float* out, unsigned long frameCount);

    void* stream_ = nullptr;
    bool paInitialized_ = false;
    std::atomic<bool> running_{false};

    mutable std::mutex ringMtx_;
    std::vector<float> ring_;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t size_ = 0;

    std::atomic<int> deviceIndex_{-1};
    std::atomic<float> volume_{0.85f};
    std::atomic<bool> muted_{false};
    std::atomic<unsigned> underruns_{0};
    std::atomic<unsigned> overflows_{0};

    mutable std::mutex wavMtx_;
    std::FILE* wavFile_ = nullptr;
    std::string wavPath_;
    uint64_t wavDataBytes_ = 0;
    std::atomic<bool> recording_{false};

    mutable std::mutex statusMtx_;
    std::string status_{"Audio stopped"};
};

} // namespace player
