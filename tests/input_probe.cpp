// SPDX-License-Identifier: GPL-2.0-or-later
#include "sources/file_source.h"
#include "sources/net_iq_source.h"
#include "audio_out.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

using namespace player;
using namespace std::chrono_literals;

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::string mode = argv[1];
    std::atomic<size_t> count{0};
    auto collect = [&](const std::complex<float>* samples, size_t n, double rate) {
        for (size_t i = 0; i < n; ++i)
            std::printf("%.9g %.9g %.9g\n", samples[i].real(), samples[i].imag(), rate);
        count += n;
    };
    if (mode == "file") {
        if (argc != 3) return 2;
        FileSourceConfig cfg;
        cfg.path = std::string(u8"测试 한글/IQ sample.") + argv[2];
        cfg.loop = cfg.realtimePacing = false;
        if (std::string(argv[2]) == "wav") {
            AudioOut out;
            if (!out.startWavRecording(cfg.path)) return 3;
            std::array<float, 2> sample{1, -1};
            out.pushPcm(&sample, 1);
            out.stopWavRecording();
            if (!out.startWavRecording(cfg.path) || out.recordingPath() == cfg.path) return 4;
        }
        FileSource file(cfg);
        if (!file.start(collect)) {
            std::fprintf(stderr, "%s\n", file.statusText().c_str());
            return 5;
        }
        while (file.isRunning()) std::this_thread::sleep_for(1ms);
        file.stop();
        return count ? 0 : 6;
    }
    if (argc != 3) return 2;
    NetIqConfig cfg;
    cfg.protocol = mode == "rtl" || mode == "retry" ? NetProtocol::RtlTcp :
                   mode == "kiwi" ? NetProtocol::KiwiSdr : NetProtocol::UberSdr;
    cfg.autoReconnect = mode == "retry";
    cfg.port = std::stoi(argv[2]);
    cfg.path = mode == "kiwi" ? "/SND" : "/ws";
    cfg.useTls = mode == "tls" || mode == "wrong-host" || mode == "untrusted";
    cfg.host = mode == "wrong-host" ? "localhost" : "127.0.0.1";
    NetIqSource source(cfg);
    if (!source.start(collect)) return 7;
    const auto deadline = std::chrono::steady_clock::now() + 7s;
    while (source.isRunning() && !(cfg.autoReconnect && count >= 2)) {
        if (std::chrono::steady_clock::now() >= deadline) return 8;
        std::this_thread::sleep_for(5ms);
    }
    std::fprintf(stderr, "%s\n", source.statusText().c_str());
    source.stop();
    return 0;
}
