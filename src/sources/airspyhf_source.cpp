#include "airspyhf_source.h"

#include <dlfcn.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace player {

namespace {
struct AirspyHfApi {
    void* handle = nullptr;
    int (*list_devices)(uint64_t*, int) = nullptr;
    int (*open)(void**) = nullptr;
    int (*open_sn)(void**, uint64_t) = nullptr;
    int (*close)(void*) = nullptr;
    int (*get_samplerates)(void*, uint32_t*, uint32_t) = nullptr;
    int (*set_samplerate)(void*, uint32_t) = nullptr;
    int (*set_freq)(void*, uint32_t) = nullptr;
    int (*set_hf_agc)(void*, uint8_t) = nullptr;
    int (*set_hf_att)(void*, uint8_t) = nullptr;
    int (*set_hf_lna)(void*, uint8_t) = nullptr;
    int (*start)(void*, int (*)(void*), void*) = nullptr;
    int (*stop)(void*) = nullptr;
    bool ok = false;

    AirspyHfApi() {
        handle = dlopen("libairspyhf.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!handle) handle = dlopen("libairspyhf.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!handle) handle = dlopen("libairspyhf.so", RTLD_LAZY | RTLD_LOCAL);
        if (!handle) return;
        list_devices = reinterpret_cast<decltype(list_devices)>(dlsym(handle, "airspyhf_list_devices"));
        open = reinterpret_cast<decltype(open)>(dlsym(handle, "airspyhf_open"));
        open_sn = reinterpret_cast<decltype(open_sn)>(dlsym(handle, "airspyhf_open_sn"));
        close = reinterpret_cast<decltype(close)>(dlsym(handle, "airspyhf_close"));
        get_samplerates = reinterpret_cast<decltype(get_samplerates)>(dlsym(handle, "airspyhf_get_samplerates"));
        set_samplerate = reinterpret_cast<decltype(set_samplerate)>(dlsym(handle, "airspyhf_set_samplerate"));
        set_freq = reinterpret_cast<decltype(set_freq)>(dlsym(handle, "airspyhf_set_freq"));
        set_hf_agc = reinterpret_cast<decltype(set_hf_agc)>(dlsym(handle, "airspyhf_set_hf_agc"));
        set_hf_att = reinterpret_cast<decltype(set_hf_att)>(dlsym(handle, "airspyhf_set_hf_att"));
        set_hf_lna = reinterpret_cast<decltype(set_hf_lna)>(dlsym(handle, "airspyhf_set_hf_lna"));
        start = reinterpret_cast<decltype(start)>(dlsym(handle, "airspyhf_start"));
        stop = reinterpret_cast<decltype(stop)>(dlsym(handle, "airspyhf_stop"));
        ok = list_devices && (open || open_sn) && close && set_samplerate && set_freq && start && stop;
    }
};

AirspyHfApi& airspyHfApi() {
    static AirspyHfApi api;
    return api;
}
} // namespace

bool AirspyHfSource::isAvailable() {
    return airspyHfApi().ok;
}

std::vector<uint64_t> AirspyHfSource::listDevices() {
    std::vector<uint64_t> out;
    if (!airspyHfApi().ok) return out;
    const int cnt = airspyHfApi().list_devices(nullptr, 0);
    if (cnt <= 0) return out;
    out.resize(size_t(cnt));
    airspyHfApi().list_devices(out.data(), cnt);
    return out;
}

AirspyHfSource::AirspyHfSource(AirspyHfConfig cfg) : cfg_(std::move(cfg)) {}

AirspyHfSource::~AirspyHfSource() {
    stop();
}

void AirspyHfSource::setStatus(const std::string& s) {
    std::lock_guard<std::mutex> lk(statusMtx_);
    status_ = s;
}

std::string AirspyHfSource::statusText() const {
    std::lock_guard<std::mutex> lk(statusMtx_);
    return status_;
}

