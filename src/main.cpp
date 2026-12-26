// SPDX-License-Identifier: GPL-2.0-or-later
// KCBS2 DRM Player | PWxDev | https://github.com/PWxDev/kcbs2-drm-player
#include "player_controller.h"
#include "sources/iq_source.h"
#include "ui_app.h"
#include "version_info.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#ifdef _WIN32
#include <filesystem>
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

int printBackends(bool checkPackage) {
    int found = 0;
    const auto backends = player::probeAllBackends();
    std::printf("Available IQ input backends:\n");
    for (const auto& b : backends) {
        if (b.available && (b.library == "librtlsdr" || b.library == "libairspyhf" ||
                            b.library == "libhackrf" || b.library == "libsndfile")) ++found;
        std::printf("  %-42s %-24s %s (%s)\n",
                    b.name.c_str(),
                    b.library.c_str(),
                    b.available ? "AVAILABLE" : "UNAVAILABLE",
                    b.note.c_str());
    }
    return checkPackage && found != 4 ? 1 : 0;
}

int runHeadlessVerify(const std::string& path, double sampleRate, double maxSeconds, double offsetHz, double filterHz) {
    player::PlayerController ctrl;
    ctrl.setChannelBandwidthHz(filterHz);
    player::FileSourceConfig cfg;
    cfg.path = path;
    cfg.rawSampleRate = sampleRate;
    cfg.centerHz = 3205000.0;
    cfg.loop = false;
    cfg.realtimePacing = false;
    cfg.maxSeconds = maxSeconds;

    const auto t0 = std::chrono::steady_clock::now();
    if (!ctrl.startFile(cfg, false, offsetHz)) {
        const auto s = ctrl.snapshot();
        std::fprintf(stderr, "verify-iq failed to start: %s\n", s.sourceStatus.c_str());
        return 2;
    }

    while (ctrl.snapshot().running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ctrl.stop(); // Drains worker queue cleanly and saves final telemetry
    const auto t1 = std::chrono::steady_clock::now();
    const double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    const player::UiSnapshot snap = ctrl.snapshot();
    const auto& st = snap.drmStatus;

    float fftPeakDb = -140.0f;
    double fftPeakHz = snap.centerHz;
    if (!snap.fft.spectrumDb.empty()) {
        const int n = int(snap.fft.spectrumDb.size());
        const auto it = std::max_element(snap.fft.spectrumDb.begin(), snap.fft.spectrumDb.end());
        const int idx = int(it - snap.fft.spectrumDb.begin());
        fftPeakDb = *it;
        fftPeakHz = snap.fft.centerHz + (double(idx) / double(n - 1) - 0.5) * snap.fft.sampleRate;
    }

    std::printf(
        "elapsed_ms=%.2f rate=%.0f FAC=%d/%d SDC=%d/%d SNR=%.2fdB sync=%d "
        "pcm_samples=%llu rms=%.6f clips=%llu evs_frames=%llu fft_frames=%llu "
        "fft_peak=%.2fdBFS@%.3fMHz drops=%llu\n",
        elapsedMs,
        snap.sampleRate,
        st.facGood, st.facTotal,
        st.sdcGood, st.sdcTotal,
        st.snr,
        st.audioSync ? 1 : 0,
        static_cast<unsigned long long>(st.pcmSamples),
        snap.outputRms,
        static_cast<unsigned long long>(snap.clippedSamples),
        static_cast<unsigned long long>(snap.evsTotalFrames),
        static_cast<unsigned long long>(snap.fft.frameCount),
        fftPeakDb,
        fftPeakHz / 1e6,
        static_cast<unsigned long long>(snap.inputChunksDropped)
    );

    std::printf("mode=%d spectrum=%d msc_qam=%d sdc_qam=%d\n", st.mode, st.spectrum, st.mscQam, st.sdcQam);
    if (!st.services.empty()) {
        const auto& svc = st.services[0];
        std::printf("service id=0x%06x label=[%s] codec=[%s]\n",
                    svc.id, svc.label.c_str(), svc.codec.c_str());
    }
    if (!snap.latestTextHeader.empty()) {
        std::printf("text_header=[%s]\n", snap.latestTextHeader.c_str());
    }
    if (!snap.latestKoreanText.empty()) {
        std::printf("latest_text=[%s]\n", snap.latestKoreanText.c_str());
    }
    for (const auto& entry : snap.textLog) {
        std::printf("log [%s] %s\n", entry.timestamp.c_str(), entry.body.c_str());
    }

    return (st.facGood > 0 && st.sdcGood > 0 && snap.clippedSamples == 0) ? 0 : 1;
}

void printUsage(const char* argv0) {
    std::printf(
        "Usage: %s [options] [iq_file]\n"
        "  --list-backends           Probe dynamically loaded SDR & audio file backends\n"
        "  --check-package           Require bundled Windows backends (no USB devices needed)\n"
        "  --verify-iq <path>        Run headless verification on an IQ file and exit\n"
        "  --rate <hz>               Input sample rate for raw .cf32/.cs16/.cs8/.cu8 (default: 48000)\n"
        "  --lpf-hz <hz>             Filter half-width, 3000..15000 (default: 0 for Auto)\n"
        "  --offset-hz <hz>          Tune relative to file center (default: 0)\n"
        "  --max-sec <seconds>       Max seconds to process in --verify-iq (default: full file)\n"
        "  -V, --version             Show version and build information\n"
        "  -h, --help                Show this help message\n",
        argv0
    );
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // The narrow CRT argv loses characters outside the active Windows code page.
    int count = 0;
    wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!wide) return 2;
    std::vector<std::string> storage;
    std::vector<char*> args;
    for (int i = 0; i < count; ++i) storage.push_back(std::filesystem::path(wide[i]).u8string());
    LocalFree(wide);
    for (auto& arg : storage) args.push_back(arg.data());
    argv = args.data();
    argc = count;
#endif
    std::string verifyPath;
    std::string initialGuiFile;
    double rawRate = 48000.0;
    double maxSec = 0.0;
    double offsetHz = 0.0;
    double filterHz = 0.0;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--list-backends" || arg == "--check-package") {
            return printBackends(arg == "--check-package");
        } else if (arg == "--verify-iq" && i + 1 < argc) {
            verifyPath = argv[++i];
        } else if ((arg == "--rate" || arg == "--max-sec" || arg == "--offset-hz" || arg == "--lpf-hz") && i + 1 < argc) {
            const char* text = argv[++i];
            char* end = nullptr;
            const double value = std::strtod(text, &end);
            if (end == text || *end || !std::isfinite(value) ||
                (arg == "--lpf-hz" && value != 0 && (value < 3000 || value > 15000)) ||
                (arg == "--rate" && (value < 1 || value > 1e9)) ||
                (arg == "--max-sec" && (value < 0 || value > 1e9))) {
                std::fprintf(stderr, "Invalid number for %s\n", arg.c_str());
                return 2;
            }
            if (arg == "--rate") rawRate = value;
            else if (arg == "--max-sec") maxSec = value;
            else if (arg == "--lpf-hz") filterHz = value;
            else offsetHz = value;
        } else if (arg == "-V" || arg == "--version") {
            std::printf("kcbs2-drm-player %s (built %s %s)\n", KCBS2_VERSION_DISPLAY, __DATE__, __TIME__);
            std::puts("PWxDev | GPL-2.0-or-later | https://github.com/PWxDev/kcbs2-drm-player");
            return 0;
        } else if (arg == "-h" || arg == "--help") {
            printUsage(argv[0]);
            return 0;
        } else if (!arg.empty() && arg[0] != '-') {
            initialGuiFile = arg;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
            printUsage(argv[0]);
            return 2;
        }
    }

    if (!verifyPath.empty()) {
        return runHeadlessVerify(verifyPath, rawRate, maxSec, offsetHz, filterHz);
    }
    return player::runGuiApp(initialGuiFile);
}
