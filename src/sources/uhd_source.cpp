#include "uhd_source.h"

#include <dlfcn.h>

#include <algorithm>
#include <vector>

namespace player {

namespace {

enum UhdTunePolicy : int {
    UHD_POLICY_NONE = 78,
    UHD_POLICY_AUTO = 65,
    UHD_POLICY_MANUAL = 77
};

struct UhdTuneRequest {
    double target_freq;
    UhdTunePolicy rf_freq_policy;
    double rf_freq;
    UhdTunePolicy dsp_freq_policy;
    double dsp_freq;
    char* args;
};

struct UhdTuneResult {
    double clipped_rf_freq;
    double target_rf_freq;
    double actual_rf_freq;
    double target_dsp_freq;
    double actual_dsp_freq;
};

struct UhdStreamArgs {
    char* cpu_format;
    char* otw_format;
    char* args;
    size_t* channel_list;
    int n_channels;
};

struct UhdStreamCmd {
    int stream_mode; // 97 = START_CONTINUOUS, 111 = STOP_CONTINUOUS
    size_t num_samps;
    bool stream_now;
    int64_t time_spec_full_secs;
    double time_spec_frac_secs;
};

struct UhdApi {
    void* handle = nullptr;
    int (*usrp_find)(const char*, void**) = nullptr;
    int (*string_vector_make)(void**) = nullptr;
    int (*string_vector_free)(void**) = nullptr;
    int (*string_vector_size)(void*, size_t*) = nullptr;
    int (*string_vector_at)(void*, size_t, char*, size_t) = nullptr;
    int (*usrp_make)(void**, const char*) = nullptr;
    int (*usrp_free)(void**) = nullptr;
    int (*usrp_set_clock_source)(void*, const char*, size_t) = nullptr;
    int (*usrp_set_rx_antenna)(void*, const char*, size_t) = nullptr;
    int (*usrp_set_rx_rate)(void*, double, size_t) = nullptr;
    int (*usrp_get_rx_rate)(void*, size_t, double*) = nullptr;
    int (*usrp_set_rx_freq)(void*, UhdTuneRequest*, size_t, UhdTuneResult*) = nullptr;
    int (*usrp_set_rx_gain)(void*, double, size_t, const char*) = nullptr;
    int (*usrp_get_rx_stream)(void*, UhdStreamArgs*, void*) = nullptr;
    int (*rx_streamer_make)(void**) = nullptr;
    int (*rx_streamer_free)(void**) = nullptr;
    int (*rx_streamer_max_num_samps)(void*, size_t*) = nullptr;
    int (*rx_streamer_issue_stream_cmd)(void*, const UhdStreamCmd*) = nullptr;
    int (*rx_streamer_recv)(void*, void**, size_t, void**, double, bool, size_t*) = nullptr;
    int (*rx_metadata_make)(void**) = nullptr;
    int (*rx_metadata_free)(void**) = nullptr;
    int (*rx_metadata_error_code)(void*, int*) = nullptr;
    bool ok = false;

