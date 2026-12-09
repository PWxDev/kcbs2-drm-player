#include "hackrf_source.h"

#include <dlfcn.h>

#include <algorithm>
#include <vector>

namespace player {

namespace {
struct HackRfDeviceList {
    char** serial_numbers;
    int* usb_board_ids;
    int* usb_device_index;
    int devicecount;
    void** usb_devices;
    int usb_devicecount;
};

struct HackRfApi {
    void* handle = nullptr;
    int (*init)(void) = nullptr;
    int (*exit)(void) = nullptr;
    HackRfDeviceList* (*device_list)(void) = nullptr;
    void (*device_list_free)(HackRfDeviceList*) = nullptr;
    int (*open)(void**) = nullptr;
    int (*open_by_serial)(const char*, void**) = nullptr;
    int (*close)(void*) = nullptr;
    int (*set_sample_rate)(void*, double) = nullptr;
    int (*set_baseband_filter_bandwidth)(void*, uint32_t) = nullptr;
    int (*set_freq)(void*, uint64_t) = nullptr;
    int (*set_lna_gain)(void*, uint32_t) = nullptr;
    int (*set_vga_gain)(void*, uint32_t) = nullptr;
    int (*set_amp_enable)(void*, uint8_t) = nullptr;
    int (*start_rx)(void*, int (*)(void*), void*) = nullptr;
    int (*stop_rx)(void*) = nullptr;
    bool ok = false;