int AirspyHfSource::rxCallback(Transfer* transfer) {
    if (!transfer) return -1;
    auto* self = static_cast<AirspyHfSource*>(transfer->ctx);
    if (!self || !self->running_.load(std::memory_order_relaxed) || !self->cb_) return -1;
    if (transfer->samples && transfer->sample_count > 0) {
        self->cb_(transfer->samples, size_t(transfer->sample_count), self->cfg_.sampleRate);
    }
    return 0;
}

bool AirspyHfSource::start(IqCallback cb) {
    stop();
    if (!airspyHfApi().ok) {
        setStatus("libairspyhf.so.1 not installed");
        return false;
    }

    int rc = -1;
    if (cfg_.serial != 0 && airspyHfApi().open_sn) {
        rc = airspyHfApi().open_sn(&dev_, cfg_.serial);
    } else if (airspyHfApi().open) {
        rc = airspyHfApi().open(&dev_);
    } else if (airspyHfApi().open_sn) {
        auto devs = listDevices();
        if (!devs.empty()) rc = airspyHfApi().open_sn(&dev_, devs[0]);
    }
    if (rc != 0 || !dev_) {
        setStatus("No Airspy HF+ hardware opened");
        dev_ = nullptr;
        return false;
    }

    if (airspyHfApi().get_samplerates) {
        uint32_t count = 0;
        airspyHfApi().get_samplerates(dev_, &count, 0);
        if (count > 0 && count < 32) {
            std::vector<uint32_t> rates(count);
            airspyHfApi().get_samplerates(dev_, rates.data(), count);
            double best = rates[0];
            double bestDiff = std::abs(best - cfg_.sampleRate);
            for (uint32_t r : rates) {
                const double d = std::abs(double(r) - cfg_.sampleRate);
                if (d < bestDiff) {
                    best = double(r);
                    bestDiff = d;
                }
            }
            cfg_.sampleRate = best;
        }
    }

    airspyHfApi().set_samplerate(dev_, uint32_t(cfg_.sampleRate));
    airspyHfApi().set_freq(dev_, uint32_t(cfg_.centerHz));
    if (airspyHfApi().set_hf_agc) airspyHfApi().set_hf_agc(dev_, cfg_.hfAgc ? 1 : 0);
    if (airspyHfApi().set_hf_lna) airspyHfApi().set_hf_lna(dev_, cfg_.hfLna ? 1 : 0);
    if (airspyHfApi().set_hf_att) airspyHfApi().set_hf_att(dev_, uint8_t(std::clamp(cfg_.attDb / 6, 0, 8)));

    cb_ = std::move(cb);
    running_.store(true, std::memory_order_relaxed);
    if (airspyHfApi().start(dev_, reinterpret_cast<int (*)(void*)>(&AirspyHfSource::rxCallback), this) != 0) {
        running_.store(false, std::memory_order_relaxed);
        airspyHfApi().close(dev_);
        dev_ = nullptr;
        setStatus("airspyhf_start failed");
        return false;
    }

    setStatus("Streaming Airspy HF+ (" + std::to_string(int(cfg_.sampleRate / 1e3)) + " kSPS)");
    return true;
}

void AirspyHfSource::stop() {
    running_.store(false, std::memory_order_relaxed);
    if (dev_ && airspyHfApi().ok) {
        airspyHfApi().stop(dev_);
        airspyHfApi().close(dev_);
        dev_ = nullptr;
    }
    setStatus("Stopped");
}

bool AirspyHfSource::setFrequency(double hz) {
    cfg_.centerHz = hz;
    if (dev_ && airspyHfApi().ok) {
        return airspyHfApi().set_freq(dev_, uint32_t(hz)) == 0;
    }
    return true;
}

bool AirspyHfSource::setGain(double gainDb) {
    // Map positive gain slider (0..48 dB) inversely onto 48..0 dB HF attenuator.
    cfg_.attDb = std::clamp(int(std::llround(48.0 - gainDb)), 0, 48);
    if (dev_ && airspyHfApi().ok && airspyHfApi().set_hf_att) {
        return airspyHfApi().set_hf_att(dev_, uint8_t(cfg_.attDb / 6)) == 0;
    }
    return true;
}

} // namespace player