    UhdApi() {
        handle = dlopen("libuhd.so.4.9.0", RTLD_LAZY | RTLD_LOCAL);
        if (!handle) handle = dlopen("libuhd.so", RTLD_LAZY | RTLD_LOCAL);
        if (!handle) return;
        usrp_find = reinterpret_cast<decltype(usrp_find)>(dlsym(handle, "uhd_usrp_find"));
        string_vector_make = reinterpret_cast<decltype(string_vector_make)>(dlsym(handle, "uhd_string_vector_make"));
        string_vector_free = reinterpret_cast<decltype(string_vector_free)>(dlsym(handle, "uhd_string_vector_free"));
        string_vector_size = reinterpret_cast<decltype(string_vector_size)>(dlsym(handle, "uhd_string_vector_size"));
        string_vector_at = reinterpret_cast<decltype(string_vector_at)>(dlsym(handle, "uhd_string_vector_at"));
        usrp_make = reinterpret_cast<decltype(usrp_make)>(dlsym(handle, "uhd_usrp_make"));
        usrp_free = reinterpret_cast<decltype(usrp_free)>(dlsym(handle, "uhd_usrp_free"));
        usrp_set_clock_source = reinterpret_cast<decltype(usrp_set_clock_source)>(dlsym(handle, "uhd_usrp_set_clock_source"));
        usrp_set_rx_antenna = reinterpret_cast<decltype(usrp_set_rx_antenna)>(dlsym(handle, "uhd_usrp_set_rx_antenna"));
        usrp_set_rx_rate = reinterpret_cast<decltype(usrp_set_rx_rate)>(dlsym(handle, "uhd_usrp_set_rx_rate"));
        usrp_get_rx_rate = reinterpret_cast<decltype(usrp_get_rx_rate)>(dlsym(handle, "uhd_usrp_get_rx_rate"));
        usrp_set_rx_freq = reinterpret_cast<decltype(usrp_set_rx_freq)>(dlsym(handle, "uhd_usrp_set_rx_freq"));
        usrp_set_rx_gain = reinterpret_cast<decltype(usrp_set_rx_gain)>(dlsym(handle, "uhd_usrp_set_rx_gain"));
        usrp_get_rx_stream = reinterpret_cast<decltype(usrp_get_rx_stream)>(dlsym(handle, "uhd_usrp_get_rx_stream"));
        rx_streamer_make = reinterpret_cast<decltype(rx_streamer_make)>(dlsym(handle, "uhd_rx_streamer_make"));
        rx_streamer_free = reinterpret_cast<decltype(rx_streamer_free)>(dlsym(handle, "uhd_rx_streamer_free"));
        rx_streamer_max_num_samps = reinterpret_cast<decltype(rx_streamer_max_num_samps)>(dlsym(handle, "uhd_rx_streamer_max_num_samps"));
        rx_streamer_issue_stream_cmd = reinterpret_cast<decltype(rx_streamer_issue_stream_cmd)>(dlsym(handle, "uhd_rx_streamer_issue_stream_cmd"));
        rx_streamer_recv = reinterpret_cast<decltype(rx_streamer_recv)>(dlsym(handle, "uhd_rx_streamer_recv"));
        rx_metadata_make = reinterpret_cast<decltype(rx_metadata_make)>(dlsym(handle, "uhd_rx_metadata_make"));
        rx_metadata_free = reinterpret_cast<decltype(rx_metadata_free)>(dlsym(handle, "uhd_rx_metadata_free"));
        rx_metadata_error_code = reinterpret_cast<decltype(rx_metadata_error_code)>(dlsym(handle, "uhd_rx_metadata_error_code"));
        ok = usrp_make && usrp_free && usrp_set_rx_rate && usrp_set_rx_freq && usrp_set_rx_gain &&
             usrp_get_rx_stream && rx_streamer_make && rx_streamer_free && rx_streamer_max_num_samps &&
             rx_streamer_issue_stream_cmd && rx_streamer_recv && rx_metadata_make && rx_metadata_free;
    }
};

UhdApi& uhdApi() {
    static UhdApi api;
    return api;
}

} // namespace

bool UhdSource::isAvailable() {
    return uhdApi().ok;
}

std::vector<std::string> UhdSource::listDevices() {
    std::vector<std::string> out;
    auto& api = uhdApi();
    if (!api.ok || !api.usrp_find || !api.string_vector_make || !api.string_vector_free ||
        !api.string_vector_size || !api.string_vector_at) {
        return out;
    }
    void* vec = nullptr;
    if (api.string_vector_make(&vec) != 0 || !vec) return out;
    if (api.usrp_find("", &vec) == 0) {
        size_t n = 0;
        if (api.string_vector_size(vec, &n) == 0) {
            char buf[512];
            for (size_t i = 0; i < n; ++i) {
                buf[0] = '\0';
                if (api.string_vector_at(vec, i, buf, sizeof(buf)) == 0 && buf[0] != '\0') {
                    out.emplace_back(buf);
                }
            }
        }
    }
    api.string_vector_free(&vec);
    return out;
}

UhdSource::UhdSource(UhdConfig cfg) : cfg_(std::move(cfg)) {}

UhdSource::~UhdSource() {
    stop();
}

void UhdSource::setStatus(const std::string& s) {
    std::lock_guard<std::mutex> lk(statusMtx_);
    status_ = s;
}

std::string UhdSource::statusText() const {
    std::lock_guard<std::mutex> lk(statusMtx_);
    return status_;
}

bool UhdSource::start(IqCallback cb) {
    stop();
    if (!uhdApi().ok) {
        setStatus("libuhd.so not installed");
        return false;
    }

    if (uhdApi().usrp_make(&usrp_, cfg_.deviceArgs.c_str()) != 0 || !usrp_) {
        setStatus("Failed to open USRP (" + (cfg_.deviceArgs.empty() ? std::string("default") : cfg_.deviceArgs) + ")");
        usrp_ = nullptr;
        return false;
    }

    if (!cfg_.clockSource.empty() && uhdApi().usrp_set_clock_source) {
        uhdApi().usrp_set_clock_source(usrp_, cfg_.clockSource.c_str(), 0);
    }
    if (!cfg_.antenna.empty() && uhdApi().usrp_set_rx_antenna) {
        uhdApi().usrp_set_rx_antenna(usrp_, cfg_.antenna.c_str(), 0);
    }
    uhdApi().usrp_set_rx_rate(usrp_, cfg_.sampleRate, 0);
    if (uhdApi().usrp_get_rx_rate) {
        double actual = cfg_.sampleRate;
        if (uhdApi().usrp_get_rx_rate(usrp_, 0, &actual) == 0 && actual > 0.0) {
            cfg_.sampleRate = actual;
        }
    }

    UhdTuneRequest req{};
    req.target_freq = cfg_.centerHz;
    req.rf_freq_policy = UHD_POLICY_AUTO;
    req.dsp_freq_policy = UHD_POLICY_AUTO;
    UhdTuneResult res{};
    uhdApi().usrp_set_rx_freq(usrp_, &req, 0, &res);
    uhdApi().usrp_set_rx_gain(usrp_, cfg_.gainDb, 0, "");

    if (uhdApi().rx_streamer_make(&streamer_) != 0 || uhdApi().rx_metadata_make(&md_) != 0) {
        stop();
        setStatus("UHD streamer allocation failed");
        return false;
    }

    size_t chan = 0;
    char cpuFmt[] = "fc32";
    char otwFmt[] = "sc16";
    char emptyArgs[] = "";
    UhdStreamArgs sargs{cpuFmt, otwFmt, emptyArgs, &chan, 1};
    if (uhdApi().usrp_get_rx_stream(usrp_, &sargs, streamer_) != 0) {
        stop();
        setStatus("uhd_usrp_get_rx_stream failed");
        return false;
    }

    cb_ = std::move(cb);
    stopRequested_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_relaxed);
    setStatus("Streaming USRP (" + std::to_string(int(cfg_.sampleRate / 1e3)) + " kSPS)");
    worker_ = std::thread(&UhdSource::runLoop, this);
    return true;
}

