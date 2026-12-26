// SPDX-License-Identifier: GPL-2.0-or-later
// KCBS2 DRM Player | PWxDev | https://github.com/PWxDev/kcbs2-drm-player
#include "player_controller.h"
#include "sources/airspyhf_source.h"
#include "sources/file_source.h"
#include "sources/hackrf_source.h"
#include "sources/net_iq_source.h"
#include "sources/rtlsdr_source.h"
#include "sources/uhd_source.h"

#include <algorithm>
#include <cmath>
#include <ctime>

namespace player {

namespace {
constexpr size_t kMaxQueueChunks = 96;
constexpr size_t kMaxEvsColumns = 120;
constexpr size_t kMaxTextLog = 80;

double sanitizeTuneOffsetHz(double offsetHz, double sampleRate) {
    if (sampleRate <= 0.0) return 0.0;
    const double maxOff = std::max(0.0, sampleRate * 0.48);
    return (std::abs(offsetHz) > maxOff) ? 0.0 : offsetHz;
}

std::string nowHms() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}
} // namespace

PlayerController::PlayerController() = default;

PlayerController::~PlayerController() {
    stop();
}

bool PlayerController::startFile(const FileSourceConfig& cfg, bool enableAudio, std::optional<double> initialTuneOffsetHz) {
    blockOnFullQueue_.store(!cfg.realtimePacing, std::memory_order_relaxed);
    auto src = std::make_unique<FileSource>(cfg);
    return startWithSource(std::move(src), cfg.centerHz, enableAudio, initialTuneOffsetHz);
}

bool PlayerController::startRtlSdr(const RtlSdrConfig& cfg, bool enableAudio, std::optional<double> initialTuneOffsetHz) {
    blockOnFullQueue_.store(false, std::memory_order_relaxed);
    auto src = std::make_unique<RtlSdrSource>(cfg);
    return startWithSource(std::move(src), cfg.centerHz, enableAudio, initialTuneOffsetHz);
}

bool PlayerController::startUhd(const UhdConfig& cfg, bool enableAudio, std::optional<double> initialTuneOffsetHz) {
    blockOnFullQueue_.store(false, std::memory_order_relaxed);
    auto src = std::make_unique<UhdSource>(cfg);
    return startWithSource(std::move(src), cfg.centerHz, enableAudio, initialTuneOffsetHz);
}

bool PlayerController::startAirspyHf(const AirspyHfConfig& cfg, bool enableAudio, std::optional<double> initialTuneOffsetHz) {
    blockOnFullQueue_.store(false, std::memory_order_relaxed);
    auto src = std::make_unique<AirspyHfSource>(cfg);
    return startWithSource(std::move(src), cfg.centerHz, enableAudio, initialTuneOffsetHz);
}

bool PlayerController::startHackRf(const HackRfConfig& cfg, bool enableAudio, std::optional<double> initialTuneOffsetHz) {
    blockOnFullQueue_.store(false, std::memory_order_relaxed);
    auto src = std::make_unique<HackRfSource>(cfg);
    return startWithSource(std::move(src), cfg.centerHz, enableAudio, initialTuneOffsetHz);
}

bool PlayerController::startNetwork(const NetIqConfig& cfg, bool enableAudio, std::optional<double> initialTuneOffsetHz) {
    blockOnFullQueue_.store(false, std::memory_order_relaxed);
    auto src = std::make_unique<NetIqSource>(cfg);
    return startWithSource(std::move(src), cfg.centerHz, enableAudio, initialTuneOffsetHz);
}

