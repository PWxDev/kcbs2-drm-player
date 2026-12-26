// SPDX-License-Identifier: GPL-2.0-or-later
// KCBS2 DRM Player | PWxDev | https://github.com/PWxDev/kcbs2-drm-player
#include "audio_out.h"

#include <portaudio.h>
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace player {

namespace {
constexpr int kAudioRate = 48000;
constexpr size_t kRingCapacityFrames = 48000 * 2; // 2 seconds max stereo buffer

std::FILE* openExclusiveWavFile(const std::string& requestedPath, std::string& outFinalPath) {
    namespace fs = std::filesystem;
    const auto p = fs::u8path(requestedPath);
    const fs::path parent = p.parent_path();
    const std::string stem = p.stem().u8string();
    const std::string ext = p.has_extension() ? p.extension().u8string() : ".wav";
    for (int idx = 1; idx < 10000; ++idx) {
        const std::string cand = (idx == 1)
            ? requestedPath
            : (parent / fs::u8path(stem + "_" + std::to_string(idx) + ext)).u8string();
#ifdef _WIN32
        const int fd = ::_wopen(fs::u8path(cand).c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
        if (fd >= 0) {
            std::FILE* fp = ::_fdopen(fd, "wb");
            if (!fp) {
                ::_close(fd);
                return nullptr;
            }
            outFinalPath = cand;
            return fp;
        }
#else
        const int fd = ::open(cand.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd >= 0) {
            std::FILE* fp = ::fdopen(fd, "wb");
            if (!fp) {
                ::close(fd);
                return nullptr;
            }
            outFinalPath = cand;
            return fp;
        }
#endif
        if (errno != EEXIST) {
            return nullptr;
        }
    }
    return nullptr;
}

struct ScopedStderrSilence {
#ifdef __linux__
    int savedFd = -1;
    ScopedStderrSilence() {
        const int devNull = ::open("/dev/null", O_WRONLY);
        if (devNull >= 0) {
            savedFd = ::dup(STDERR_FILENO);
            if (savedFd >= 0) {
                ::dup2(devNull, STDERR_FILENO);
            }
            ::close(devNull);
        }
    }
    ~ScopedStderrSilence() {
        if (savedFd >= 0) {
            ::dup2(savedFd, STDERR_FILENO);
            ::close(savedFd);
        }
    }
#endif
};
} // namespace

AudioOut::AudioOut() : ring_(kRingCapacityFrames * 2, 0.0f) {}

AudioOut::~AudioOut() {
    stopWavRecording();
    stop();
}

std::vector<AudioDeviceInfo> AudioOut::listOutputDevices() {
    std::vector<AudioDeviceInfo> out;
    out.push_back({-1, "System Default"});
    bool needTerm = false;
    PaDeviceIndex cnt = Pa_GetDeviceCount();
    if (cnt == paNotInitialized) {
        PaError err = paNoError;
        {
            ScopedStderrSilence quiet;
            err = Pa_Initialize();
        }
        if (err != paNoError) return out;
        needTerm = true;
        cnt = Pa_GetDeviceCount();
    }
    for (PaDeviceIndex i = 0; i < cnt; ++i) {
        const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
        if (info && info->maxOutputChannels >= 2) {
            out.push_back({int(i), info->name ? info->name : ("Audio #" + std::to_string(i))});
        }
    }
    if (needTerm) {
        Pa_Terminate();
    }
    return out;
}

int AudioOut::paCallback(const void*, void* output, unsigned long frameCount,
                         const void*, unsigned long, void* userData) {
    auto* self = static_cast<AudioOut*>(userData);
    self->renderFrames(static_cast<float*>(output), frameCount);
    return paContinue;
}

void AudioOut::renderFrames(float* out, unsigned long frameCount) {
    const float vol = muted_.load(std::memory_order_relaxed) ? 0.0f : volume_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(ringMtx_);
    const size_t avail = size_;
    const size_t take = std::min(size_t(frameCount), avail);
    for (size_t i = 0; i < take; ++i) {
        const size_t idx = (head_ + i) % kRingCapacityFrames;
        out[2 * i] = std::clamp(ring_[2 * idx] * vol, -1.0f, 1.0f);
        out[2 * i + 1] = std::clamp(ring_[2 * idx + 1] * vol, -1.0f, 1.0f);
    }
    head_ = (head_ + take) % kRingCapacityFrames;
    size_ -= take;
    if (take < size_t(frameCount)) {
        std::memset(out + take * 2, 0, (size_t(frameCount) - take) * 2 * sizeof(float));
        if (avail == 0 && running_) {
            underruns_.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

bool AudioOut::start() {
    if (running_ && stream_ && Pa_IsStreamActive(static_cast<PaStream*>(stream_)) == 1) return true;
    if (stream_) stop();
    if (!paInitialized_) {
        PaError err = paNoError;
        {
            ScopedStderrSilence quiet;
            err = Pa_Initialize();
        }
        if (err != paNoError) {
            std::lock_guard<std::mutex> lk(statusMtx_);
            status_ = std::string("PortAudio init failed: ") + Pa_GetErrorText(err);
            return false;
        }
        paInitialized_ = true;
    }

    PaStream* s = nullptr;
    PaError err = paInvalidDevice;
    const int devIdx = deviceIndex_.load(std::memory_order_relaxed);
    std::string devLabel = "Default";
    if (devIdx >= 0 && devIdx < Pa_GetDeviceCount()) {
        const PaDeviceInfo* info = Pa_GetDeviceInfo(devIdx);
        if (info && info->maxOutputChannels >= 2) {
            PaStreamParameters outParams{};
            outParams.device = devIdx;
            outParams.channelCount = 2;
            outParams.sampleFormat = paFloat32;
            outParams.suggestedLatency = info->defaultLowOutputLatency;
            outParams.hostApiSpecificStreamInfo = nullptr;
            err = Pa_OpenStream(
                &s,
                nullptr,
                &outParams,
                double(kAudioRate),
                1024,
                paNoFlag,
                reinterpret_cast<PaStreamCallback*>(&AudioOut::paCallback),
                this
            );
            if (err == paNoError && info->name) {
                devLabel = info->name;
            }
        }
    }
    if (err != paNoError) {
        if (devIdx >= 0) devLabel = "Default (selected device unavailable)";
        err = Pa_OpenDefaultStream(
            &s,
            0,
            2,
            paFloat32,
            double(kAudioRate),
            1024,
            reinterpret_cast<PaStreamCallback*>(&AudioOut::paCallback),
            this
        );
        devLabel = "Default";
    }
    if (err != paNoError) {
        std::lock_guard<std::mutex> lk(statusMtx_);
        status_ = std::string("PortAudio open failed: ") + Pa_GetErrorText(err);
        return false;
    }

    const PaError serr = Pa_StartStream(s);
    if (serr != paNoError) {
        Pa_CloseStream(s);
        std::lock_guard<std::mutex> lk(statusMtx_);
        status_ = std::string("PortAudio start failed: ") + Pa_GetErrorText(serr);
        return false;
    }

    stream_ = s;
    running_ = true;
    {
        std::lock_guard<std::mutex> lk(statusMtx_);
        status_ = "48 kHz (" + devLabel + ")";
    }
    return true;
}

void AudioOut::stop() {
    if (stream_) {
        Pa_StopStream(static_cast<PaStream*>(stream_));
        Pa_CloseStream(static_cast<PaStream*>(stream_));
        stream_ = nullptr;
    }
    running_ = false;
    if (paInitialized_) {
        Pa_Terminate();
        paInitialized_ = false;
    }
    clearBuffer();
    std::lock_guard<std::mutex> lk(statusMtx_);
    status_ = "Audio stopped";
}

void AudioOut::clearBuffer() {
    std::lock_guard<std::mutex> lk(ringMtx_);
    head_ = 0;
    tail_ = 0;
    size_ = 0;
}

void AudioOut::pushPcm(const std::array<float, 2>* frames, size_t count) {
    if (!frames || count == 0) return;

    {
        std::lock_guard<std::mutex> lk(ringMtx_);
        for (size_t i = 0; i < count; ++i) {
            if (size_ >= kRingCapacityFrames) {
                head_ = (head_ + 1) % kRingCapacityFrames;
                --size_;
                overflows_.fetch_add(1, std::memory_order_relaxed);
            }
            ring_[2 * tail_] = frames[i][0];
            ring_[2 * tail_ + 1] = frames[i][1];
            tail_ = (tail_ + 1) % kRingCapacityFrames;
            ++size_;
        }
    }

    if (recording_.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> wlk(wavMtx_);
        if (wavFile_) {
            std::vector<int16_t> pcm(count * 2);
            for (size_t i = 0; i < count; ++i) {
                pcm[2 * i] = int16_t(std::clamp(frames[i][0], -1.0f, 1.0f) * 32767.0f);
                pcm[2 * i + 1] = int16_t(std::clamp(frames[i][1], -1.0f, 1.0f) * 32767.0f);
            }
            const size_t written = std::fwrite(pcm.data(), sizeof(int16_t), pcm.size(), wavFile_);
            wavDataBytes_ += uint64_t(written * sizeof(int16_t));
        }
    }
}

bool AudioOut::startWavRecording(const std::string& path) {
    stopWavRecording();
    std::lock_guard<std::mutex> wlk(wavMtx_);
    std::string finalPath;
    wavFile_ = openExclusiveWavFile(path, finalPath);
    if (!wavFile_) return false;

    uint8_t hdr[44]{};
    std::memcpy(hdr, "RIFF", 4);
    std::memcpy(hdr + 8, "WAVEfmt ", 8);
    uint32_t fmtSize = 16;
    uint16_t audioFmt = 1;
    uint16_t channels = 2;
    uint32_t sr = 48000;
    uint32_t byteRate = 48000 * 2 * 2;
    uint16_t blockAlign = 4;
    uint16_t bps = 16;
    std::memcpy(hdr + 16, &fmtSize, 4);
    std::memcpy(hdr + 20, &audioFmt, 2);
    std::memcpy(hdr + 22, &channels, 2);
    std::memcpy(hdr + 24, &sr, 4);
    std::memcpy(hdr + 28, &byteRate, 4);
    std::memcpy(hdr + 32, &blockAlign, 2);
    std::memcpy(hdr + 34, &bps, 2);
    std::memcpy(hdr + 36, "data", 4);
    if (std::fwrite(hdr, 1, sizeof(hdr), wavFile_) != sizeof(hdr)) {
        std::fclose(wavFile_);
        wavFile_ = nullptr;
        return false;
    }
    wavPath_ = finalPath;
    wavDataBytes_ = 0;
    recording_.store(true, std::memory_order_relaxed);
    return true;
}

void AudioOut::stopWavRecording() {
    std::lock_guard<std::mutex> wlk(wavMtx_);
    recording_.store(false, std::memory_order_relaxed);
    if (wavFile_) {
        const uint32_t dataSz = uint32_t(std::min<uint64_t>(wavDataBytes_, 0x7FFFFFFFUL));
        const uint32_t riffSz = 36u + dataSz;
        std::fseek(wavFile_, 4, SEEK_SET);
        std::fwrite(&riffSz, 1, 4, wavFile_);
        std::fseek(wavFile_, 40, SEEK_SET);
        std::fwrite(&dataSz, 1, 4, wavFile_);
        std::fclose(wavFile_);
        wavFile_ = nullptr;
    }
}

std::string AudioOut::recordingPath() const {
    std::lock_guard<std::mutex> wlk(wavMtx_);
    return wavPath_;
}

std::string AudioOut::statusText() const {
    std::lock_guard<std::mutex> lk(statusMtx_);
    return status_;
}

size_t AudioOut::bufferedFrames() const {
    std::lock_guard<std::mutex> lk(ringMtx_);
    return size_;
}

} // namespace player