void UhdSource::runLoop() {
    size_t maxSamps = 4096;
    uhdApi().rx_streamer_max_num_samps(streamer_, &maxSamps);
    if (maxSamps == 0 || maxSamps > 65536) maxSamps = 4096;

    std::vector<std::complex<float>> buf(maxSamps);
    void* buffs[1] = {buf.data()};

    UhdStreamCmd startCmd{97, 0, true, 0, 0.0};
    uhdApi().rx_streamer_issue_stream_cmd(streamer_, &startCmd);

    while (!stopRequested_.load(std::memory_order_relaxed)) {
        size_t recvd = 0;
        const int err = uhdApi().rx_streamer_recv(streamer_, buffs, maxSamps, &md_, 0.1, false, &recvd);
        if (err == 0 && recvd > 0 && cb_) {
            cb_(buf.data(), recvd, cfg_.sampleRate);
        }
    }

    UhdStreamCmd stopCmd{111, 0, true, 0, 0.0};
    uhdApi().rx_streamer_issue_stream_cmd(streamer_, &stopCmd);
    running_.store(false, std::memory_order_relaxed);
}

void UhdSource::stop() {
    stopRequested_.store(true, std::memory_order_relaxed);
    if (worker_.joinable()) {
        worker_.join();
    }
    if (md_ && uhdApi().ok) {
        uhdApi().rx_metadata_free(&md_);
        md_ = nullptr;
    }
    if (streamer_ && uhdApi().ok) {
        uhdApi().rx_streamer_free(&streamer_);
        streamer_ = nullptr;
    }
    if (usrp_ && uhdApi().ok) {
        uhdApi().usrp_free(&usrp_);
        usrp_ = nullptr;
    }
    running_.store(false, std::memory_order_relaxed);
    setStatus("Stopped");
}

bool UhdSource::setFrequency(double hz) {
    cfg_.centerHz = hz;
    std::lock_guard<std::mutex> lk(ctrlMtx_);
    if (usrp_ && uhdApi().ok) {
        UhdTuneRequest req{};
        req.target_freq = hz;
        req.rf_freq_policy = UHD_POLICY_AUTO;
        req.dsp_freq_policy = UHD_POLICY_AUTO;
        UhdTuneResult res{};
        return uhdApi().usrp_set_rx_freq(usrp_, &req, 0, &res) == 0;
    }
    return true;
}

bool UhdSource::setGain(double gainDb) {
    cfg_.gainDb = gainDb;
    std::lock_guard<std::mutex> lk(ctrlMtx_);
    if (usrp_ && uhdApi().ok) {
        return uhdApi().usrp_set_rx_gain(usrp_, gainDb, 0, "") == 0;
    }
    return true;
}

} // namespace player