    HackRfApi() {
        handle = dlopen("libhackrf.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!handle) handle = dlopen("libhackrf.so", RTLD_LAZY | RTLD_LOCAL);
        if (!handle) return;
        init = reinterpret_cast<decltype(init)>(dlsym(handle, "hackrf_init"));
        exit = reinterpret_cast<decltype(exit)>(dlsym(handle, "hackrf_exit"));
        device_list = reinterpret_cast<decltype(device_list)>(dlsym(handle, "hackrf_device_list"));
        device_list_free = reinterpret_cast<decltype(device_list_free)>(dlsym(handle, "hackrf_device_list_free"));
        open = reinterpret_cast<decltype(open)>(dlsym(handle, "hackrf_open"));
        open_by_serial = reinterpret_cast<decltype(open_by_serial)>(dlsym(handle, "hackrf_open_by_serial"));
        close = reinterpret_cast<decltype(close)>(dlsym(handle, "hackrf_close"));
        set_sample_rate = reinterpret_cast<decltype(set_sample_rate)>(dlsym(handle, "hackrf_set_sample_rate"));
        set_baseband_filter_bandwidth = reinterpret_cast<decltype(set_baseband_filter_bandwidth)>(dlsym(handle, "hackrf_set_baseband_filter_bandwidth"));
        set_freq = reinterpret_cast<decltype(set_freq)>(dlsym(handle, "hackrf_set_freq"));
        set_lna_gain = reinterpret_cast<decltype(set_lna_gain)>(dlsym(handle, "hackrf_set_lna_gain"));
        set_vga_gain = reinterpret_cast<decltype(set_vga_gain)>(dlsym(handle, "hackrf_set_vga_gain"));
        set_amp_enable = reinterpret_cast<decltype(set_amp_enable)>(dlsym(handle, "hackrf_set_amp_enable"));
        start_rx = reinterpret_cast<decltype(start_rx)>(dlsym(handle, "hackrf_start_rx"));
        stop_rx = reinterpret_cast<decltype(stop_rx)>(dlsym(handle, "hackrf_stop_rx"));
        ok = init && open && close && set_sample_rate && set_freq && start_rx && stop_rx;
        if (ok) init();
    }
};

HackRfApi& hackrfApi() {
    static HackRfApi api;
    return api;
}
} // namespace

bool HackRfSource::isAvailable() {
    return hackrfApi().ok;
}

std::vector<std::string> HackRfSource::listDevices() {
    std::vector<std::string> out;
    auto& api = hackrfApi();
    if (!api.ok || !api.device_list || !api.device_list_free) return out;
    HackRfDeviceList* list = api.device_list();
    if (!list) return out;
    for (int i = 0; i < list->devicecount; ++i) {
        const char* sn = (list->serial_numbers && list->serial_numbers[i]) ? list->serial_numbers[i] : "";
        out.emplace_back(sn[0] ? sn : ("HackRF #" + std::to_string(i)));
    }
    api.device_list_free(list);
    return out;
}

HackRfSource::HackRfSource(HackRfConfig cfg) : cfg_(std::move(cfg)) {}

HackRfSource::~HackRfSource() {
    stop();
}

void HackRfSource::setStatus(const std::string& s) {
    std::lock_guard<std::mutex> lk(statusMtx_);
    status_ = s;
}

std::string HackRfSource::statusText() const {
    std::lock_guard<std::mutex> lk(statusMtx_);
    return status_;
}

int HackRfSource::rxCallback(Transfer* transfer) {
    if (!transfer) return -1;
    auto* self = static_cast<HackRfSource*>(transfer->rx_ctx);
    if (!self || !self->running_.load(std::memory_order_relaxed) || !self->cb_) return -1;
    const size_t n = size_t(std::max(0, transfer->valid_length)) / 2;
    if (n == 0) return 0;
    const auto* raw = reinterpret_cast<const int8_t*>(transfer->buffer);
    std::vector<std::complex<float>> out(n);
    constexpr float inv = 1.0f / 128.0f;
    for (size_t i = 0; i < n; ++i) {
        out[i] = {float(raw[2 * i]) * inv, float(raw[2 * i + 1]) * inv};
    }
    self->cb_(out.data(), n, self->cfg_.sampleRate);
    return 0;
}

bool HackRfSource::start(IqCallback cb) {
    stop();
    if (!hackrfApi().ok) {
        setStatus("libhackrf.so.0 not installed");
        return false;
    }
    const int rc = (!cfg_.serial.empty() && hackrfApi().open_by_serial)
                       ? hackrfApi().open_by_serial(cfg_.serial.c_str(), &dev_)
                       : hackrfApi().open(&dev_);
    if (rc != 0 || !dev_) {
        setStatus("Failed to open HackRF hardware (rc=" + std::to_string(rc) + ")");
        dev_ = nullptr;
        return false;
    }

    hackrfApi().set_sample_rate(dev_, cfg_.sampleRate);
    if (hackrfApi().set_baseband_filter_bandwidth) {
        hackrfApi().set_baseband_filter_bandwidth(dev_, 1750000);
    }
    hackrfApi().set_freq(dev_, uint64_t(cfg_.centerHz));
    if (hackrfApi().set_lna_gain) hackrfApi().set_lna_gain(dev_, uint32_t(std::clamp(cfg_.lnaGainDb, 0, 40)));
    if (hackrfApi().set_vga_gain) hackrfApi().set_vga_gain(dev_, uint32_t(std::clamp(cfg_.vgaGainDb, 0, 62)));
    if (hackrfApi().set_amp_enable) hackrfApi().set_amp_enable(dev_, cfg_.ampEnable ? 1 : 0);

    cb_ = std::move(cb);
    running_.store(true, std::memory_order_relaxed);
    if (hackrfApi().start_rx(dev_, reinterpret_cast<int (*)(void*)>(&HackRfSource::rxCallback), this) != 0) {
        running_.store(false, std::memory_order_relaxed);
        hackrfApi().close(dev_);
        dev_ = nullptr;
        setStatus("hackrf_start_rx failed");
        return false;
    }
    setStatus("Streaming HackRF (" + std::to_string(int(cfg_.sampleRate / 1e6)) + " MSPS)");
    return true;
}

void HackRfSource::stop() {
    running_.store(false, std::memory_order_relaxed);
    if (dev_ && hackrfApi().ok) {
        hackrfApi().stop_rx(dev_);
        hackrfApi().close(dev_);
        dev_ = nullptr;
    }
    setStatus("Stopped");
}

bool HackRfSource::setFrequency(double hz) {
    cfg_.centerHz = hz;
    if (dev_ && hackrfApi().ok) {
        return hackrfApi().set_freq(dev_, uint64_t(hz)) == 0;
    }
    return true;
}

bool HackRfSource::setGain(double gainDb) {
    cfg_.vgaGainDb = std::clamp(int(gainDb) & ~1, 0, 62);
    if (dev_ && hackrfApi().ok && hackrfApi().set_vga_gain) {
        return hackrfApi().set_vga_gain(dev_, uint32_t(cfg_.vgaGainDb)) == 0;
    }
    return true;
}

} // namespace player
