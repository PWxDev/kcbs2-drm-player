#include "rtlsdr_source.h"
#include "platform_dynlib.h"

#include <cmath>
#include <vector>

namespace player {

namespace {
struct RtlSdrApi {
    DynLibHandle handle = nullptr;
    uint32_t (*get_device_count)(void) = nullptr;
    const char* (*get_device_name)(uint32_t) = nullptr;
    int (*get_device_usb_strings)(uint32_t, char*, char*, char*) = nullptr;
    int (*open)(void**, uint32_t) = nullptr;
    int (*close)(void*) = nullptr;
    int (*set_center_freq)(void*, uint32_t) = nullptr;
    int (*set_sample_rate)(void*, uint32_t) = nullptr;
    int (*set_tuner_gain_mode)(void*, int) = nullptr;
    int (*get_tuner_gains)(void*, int*) = nullptr;
    int (*set_tuner_gain)(void*, int) = nullptr;
    int (*set_agc_mode)(void*, int) = nullptr;
    int (*set_direct_sampling)(void*, int) = nullptr;
    int (*reset_buffer)(void*) = nullptr;
    int (*read_async)(void*, void (*)(unsigned char*, uint32_t, void*), void*, uint32_t, uint32_t) = nullptr;
    int (*cancel_async)(void*) = nullptr;
    bool ok = false;