bool PlayerController::startWithSource(std::unique_ptr<IqSource> src, double centerHz, bool enableAudio,
                                       std::optional<double> initialTuneOffsetHz) {
    stop();

    if (initialTuneOffsetHz.has_value()) {
        tuneOffsetHz_.store(*initialTuneOffsetHz, std::memory_order_relaxed);
    }
    centerHz_.store(centerHz, std::memory_order_relaxed);
    audioEnabled_.store(enableAudio, std::memory_order_relaxed);
    queueDrops_.store(0, std::memory_order_relaxed);
    fft_.reset();
    ddc_.reset();

    {
        std::lock_guard<std::mutex> lk(stateMtx_);
        lastStatus_ = drm::Status{};
        evsHistory_.clear();
        evsAccum_.clear();
        evsTotalFrames_ = evsHq_ = evsTcx_ = evsAcelp_ = evsInact_ = evsDecoded_ = 0;
        latestTextHeader_.clear();
        latestKoreanText_.clear();
        lastRecordedBody_.clear();
        textLog_.clear();
        clippedSamples_ = 0;
        energySum_ = 0.0;
        pcmTotal_ = 0;
    }

    if (enableAudio) {
        audio_.start();
    }

    source_ = std::move(src);
    stopWorker_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_relaxed);
    worker_ = std::thread(&PlayerController::decoderWorker, this);

    if (!source_->start([this](const std::complex<float>* s, size_t n, double sr) {
            onIqData(s, n, sr);
        })) {
        stopWorker_.store(true, std::memory_order_relaxed);
        queueCv_.notify_all();
        if (worker_.joinable()) worker_.join();
        if (enableAudio) audio_.stop();
        running_.store(false, std::memory_order_relaxed);
        return false;
    }
    return true;
}

