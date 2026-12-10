#include "file_source.h"
#include "platform_dynlib.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace player {

namespace {

struct SfInfo {
    int64_t frames;
    int samplerate;
    int channels;
    int format;
    int sections;
    int seekable;
};

struct SndfileApi {
    DynLibHandle handle = nullptr;
    void* (*open)(const char* path, int mode, SfInfo* sfinfo) = nullptr;
    int (*close)(void* sndfile) = nullptr;
    int64_t (*readf_float)(void* sndfile, float* ptr, int64_t frames) = nullptr;
    int64_t (*seek)(void* sndfile, int64_t frames, int whence) = nullptr;
    const char* (*strerror)(void* sndfile) = nullptr;
    bool ok = false;

    SndfileApi() {
        handle = dynlibOpen({
#ifdef _WIN32
            "libsndfile-1.dll", "sndfile.dll"
#elif defined(__APPLE__)
            "libsndfile.1.dylib", "libsndfile.dylib",
            "/opt/homebrew/lib/libsndfile.1.dylib", "/usr/local/lib/libsndfile.1.dylib"
#else
            "libsndfile.so.1", "libsndfile.so"
#endif
        });
        if (!handle) return;
        dynlibSym(handle, "sf_open", open);
        dynlibSym(handle, "sf_close", close);
        dynlibSym(handle, "sf_readf_float", readf_float);
        dynlibSym(handle, "sf_seek", seek);
        dynlibSym(handle, "sf_strerror", strerror);
        ok = open && close && readf_float && seek;
    }
};

SndfileApi& sndfileApi() {
    static SndfileApi api;
    return api;
}

std::string lowerExt(const std::string& path) {
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return {};
    std::string ext = path.substr(dot);
    for (char& ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return ext;
}

std::string expandUserPath(const std::string& raw) {
    size_t b = 0;
    size_t e = raw.size();
    while (b < e && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
    std::string s = raw.substr(b, e - b);

    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        s = s.substr(1, s.size() - 2);
    }
    if (s.rfind("file://", 0) == 0) {
        s = s.substr(7);
    }
    if (!s.empty() && s[0] == '~' && (s.size() == 1 || s[1] == '/' || s[1] == '\\')) {
        const char* home = std::getenv("HOME");
#ifdef _WIN32
        if (!home || home[0] == '\0') home = std::getenv("USERPROFILE");
#endif
        if (home && home[0] != '\0') {
            s = std::string(home) + s.substr(1);
        }
    }
    return s;
}

} // namespace

bool FileSource::isSndfileAvailable() {
    return sndfileApi().ok;
}

FileSource::FileSource(FileSourceConfig cfg)
    : cfg_(std::move(cfg)) {
    cfg_.path = expandUserPath(cfg_.path);
    loop_.store(cfg_.loop, std::memory_order_relaxed);
    speed_.store(cfg_.playbackSpeed, std::memory_order_relaxed);
    sampleRate_.store(cfg_.rawSampleRate, std::memory_order_relaxed);
    centerHz_.store(cfg_.centerHz, std::memory_order_relaxed);
}

FileSource::~FileSource() {
    stop();
}

void FileSource::setStatus(const std::string& s) {
    std::lock_guard<std::mutex> lk(statusMtx_);
    status_ = s;
}

std::string FileSource::statusText() const {
    std::lock_guard<std::mutex> lk(statusMtx_);
    return status_;
}

bool FileSource::setFrequency(double hz) {
    centerHz_.store(hz, std::memory_order_relaxed);
    return true;
}

bool FileSource::setGain(double gainDb) {
    // Allow software digital gain adjustment in dB for quiet captures
    gain_.store(std::pow(10.0, gainDb / 20.0), std::memory_order_relaxed);
    return true;
}

bool FileSource::seek(float norm01) {
    std::lock_guard<std::mutex> lk(seekMtx_);
    seekPending_ = true;
    seekTarget_ = std::clamp(norm01, 0.0f, 1.0f);
    return true;
}

bool FileSource::start(IqCallback cb) {
    stop();
    cb_ = std::move(cb);
    stopRequested_.store(false, std::memory_order_relaxed);
    paused_.store(false, std::memory_order_relaxed);
    progress_.store(0.0f, std::memory_order_relaxed);

    const std::string ext = lowerExt(cfg_.path);
    if (ext == ".flac" || ext == ".wav" || ext == ".ogg") {
        if (!sndfileApi().ok) {
            setStatus("libsndfile.so.1 missing; cannot open " + ext);
            return false;
        }
        SfInfo info{};
        void* sf = sndfileApi().open(cfg_.path.c_str(), 0x10 /* SFM_READ */, &info);
        if (!sf) {
            setStatus("Failed to open audio/IQ file: " + cfg_.path);
            return false;
        }
        const int sr = info.samplerate;
        const int ch = info.channels;
        sndfileApi().close(sf);
        if (ch != 2) {
            setStatus("Expected 2-channel stereo I/Q file, got " + std::to_string(ch) + " channels");
            return false;
        }
        sampleRate_.store(double(sr > 0 ? sr : 48000), std::memory_order_relaxed);
    } else {
        std::ifstream f(cfg_.path, std::ios::binary | std::ios::ate);
        if (!f) {
            setStatus("Cannot open IQ file: " + cfg_.path);
            return false;
        }
        if (f.tellg() <= 0) {
            setStatus("Empty IQ file: " + cfg_.path);
            return false;
        }
        sampleRate_.store(cfg_.rawSampleRate > 0 ? cfg_.rawSampleRate : 48000.0, std::memory_order_relaxed);
    }

    running_.store(true, std::memory_order_relaxed);
    worker_ = std::thread(&FileSource::runLoop, this);
    return true;
}

void FileSource::stop() {
    stopRequested_.store(true, std::memory_order_relaxed);
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false, std::memory_order_relaxed);
}