    RtlSdrApi() {
        handle = dynlibOpen({
#ifdef _WIN32
            "rtlsdr.dll", "librtlsdr.dll", "librtlsdr-0.dll"
#elif defined(__APPLE__)
            "librtlsdr.0.dylib", "librtlsdr.dylib",
            "/opt/homebrew/lib/librtlsdr.0.dylib", "/usr/local/lib/librtlsdr.0.dylib"
#else
            "librtlsdr.so.0", "librtlsdr.so"
#endif
        });
        if (!handle) return;
        dynlibSym(handle, "rtlsdr_get_device_count", get_device_count);
        dynlibSym(handle, "rtlsdr_get_device_name", get_device_name);
        dynlibSym(handle, "rtlsdr_get_device_usb_strings", get_device_usb_strings);
        dynlibSym(handle, "rtlsdr_open", open);
        dynlibSym(handle, "rtlsdr_close", close);
        dynlibSym(handle, "rtlsdr_set_center_freq", set_center_freq);
        dynlibSym(handle, "rtlsdr_set_sample_rate", set_sample_rate);
        dynlibSym(handle, "rtlsdr_set_tuner_gain_mode", set_tuner_gain_mode);
        dynlibSym(handle, "rtlsdr_get_tuner_gains", get_tuner_gains);
        dynlibSym(handle, "rtlsdr_set_tuner_gain", set_tuner_gain);
        dynlibSym(handle, "rtlsdr_set_agc_mode", set_agc_mode);
        dynlibSym(handle, "rtlsdr_set_direct_sampling", set_direct_sampling);
        dynlibSym(handle, "rtlsdr_reset_buffer", reset_buffer);
        dynlibSym(handle, "rtlsdr_read_async", read_async);
        dynlibSym(handle, "rtlsdr_cancel_async", cancel_async);
        ok = get_device_count && get_device_name && open && close && set_center_freq &&
             set_sample_rate && set_tuner_gain_mode && set_tuner_gain &&
             reset_buffer && read_async && cancel_async;
    }
};

RtlSdrApi& rtlApi() {
    static RtlSdrApi api;
    return api;
}

int nearestTunerGain(void* dev, double gainDb) {
    const int target = int(std::llround(gainDb * 10.0));
    if (!dev || !rtlApi().get_tuner_gains) return target;
    const int n = rtlApi().get_tuner_gains(dev, nullptr);
    if (n <= 0) return target;
    std::vector<int> gains(static_cast<size_t>(n), 0);
    if (rtlApi().get_tuner_gains(dev, gains.data()) <= 0) return target;
    int best = gains[0];
    int bestDiff = std::abs(best - target);
    for (int g : gains) {
        const int d = std::abs(g - target);
        if (d < bestDiff) {
            best = g;
            bestDiff = d;
        }
    }
    return best;
}
} // namespace

bool RtlSdrSource::isAvailable() {
    return rtlApi().ok;
}

std::vector<std::string> RtlSdrSource::listDevices() {
    std::vector<std::string> out;
    if (!rtlApi().ok) return out;
    const uint32_t n = rtlApi().get_device_count();
    for (uint32_t i = 0; i < n; ++i) {
        const char* nm = rtlApi().get_device_name(i);
        std::string label = "#" + std::to_string(i) + ": " + (nm ? nm : "RTL-SDR");
        if (rtlApi().get_device_usb_strings) {
            char mfg[256]{}, prod[256]{}, ser[256]{};
            if (rtlApi().get_device_usb_strings(i, mfg, prod, ser) == 0) {
                if (prod[0] != '\0') {
                    label = "#" + std::to_string(i) + ": " + prod;
                }
                if (ser[0] != '\0') {
                    label += " (SN: " + std::string(ser) + ")";
                }
            }
        }
        out.push_back(std::move(label));
    }
    return out;
}

RtlSdrSource::RtlSdrSource(RtlSdrConfig cfg) : cfg_(std::move(cfg)) {}

RtlSdrSource::~RtlSdrSource() {
    stop();
}

void RtlSdrSource::setStatus(const std::string& s) {
    std::lock_guard<std::mutex> lk(statusMtx_);
    status_ = s;
}

std::string RtlSdrSource::statusText() const {
    std::lock_guard<std::mutex> lk(statusMtx_);
    return status_;
}

void RtlSdrSource::asyncCb(unsigned char* buf, uint32_t len, void* ctx) {
    auto* self = static_cast<RtlSdrSource*>(ctx);
    if (!self || !self->running_.load(std::memory_order_relaxed) || !self->cb_) return;
    const size_t n = len / 2;
    std::vector<std::complex<float>> out(n);
    constexpr float inv = 1.0f / 127.5f;
    for (size_t i = 0; i < n; ++i) {
        out[i] = {(float(buf[2 * i]) - 127.5f) * inv, (float(buf[2 * i + 1]) - 127.5f) * inv};
    }
    self->cb_(out.data(), n, self->cfg_.sampleRate);
}

bool RtlSdrSource::start(IqCallback cb) {
    stop();
    if (!rtlApi().ok) {
        setStatus("librtlsdr.so.0 not installed");
        return false;
    }
    if (rtlApi().get_device_count() == 0) {
        setStatus("No RTL-SDR hardware detected");
        return false;
    }
    const int rc = rtlApi().open(&dev_, uint32_t(std::max(0, cfg_.deviceIndex)));
    if (rc != 0 || !dev_) {
        if (rc == -6) {
            setStatus("RTL-SDR #" + std::to_string(cfg_.deviceIndex) +
                      " USB interface busy (rc=-6, claimed by another process) — select another device");
        } else {
            setStatus("Failed to open RTL-SDR device #" + std::to_string(cfg_.deviceIndex) +
                      " (rc=" + std::to_string(rc) + ")");
        }
        dev_ = nullptr;
        return false;
    }

    cb_ = std::move(cb);
    rtlApi().set_sample_rate(dev_, uint32_t(cfg_.sampleRate));
    if (rtlApi().set_direct_sampling) {
        rtlApi().set_direct_sampling(dev_, cfg_.directSampling);
    }
    rtlApi().set_center_freq(dev_, uint32_t(cfg_.centerHz));
    if (cfg_.agc) {
        rtlApi().set_tuner_gain_mode(dev_, 0);
        if (rtlApi().set_agc_mode) rtlApi().set_agc_mode(dev_, 1);
    } else {
        rtlApi().set_tuner_gain_mode(dev_, 1);
        rtlApi().set_tuner_gain(dev_, nearestTunerGain(dev_, cfg_.gainDb));
        if (rtlApi().set_agc_mode) rtlApi().set_agc_mode(dev_, 0);
    }
    rtlApi().reset_buffer(dev_);

    running_.store(true, std::memory_order_relaxed);
    setStatus("Streaming RTL-SDR (" + std::to_string(int(cfg_.sampleRate / 1e3)) + " kSPS)");
    worker_ = std::thread([this]() {
        rtlApi().read_async(dev_, &RtlSdrSource::asyncCb, this, 0, 16384);
        running_.store(false, std::memory_order_relaxed);
    });
    return true;
}

void RtlSdrSource::stop() {
    running_.store(false, std::memory_order_relaxed);
    if (dev_ && rtlApi().ok) {
        rtlApi().cancel_async(dev_);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (dev_ && rtlApi().ok) {
        rtlApi().close(dev_);
        dev_ = nullptr;
    }
    setStatus("Stopped");
}

bool RtlSdrSource::setFrequency(double hz) {
    cfg_.centerHz = hz;
    if (dev_ && rtlApi().ok) {
        return rtlApi().set_center_freq(dev_, uint32_t(hz)) == 0;
    }
    return true;
}

bool RtlSdrSource::setGain(double gainDb) {
    cfg_.gainDb = gainDb;
    if (dev_ && rtlApi().ok && !cfg_.agc) {
        return rtlApi().set_tuner_gain(dev_, nearestTunerGain(dev_, gainDb)) == 0;
    }
    return true;
}

} // namespace player