void PlayerController::stop() {
    running_.store(false, std::memory_order_relaxed);
    stopWorker_.store(true, std::memory_order_relaxed);
    queueCv_.notify_all();
    if (source_) {
        source_->stop();
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    audio_.stop();
    {
        std::lock_guard<std::mutex> lk(queueMtx_);
        queue_.clear();
    }
}

void PlayerController::setCenterFrequency(double hz) {
    centerHz_.store(hz, std::memory_order_relaxed);
    if (source_) source_->setFrequency(hz + loOffsetHz_.load(std::memory_order_relaxed));
}

void PlayerController::setLoOffsetHz(double hz, bool applyToSource) {
    loOffsetHz_.store(hz, std::memory_order_relaxed);
    if (applyToSource && source_) source_->setFrequency(centerHz_.load(std::memory_order_relaxed) + hz);
}

void PlayerController::setTuneOffsetHz(double offsetHz) {
    if (running_.load(std::memory_order_relaxed) && source_) {
        const double sr = source_->sampleRate();
        if (sr > 0.0 && std::abs(offsetHz) > std::max(0.0, sr * 0.48)) {
            return;
        }
    }
    tuneOffsetHz_.store(offsetHz, std::memory_order_relaxed);
}

void PlayerController::setChannelBandwidthHz(double halfBwHz) {
    chanHalfBwHz_.store(halfBwHz, std::memory_order_relaxed);
}

void PlayerController::setAudioOutputDevice(int deviceIndex) {
    audio_.setOutputDevice(deviceIndex);
    if (running_.load(std::memory_order_relaxed) && audioEnabled_.load(std::memory_order_relaxed)) {
        audio_.stop();
        audio_.start();
    }
}

void PlayerController::setGainDb(double gainDb) {
    if (source_) source_->setGain(gainDb);
}

void PlayerController::setPaused(bool paused) {
    if (source_) source_->setPaused(paused);
}

void PlayerController::setLoop(bool loop) {
    if (source_) source_->setLoop(loop);
}

void PlayerController::setPlaybackSpeed(float speed) {
    if (source_) source_->setPlaybackSpeed(speed);
}

void PlayerController::seek(float norm01) {
    if (source_) source_->seek(norm01);
}

void PlayerController::onIqData(const std::complex<float>* samples, size_t count, double sampleRate) {
    if (!samples || count == 0 || stopWorker_.load(std::memory_order_relaxed)) return;

    fft_.pushSamples(samples, count, sampleRate, centerHz_.load(std::memory_order_relaxed));

    std::unique_lock<std::mutex> lk(queueMtx_);
    if (blockOnFullQueue_.load(std::memory_order_relaxed)) {
        queueCv_.wait(lk, [this]() {
            return stopWorker_.load(std::memory_order_relaxed) || queue_.size() < kMaxQueueChunks;
        });
        if (stopWorker_.load(std::memory_order_relaxed)) return;
    } else if (queue_.size() >= kMaxQueueChunks) {
        queue_.pop_front();
        queueDrops_.fetch_add(1, std::memory_order_relaxed);
    }
    IqChunk chunk;
    chunk.samples.assign(samples, samples + count);
    chunk.sampleRate = sampleRate;
    queue_.push_back(std::move(chunk));
    queueCv_.notify_one();
}

void PlayerController::decoderWorker() {
    drm::Engine engine([this](const drm::Stereo* pcm, size_t count) {
        if (audioEnabled_.load(std::memory_order_relaxed)) {
            audio_.pushPcm(pcm, count);
        }
        uint64_t clips = 0;
        double e = 0.0;
        for (size_t i = 0; i < count; ++i) {
            const float l = pcm[i][0];
            const float r = pcm[i][1];
            e += 0.5 * (double(l) * l + double(r) * r);
            if (std::abs(l) >= 0.999f || std::abs(r) >= 0.999f) ++clips;
        }
        std::lock_guard<std::mutex> lk(stateMtx_);
        clippedSamples_ += clips;
        energySum_ += e;
        pcmTotal_ += count;
    });

    engine.setEvsModeCallback([this](const uint8_t* modes, size_t count) {
        std::lock_guard<std::mutex> lk(stateMtx_);
        for (size_t i = 0; i < count; ++i) {
            const uint8_t b = modes[i];
            const uint8_t m = b & drm::kEvsModeMask;
            const bool dec = (b & drm::kEvsModeDecodedFlag) != 0;
            ++evsTotalFrames_;
            if (m == uint8_t(drm::EvsFrameMode::Hq)) ++evsHq_;
            else if (m == uint8_t(drm::EvsFrameMode::Tcx)) ++evsTcx_;
            else if (m == uint8_t(drm::EvsFrameMode::Acelp)) ++evsAcelp_;
            else if (m == uint8_t(drm::EvsFrameMode::Inact)) ++evsInact_;
            if (dec) ++evsDecoded_;

            evsAccum_.push_back(b);
            if (evsAccum_.size() == 4) {
                std::array<uint8_t, 4> col{evsAccum_[0], evsAccum_[1], evsAccum_[2], evsAccum_[3]};
                evsAccum_.clear();
                evsHistory_.push_back(col);
                while (evsHistory_.size() > kMaxEvsColumns) evsHistory_.pop_front();
            }
        }
    });

    std::vector<std::complex<float>> buf48;
    auto lastStatusAt = std::chrono::steady_clock::now();
    bool hasValidOffset = false;
    double lastValidOff = 0.0;
    double lastSampleRate = 0.0;
    double autoBw = 7500;
    double lastCenter = centerHz_.load();
    size_t samplesSinceCheck = 0;

    while (true) {
        IqChunk chunk;
        {
            std::unique_lock<std::mutex> lk(queueMtx_);
            queueCv_.wait(lk, [this]() {
                return stopWorker_.load(std::memory_order_relaxed) || !queue_.empty();
            });
            if (queue_.empty() && stopWorker_.load(std::memory_order_relaxed)) {
                break;
            }
            chunk = std::move(queue_.front());
            queue_.pop_front();
        }
        queueCv_.notify_all();

        double rawOff = tuneOffsetHz_.load(std::memory_order_relaxed);
        double validOff = sanitizeTuneOffsetHz(rawOff, chunk.sampleRate);
        if (validOff != rawOff) {
            if (hasValidOffset && lastSampleRate == chunk.sampleRate &&
                sanitizeTuneOffsetHz(lastValidOff, chunk.sampleRate) == lastValidOff) {
                validOff = lastValidOff;
            }
            tuneOffsetHz_.compare_exchange_strong(rawOff, validOff, std::memory_order_relaxed);
        }
        const double center = centerHz_.load();
        if (lastCenter != center || lastValidOff != validOff || lastSampleRate != chunk.sampleRate) {
            autoBw = 7500;
            lastCenter = center;
            samplesSinceCheck = 0;
        }
        const double requested = chanHalfBwHz_.load();
        ddc_.setChannelBandwidthHz(requested > 0 ? requested : autoBw);
        lastValidOff = validOff;
        lastSampleRate = chunk.sampleRate;
        hasValidOffset = true;
        ddc_.configure(chunk.sampleRate, validOff);
        ddc_.process(chunk.samples.data(), chunk.samples.size(), buf48);
        if (!buf48.empty()) {
            engine.process(buf48.data(), buf48.size());
        }

        const auto now = std::chrono::steady_clock::now();
        // Check FAC in signal time as well, so accelerated file replay and live
        // reception select the same filter within one DRM frame.
        samplesSinceCheck += buf48.size();
        const bool checkOccupancy = requested == 0 && chunk.sampleRate >= 32000 &&
                                    samplesSinceCheck >= 19200;
        if (checkOccupancy || now - lastStatusAt >= std::chrono::milliseconds(80)) {
            lastStatusAt = now;
            drm::Status st = engine.status();
            if (checkOccupancy) {
                samplesSinceCheck %= 19200;
                if (st.facSync && st.facGood >= 2)
                    autoBw = (st.spectrum == 4 || st.spectrum == 5) ? 15000.0 : 7500.0;
            }
            updateTextAndMetrics(st);
        }
    }

    drm::Status finalSt = engine.status();
    updateTextAndMetrics(finalSt);
}

void PlayerController::updateTextAndMetrics(const drm::Status& st) {
    std::lock_guard<std::mutex> lk(stateMtx_);
    lastStatus_ = st;
    lastStatus_.audioUnderruns = audio_.underruns();
    lastStatus_.audioOverflows = audio_.overflows();
    lastStatus_.bufferedSamples = unsigned(audio_.bufferedFrames());

    if (!st.services.empty()) {
        const std::string& full = st.services[0].text;
        const auto nl = full.find('\n');
        if (nl != std::string::npos) {
            latestTextHeader_ = full.substr(0, nl);
            latestKoreanText_ = full.substr(nl + 1);
        } else {
            latestTextHeader_.clear();
            latestKoreanText_ = full;
        }
        if (!latestKoreanText_.empty() && latestKoreanText_ != lastRecordedBody_) {
            lastRecordedBody_ = latestKoreanText_;
            textLog_.push_back({nowHms(), latestKoreanText_});
            while (textLog_.size() > kMaxTextLog) textLog_.pop_front();
        }
    }
}

UiSnapshot PlayerController::snapshot() const {
    UiSnapshot out;
    out.running = source_ ? source_->isRunning() : false;
    out.sourceName = source_ ? source_->name() : "None";
    out.sourceStatus = source_ ? source_->statusText() : "Stopped";
    out.sampleRate = source_ ? source_->sampleRate() : 48000.0;
    out.centerHz = centerHz_.load(std::memory_order_relaxed);
    out.tuneOffsetHz = tuneOffsetHz_.load(std::memory_order_relaxed);
    out.seekable = source_ ? source_->isSeekable() : false;
    out.paused = source_ ? source_->isPaused() : false;
    out.progress = source_ ? source_->progress() : 0.0f;

    out.fft = fft_.snapshot();
    out.audioStatus = audio_.statusText();
    out.recordingWav = audio_.isRecording();
    out.recordingPath = audio_.recordingPath();
    out.inputChunksDropped = queueDrops_.load(std::memory_order_relaxed);

    std::lock_guard<std::mutex> lk(stateMtx_);
    out.drmStatus = lastStatus_;
    out.evsHistory.assign(evsHistory_.begin(), evsHistory_.end());
    out.evsTotalFrames = evsTotalFrames_;
    out.evsHq = evsHq_;
    out.evsTcx = evsTcx_;
    out.evsAcelp = evsAcelp_;
    out.evsInact = evsInact_;
    out.evsDecoded = evsDecoded_;
    out.latestTextHeader = latestTextHeader_;
    out.latestKoreanText = latestKoreanText_;
    out.textLog.assign(textLog_.begin(), textLog_.end());
    out.clippedSamples = clippedSamples_;
    out.outputRms = pcmTotal_ ? std::sqrt(energySum_ / double(pcmTotal_)) : 0.0;
    return out;
}

} // namespace player