void FileSource::runLoop() {
    const std::string ext = lowerExt(cfg_.path);
    Format fmt = Format::Cf32;
    if (ext == ".flac" || ext == ".wav" || ext == ".ogg") fmt = Format::Sndfile;
    else if (ext == ".cs16" || ext == ".s16") fmt = Format::Cs16;
    else if (ext == ".cu8" || ext == ".u8") fmt = Format::Cu8;

    void* sf = nullptr;
    SfInfo sfInfo{};
    std::ifstream rawFile;
    int64_t totalFrames = 0;
    size_t frameBytes = sizeof(std::complex<float>);

    if (fmt == Format::Sndfile) {
        sf = sndfileApi().open(cfg_.path.c_str(), 0x10, &sfInfo);
        if (!sf) {
            setStatus("Failed to open " + cfg_.path);
            running_.store(false, std::memory_order_relaxed);
            return;
        }
        totalFrames = sfInfo.frames;
        sampleRate_.store(double(sfInfo.samplerate), std::memory_order_relaxed);
    } else {
        rawFile.open(cfg_.path, std::ios::binary | std::ios::ate);
        if (!rawFile) {
            setStatus("Failed to open " + cfg_.path);
            running_.store(false, std::memory_order_relaxed);
            return;
        }
        if (fmt == Format::Cs16) frameBytes = 4;
        else if (fmt == Format::Cu8) frameBytes = 2;
        else frameBytes = 8;
        const auto fileBytes = int64_t(rawFile.tellg());
        totalFrames = fileBytes / int64_t(frameBytes);
        rawFile.seekg(0);
    }

    const double sr = sampleRate_.load(std::memory_order_relaxed);
    const size_t chunkFrames = std::clamp(size_t(sr * 0.04), size_t(1024), size_t(32768));
    const int64_t maxFrames = (cfg_.maxSeconds > 0.0) ? int64_t(std::llround(cfg_.maxSeconds * sr)) : -1;
    std::vector<std::complex<float>> iqBuf(chunkFrames);
    std::vector<int16_t> s16Buf;
    std::vector<uint8_t> u8Buf;

    setStatus("Playing " + cfg_.path + " (" + std::to_string(int(sr)) + " Hz)");

    int64_t posFrames = 0;
    auto nextWake = std::chrono::steady_clock::now();

    while (!stopRequested_.load(std::memory_order_relaxed)) {
        {
            std::lock_guard<std::mutex> lk(seekMtx_);
            if (seekPending_ && totalFrames > 0) {
                const int64_t dst = std::clamp(int64_t(double(seekTarget_) * double(totalFrames)), int64_t(0), totalFrames - 1);
                if (fmt == Format::Sndfile) {
                    sndfileApi().seek(sf, dst, 0 /* SEEK_SET */);
                } else {
                    rawFile.clear();
                    rawFile.seekg(std::streamoff(dst * int64_t(frameBytes)));
                }
                posFrames = dst;
                progress_.store(float(double(posFrames) / double(totalFrames)), std::memory_order_relaxed);
                seekPending_ = false;
                nextWake = std::chrono::steady_clock::now();
            }
        }

        if (paused_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            nextWake = std::chrono::steady_clock::now();
            continue;
        }

        if (maxFrames > 0 && posFrames >= maxFrames) {
            break;
        }

        size_t wantFrames = chunkFrames;
        if (maxFrames > 0) {
            wantFrames = std::min(chunkFrames, size_t(maxFrames - posFrames));
        }

        size_t got = 0;
        if (fmt == Format::Sndfile) {
            const int64_t n = sndfileApi().readf_float(sf, reinterpret_cast<float*>(iqBuf.data()), int64_t(wantFrames));
            got = (n > 0) ? size_t(n) : 0;
        } else if (fmt == Format::Cf32) {
            rawFile.read(reinterpret_cast<char*>(iqBuf.data()), std::streamsize(wantFrames * frameBytes));
            got = size_t(rawFile.gcount()) / frameBytes;
        } else if (fmt == Format::Cs16) {
            s16Buf.resize(wantFrames * 2);
            rawFile.read(reinterpret_cast<char*>(s16Buf.data()), std::streamsize(wantFrames * frameBytes));
            got = size_t(rawFile.gcount()) / frameBytes;
            constexpr float inv = 1.0f / 32768.0f;
            for (size_t i = 0; i < got; ++i) {
                iqBuf[i] = {float(s16Buf[2 * i]) * inv, float(s16Buf[2 * i + 1]) * inv};
            }
        } else {
            u8Buf.resize(wantFrames * 2);
            rawFile.read(reinterpret_cast<char*>(u8Buf.data()), std::streamsize(wantFrames * frameBytes));
            got = size_t(rawFile.gcount()) / frameBytes;
            constexpr float inv = 1.0f / 127.5f;
            for (size_t i = 0; i < got; ++i) {
                iqBuf[i] = {(float(u8Buf[2 * i]) - 127.5f) * inv, (float(u8Buf[2 * i + 1]) - 127.5f) * inv};
            }
        }

        if (got == 0) {
            if (loop_.load(std::memory_order_relaxed)) {
                if (fmt == Format::Sndfile) {
                    sndfileApi().seek(sf, 0, 0);
                } else {
                    rawFile.clear();
                    rawFile.seekg(0);
                }
                posFrames = 0;
                progress_.store(0.0f, std::memory_order_relaxed);
                nextWake = std::chrono::steady_clock::now();
                continue;
            }
            break;
        }

        posFrames += int64_t(got);
        if (totalFrames > 0) {
            progress_.store(float(double(posFrames) / double(totalFrames)), std::memory_order_relaxed);
        }

        const float g = float(gain_.load(std::memory_order_relaxed));
        if (std::abs(g - 1.0f) > 1e-3f) {
            for (size_t i = 0; i < got; ++i) iqBuf[i] *= g;
        }

        if (cb_) {
            cb_(iqBuf.data(), got, sr);
        }

        if (cfg_.realtimePacing) {
            const float spd = std::clamp(speed_.load(std::memory_order_relaxed), 0.1f, 32.0f);
            const auto dt = std::chrono::duration<double>(double(got) / (sr * double(spd)));
            nextWake += std::chrono::duration_cast<std::chrono::steady_clock::duration>(dt);
            const auto now = std::chrono::steady_clock::now();
            if (nextWake > now) {
                std::this_thread::sleep_until(nextWake);
            } else if (now - nextWake > std::chrono::milliseconds(250)) {
                nextWake = now;
            }
        }
    }

    if (sf) sndfileApi().close(sf);
    running_.store(false, std::memory_order_relaxed);
    if (!stopRequested_.load(std::memory_order_relaxed)) {
        setStatus("Playback finished");
        if (eofCb_) eofCb_();
    } else {
        setStatus("Stopped");
    }
}

} // namespace player
