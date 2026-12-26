// SPDX-License-Identifier: GPL-2.0-or-later
// KCBS2 DRM Player | PWxDev | https://github.com/PWxDev/kcbs2-drm-player
#include "ui_app.h"
#include "version_info.h"
#include "sources/airspyhf_source.h"
#include "sources/file_source.h"
#include "sources/hackrf_source.h"
#include "sources/rtlsdr_source.h"
#include "sources/uhd_source.h"

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"

#include <GLFW/glfw3.h>
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <vector>

namespace player {

namespace {

struct AppUiState {
    PlayerController ctrl;
    int sourceIdx = 0;       // 0=File, 1=RTL-SDR, 2=USRP B210, 3=AirspyHF, 4=HackRF, 5=Network
    int activeSourceIdx = -1; // sourceIdx currently streaming, or -1 when stopped
    char filePath[4096] = "";
    std::string activeFilePath;
    std::string fileOffsetOwnerPath;
    int fileRawRateIdx = 0; // 0=48k, 1=12k, 2=192k, 3=1024k, 4=2400k
    bool fileLoop = true;
    int fileSpeedIdx = 1; // 0=0.5x, 1=1x, 2=2x, 3=4x

    double centerKHz = 3205.0;
    double loOffsetKHz = 0.0;
    float tuneOffsetHz = 0.0f;
    std::array<float, 6> tuneOffsetBySource{};
    float gainDb = 38.0f;
    int filterBwIdx = 3; // 0=+/-7.5k, 1=+/-5.5k, 2=+/-12k, 3=auto
    int fftZoomIdx = 0;  // 0=Full, 1=+/-100k, 2=+/-25k

    // Enumerated hardware & audio devices
    std::vector<std::string> rtlDevices;
    std::vector<std::string> uhdDevices;
    std::vector<uint64_t> airspySerials;
    std::vector<std::string> airspyDevices;
    std::vector<std::string> hackrfDevices;
    std::vector<AudioDeviceInfo> audioDevices;
    int audioDevIdx = 0;
    std::string savedAudioDevName;

    // RTL-SDR
    int rtlDevIdx = 0;
    int rtlRateIdx = 0; // 1024k, 2048k, 2400k
    bool rtlAgc = false;
    int rtlDirectMode = 0; // 0=Off (V4/Upconv), 1=I, 2=Q (V3 HF)

    // USRP B210
    int uhdDevIdx = 0;
    char uhdArgs[256] = "";
    int uhdRateIdx = 0; // 500k, 1000k, 2000k
    char uhdAntenna[32] = "RX2";
    char uhdClock[32] = "internal";

    // Airspy HF+
    int airspyDevIdx = 0;
    int airspyRateIdx = 0; // 192k, 768k
    bool airspyAgc = true;
    bool airspyLna = true;
    int airspyAtt = 0;

    // HackRF
    int hackrfDevIdx = 0;
    int hackrfRateIdx = 0; // 2M, 4M
    int hackrfLna = 32;
    int hackrfVga = 24;
    bool hackrfAmp = false;

    // Network IQ
    int netProtoIdx = 0; // 0=UberSDR, 1=KiwiSDR, 2=rtl_tcp
    char netHost[256] = "7l4iou.tunnel.ubersdr.org";
    int netPort = 443;
    char netPath[256] = "/ws";
    bool netTls = true;
    bool netReconnect = false;
    int netRtlRateIdx = 0;

    // Display & Audio
    float minDb = -110.0f;
    float maxDb = -10.0f;
    float volume = 0.85f;
    bool muted = false;
    char wavPath[256] = "";
    std::string uiToast;

    std::vector<BackendInfo> backends;
    GLuint wfTex = 0;
    uint64_t lastWfFrame = 0;
    ImFont* cjkFont = nullptr;
    bool showCreditsModal = false;

    // IQ file selection (drag-and-drop, native dialog, built-in fallback browser)
    std::mutex pickerMtx;
    std::atomic<bool> pickerBusy{false};
    std::string pendingSelectedPath;
    bool pendingOpenFallbackBrowser = false;
    std::thread pickerThread;

    bool showFileBrowserModal = false;
    bool browserIqFilter = true;
    std::string browserDir;
    std::vector<std::filesystem::directory_entry> browserEntries;
    int browserSelectedIdx = -1;
    std::string browserError;
};

constexpr double kFileRates[] = {48000.0, 12000.0, 192000.0, 1024000.0, 2400000.0};
constexpr float kSpeeds[] = {0.5f, 1.0f, 2.0f, 4.0f};
constexpr double kRtlRates[] = {1024000.0, 2048000.0, 2400000.0};
constexpr double kUhdRates[] = {500000.0, 1000000.0, 2000000.0};
constexpr double kAirspyRates[] = {192000.0, 768000.0};
constexpr double kHackrfRates[] = {2000000.0, 4000000.0};

void setupStyle() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 0.0f;
    s.FrameRounding = 3.0f;
    s.ChildRounding = 4.0f;
    s.GrabRounding = 3.0f;
    s.FramePadding = ImVec2(7, 4);
    s.ItemSpacing = ImVec2(8, 5);
    s.Colors[ImGuiCol_WindowBg] = ImVec4(0.08f, 0.10f, 0.13f, 1.0f);
    s.Colors[ImGuiCol_ChildBg] = ImVec4(0.11f, 0.13f, 0.17f, 1.0f);
    s.Colors[ImGuiCol_FrameBg] = ImVec4(0.16f, 0.19f, 0.25f, 1.0f);
    s.Colors[ImGuiCol_Header] = ImVec4(0.20f, 0.42f, 0.65f, 0.75f);
    s.Colors[ImGuiCol_Button] = ImVec4(0.18f, 0.34f, 0.54f, 1.0f);
    s.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.25f, 0.46f, 0.72f, 1.0f);
}

void drawSyncPill(const char* label, bool on, ImU32 activeCol) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 sz(std::max(52.0f, ImGui::CalcTextSize(label).x + 16.0f),
                    ImGui::GetFrameHeight());
    const ImU32 bg = on ? activeCol : IM_COL32(45, 50, 60, 255);
    const ImU32 fg = on ? IM_COL32(15, 20, 25, 255) : IM_COL32(150, 160, 175, 255);
    dl->AddRectFilled(p, ImVec2(p.x + sz.x, p.y + sz.y), bg, 4.0f);
    const ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(p.x + (sz.x - ts.x) * 0.5f, p.y + (sz.y - ts.y) * 0.5f), fg, label);
    ImGui::Dummy(sz);
}

void drawConstellationBox(const char* title, const std::vector<std::complex<float>>& pts, ImU32 col, float sizePx) {
    ImGui::BeginGroup();
    ImGui::TextDisabled("%s (%zu)", title, pts.size());
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 br(p.x + sizePx, p.y + sizePx);
    dl->AddRectFilled(p, br, IM_COL32(10, 14, 22, 255), 3.0f);
    dl->AddRect(p, br, IM_COL32(55, 65, 85, 255), 3.0f);
    const float cx = p.x + sizePx * 0.5f;
    const float cy = p.y + sizePx * 0.5f;
    dl->AddLine(ImVec2(p.x, cy), ImVec2(br.x, cy), IM_COL32(40, 48, 62, 255));
    dl->AddLine(ImVec2(cx, p.y), ImVec2(cx, br.y), IM_COL32(40, 48, 62, 255));
    const float scale = sizePx * 0.34f;
    const size_t step = std::max<size_t>(1, pts.size() / 400);
    for (size_t i = 0; i < pts.size(); i += step) {
        const float x = std::clamp(cx + pts[i].real() * scale, p.x + 2.0f, br.x - 2.0f);
        const float y = std::clamp(cy - pts[i].imag() * scale, p.y + 2.0f, br.y - 2.0f);
        dl->AddRectFilled(ImVec2(x - 1.0f, y - 1.0f), ImVec2(x + 1.5f, y + 1.5f), col);
    }
    ImGui::Dummy(ImVec2(sizePx, sizePx));
    ImGui::EndGroup();
}

void drawCirBox(const drm::Status& st, float widthPx, float heightPx) {
    ImGui::TextDisabled("Channel Impulse Response (CIR)");
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 br(p.x + widthPx, p.y + heightPx);
    dl->AddRectFilled(p, br, IM_COL32(10, 14, 22, 255), 3.0f);
    dl->AddRect(p, br, IM_COL32(55, 65, 85, 255), 3.0f);

    if (st.cirDb.size() >= 2 && st.cirMs.size() == st.cirDb.size()) {
        const float minMs = st.cirMs.front();
        const float maxMs = std::max(minMs + 0.1f, st.cirMs.back());
        float peakDb = -100.0f;
        for (float v : st.cirDb) {
            if (std::isfinite(v) && v > peakDb) peakDb = v;
        }
        const float maxDb = peakDb + 3.0f;
        const float minDb = peakDb - 37.0f;

        if (st.cirGuardEndMs > st.cirGuardStartMs) {
            const float gx0 = p.x + std::clamp((st.cirGuardStartMs - minMs) / (maxMs - minMs), 0.0f, 1.0f) * widthPx;
            const float gx1 = p.x + std::clamp((st.cirGuardEndMs - minMs) / (maxMs - minMs), 0.0f, 1.0f) * widthPx;
            dl->AddRectFilled(ImVec2(gx0, p.y + 1), ImVec2(gx1, br.y - 1), IM_COL32(30, 90, 60, 75));
        }

        for (float rel : {-15.0f, -30.0f}) {
            const float dbNorm = std::clamp((peakDb + rel - minDb) / (maxDb - minDb), 0.0f, 1.0f);
            const float y = br.y - dbNorm * (heightPx - 6.0f) - 3.0f;
            dl->AddLine(ImVec2(p.x + 1.0f, y), ImVec2(br.x - 1.0f, y), IM_COL32(35, 44, 62, 220));
        }

        const size_t n = st.cirDb.size();
        std::vector<ImVec2> cpts;
        cpts.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            const float x = p.x + ((st.cirMs[i] - minMs) / (maxMs - minMs)) * widthPx;
            const float y = br.y - std::clamp((st.cirDb[i] - minDb) / (maxDb - minDb), 0.0f, 1.0f) * (heightPx - 6.0f) - 3.0f;
            cpts.emplace_back(x, y);
        }
        for (size_t i = 1; i < cpts.size(); ++i) {
            dl->AddQuadFilled(
                ImVec2(cpts[i - 1].x, br.y - 2.0f),
                cpts[i - 1],
                cpts[i],
                ImVec2(cpts[i].x, br.y - 2.0f),
                IM_COL32(65, 195, 155, 45)
            );
        }
        dl->AddPolyline(cpts.data(), int(cpts.size()), IM_COL32(90, 220, 175, 255), ImDrawFlags_None, 1.6f);
    }
    ImGui::Dummy(ImVec2(widthPx, heightPx));
}

void drawEvsTimeline(const UiSnapshot& snap, float widthPx) {
    const uint64_t tot = std::max<uint64_t>(1, snap.evsTotalFrames);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::Text("4-Role EVS Modes (60/1.2s) | Decoded %.1f%%",
                100.0 * double(snap.evsDecoded) / double(tot));
    ImGui::Text("HQ %.1f%% | TCX %.1f%% | ACELP %.1f%% | Inact %.1f%%",
                100.0 * double(snap.evsHq) / double(tot),
                100.0 * double(snap.evsTcx) / double(tot),
                100.0 * double(snap.evsAcelp) / double(tot),
                100.0 * double(snap.evsInact) / double(tot));
    ImGui::PopTextWrapPos();

    const float rowH = 13.0f;
    const float h = rowH * 4.0f + 6.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 br(p.x + widthPx, p.y + h);
    dl->AddRectFilled(p, br, IM_COL32(12, 16, 24, 255), 3.0f);
    dl->AddRect(p, br, IM_COL32(55, 65, 85, 255), 3.0f);

    const float labelW = 46.0f;
    for (int r = 0; r < 4; ++r) {
        char rbuf[8];
        std::snprintf(rbuf, sizeof(rbuf), "Role %d", r);
        dl->AddText(ImVec2(p.x + 4.0f, p.y + 3.0f + r * rowH), IM_COL32(170, 180, 195, 255), rbuf);
    }

    const int cols = 120;
    const float plotW = std::max(60.0f, widthPx - labelW - 6.0f);
    const float cellW = plotW / float(cols);
    const int offset = std::max(0, cols - int(snap.evsHistory.size()));

    for (size_t c = 0; c < snap.evsHistory.size(); ++c) {
        const float x0 = p.x + labelW + float(offset + int(c)) * cellW;
        const float x1 = std::max(x0 + 1.5f, x0 + cellW - 1.0f);
        for (int r = 0; r < 4; ++r) {
            const uint8_t raw = snap.evsHistory[c][size_t(r)];
            const uint8_t m = raw & drm::kEvsModeMask;
            const bool dec = (raw & drm::kEvsModeDecodedFlag) != 0;
            const int alpha = dec ? 245 : 85;
            ImU32 col = IM_COL32(45, 50, 60, 120);
            if (m == uint8_t(drm::EvsFrameMode::Hq)) col = IM_COL32(40, 195, 245, alpha);
            else if (m == uint8_t(drm::EvsFrameMode::Tcx)) col = IM_COL32(60, 220, 120, alpha);
            else if (m == uint8_t(drm::EvsFrameMode::Acelp)) col = IM_COL32(250, 185, 45, alpha);
            else if (m == uint8_t(drm::EvsFrameMode::Inact)) col = IM_COL32(110, 120, 140, alpha);
            const float y0 = p.y + 3.0f + float(r) * rowH + 1.0f;
            const float y1 = y0 + rowH - 2.0f;
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col, 1.0f);
        }
    }

    ImGui::Dummy(ImVec2(widthPx, h));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Legend: Cyan=HQ | Green=TCX20 | Amber=ACELP | Grey=Inact (Bright=Recovered)");
    ImGui::PopTextWrapPos();
}

std::string normalizeUiPath(const std::string& raw);

void startSelectedSource(AppUiState& ui) {
    static constexpr double kFilterBws[] = {7500.0, 5500.0, 12000.0, 0.0};
    const double rfHz = ui.centerKHz * 1000.0;
    const double hwHz = (ui.centerKHz + ui.loOffsetKHz) * 1000.0;
    ui.uiToast.clear();

    std::string normalizedFilePath;
    if (ui.sourceIdx == 0) {
        normalizedFilePath = normalizeUiPath(ui.filePath);
        if (!ui.fileOffsetOwnerPath.empty() && !normalizedFilePath.empty() &&
            normalizedFilePath != ui.fileOffsetOwnerPath) {
            ui.tuneOffsetBySource[0] = 0.0f;
        }
    }

    // Stop any previous worker thread before updating DSP/offset parameters so
    // the retiring worker cannot sanitize the new source's offset against the old rate.
    ui.ctrl.stop();
    ui.activeSourceIdx = -1;
    ui.activeFilePath.clear();
    ui.tuneOffsetHz = ui.tuneOffsetBySource[size_t(ui.sourceIdx)];
    ui.ctrl.setLoOffsetHz((ui.sourceIdx == 0) ? 0.0 : (ui.loOffsetKHz * 1000.0), false);
    ui.ctrl.setChannelBandwidthHz(kFilterBws[std::clamp(ui.filterBwIdx, 0, 3)]);
    ui.ctrl.setTuneOffsetHz(double(ui.tuneOffsetHz));

    bool ok = false;
    switch (ui.sourceIdx) {
        case 0: {
            FileSourceConfig cfg;
            cfg.path = ui.filePath;
            cfg.rawSampleRate = kFileRates[ui.fileRawRateIdx];
            cfg.centerHz = rfHz;
            cfg.loop = ui.fileLoop;
            cfg.realtimePacing = true;
            cfg.playbackSpeed = kSpeeds[ui.fileSpeedIdx];
            ok = ui.ctrl.startFile(cfg, true, double(ui.tuneOffsetHz));
            break;
        }
        case 1: {
            RtlSdrConfig cfg;
            cfg.deviceIndex = ui.rtlDevIdx;
            cfg.centerHz = hwHz;
            cfg.sampleRate = kRtlRates[ui.rtlRateIdx];
            cfg.gainDb = ui.gainDb;
            cfg.agc = ui.rtlAgc;
            cfg.directSampling = ui.rtlDirectMode;
            ok = ui.ctrl.startRtlSdr(cfg, true, double(ui.tuneOffsetHz));
            break;
        }
        case 2: {
            UhdConfig cfg;
            cfg.deviceArgs = ui.uhdArgs;
            cfg.centerHz = hwHz;
            cfg.sampleRate = kUhdRates[ui.uhdRateIdx];
            cfg.gainDb = ui.gainDb;
            cfg.antenna = ui.uhdAntenna;
            cfg.clockSource = ui.uhdClock;
            ok = ui.ctrl.startUhd(cfg, true, double(ui.tuneOffsetHz));
            break;
        }
        case 3: {
            AirspyHfConfig cfg;
            if (ui.airspyDevIdx >= 0 && ui.airspyDevIdx < int(ui.airspySerials.size())) {
                cfg.serial = ui.airspySerials[size_t(ui.airspyDevIdx)];
            }
            cfg.centerHz = hwHz;
            cfg.sampleRate = kAirspyRates[ui.airspyRateIdx];
            cfg.hfAgc = ui.airspyAgc;
            cfg.hfLna = ui.airspyLna;
            cfg.attDb = ui.airspyAtt;
            ok = ui.ctrl.startAirspyHf(cfg, true, double(ui.tuneOffsetHz));
            break;
        }
        case 4: {
            HackRfConfig cfg;
            if (ui.hackrfDevIdx >= 0 && ui.hackrfDevIdx < int(ui.hackrfDevices.size())) {
                cfg.serial = ui.hackrfDevices[size_t(ui.hackrfDevIdx)];
            }
            cfg.centerHz = hwHz;
            cfg.sampleRate = kHackrfRates[ui.hackrfRateIdx];
            cfg.lnaGainDb = ui.hackrfLna;
            cfg.vgaGainDb = ui.hackrfVga;
            cfg.ampEnable = ui.hackrfAmp;
            ok = ui.ctrl.startHackRf(cfg, true, double(ui.tuneOffsetHz));
            break;
        }
        case 5: {
            NetIqConfig cfg;
            cfg.protocol = static_cast<NetProtocol>(ui.netProtoIdx);
            cfg.host = ui.netHost;
            cfg.port = ui.netPort;
            cfg.path = ui.netPath;
            cfg.useTls = ui.netTls;
            cfg.autoReconnect = ui.netReconnect;
            cfg.centerHz = hwHz;
            cfg.rtlTcpSampleRate = kRtlRates[ui.netRtlRateIdx];
            cfg.rtlTcpGainTenths = int(ui.gainDb * 10.0f);
            ok = ui.ctrl.startNetwork(cfg, true, double(ui.tuneOffsetHz));
            break;
        }
    }
    if (ok) {
        ui.activeSourceIdx = ui.sourceIdx;
        if (ui.sourceIdx == 0 && !normalizedFilePath.empty()) {
            ui.activeFilePath = normalizedFilePath;
            ui.fileOffsetOwnerPath = normalizedFilePath;
        } else {
            ui.activeFilePath.clear();
        }
        ui.ctrl.setDisplayCenterHz(rfHz);
        ui.ctrl.setFftRange(ui.minDb, ui.maxDb);
        ui.ctrl.setAudioVolume(ui.volume);
        ui.ctrl.setAudioMuted(ui.muted);
    } else {
        ui.activeSourceIdx = -1;
        ui.activeFilePath.clear();
        ui.uiToast = "Start failed: " + ui.ctrl.snapshot().sourceStatus;
    }
}

std::filesystem::path configFilePath() {
    namespace fs = std::filesystem;
#ifdef _WIN32
    const wchar_t* base = _wgetenv(L"APPDATA");
    if (!base || !*base) base = _wgetenv(L"USERPROFILE");
    fs::path dir = fs::path(base && *base ? base : L".") / "kcbs2-drm-player";
#else
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    fs::path dir = (xdg && xdg[0])
        ? (fs::path(xdg) / "kcbs2-drm-player")
        : (fs::path(home && home[0] ? home : ".") / ".config" / "kcbs2-drm-player");
#endif
    return dir / "config.ini";
}

void loadConfig(AppUiState& ui) {
    std::ifstream in(configFilePath());
    if (!in.is_open()) return;
    float legacyTuneOffset = 0.0f;
    bool hasLegacyTuneOffset = false;
    std::array<bool, 6> hasPerSourceOffset{};
    std::string loadedOwnerPath;
    bool hasOwnerPath = false;
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        if (k == "sourceIdx") ui.sourceIdx = std::clamp(std::atoi(v.c_str()), 0, 5);
        else if (k == "filePath") std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", v.c_str());
        else if (k == "fileOffsetOwnerPath") {
            loadedOwnerPath = v;
            hasOwnerPath = true;
        }
        else if (k == "fileRawRateIdx") ui.fileRawRateIdx = std::clamp(std::atoi(v.c_str()), 0, 4);
        else if (k == "fileLoop") ui.fileLoop = (v == "1");
        else if (k == "fileSpeedIdx") ui.fileSpeedIdx = std::clamp(std::atoi(v.c_str()), 0, 3);
        else if (k == "centerKHz") ui.centerKHz = std::atof(v.c_str());
        else if (k == "loOffsetKHz") ui.loOffsetKHz = std::atof(v.c_str());
        else if (k == "tuneOffsetHz") {
            legacyTuneOffset = float(std::atof(v.c_str()));
            hasLegacyTuneOffset = true;
        } else if (k.rfind("tuneOffsetHz_", 0) == 0 && k.size() == 14 && k[13] >= '0' && k[13] <= '5') {
            const size_t idx = size_t(k[13] - '0');
            ui.tuneOffsetBySource[idx] = float(std::atof(v.c_str()));
            hasPerSourceOffset[idx] = true;
        }
        else if (k == "gainDb") ui.gainDb = float(std::atof(v.c_str()));
        else if (k == "filterBwIdx") ui.filterBwIdx = std::clamp(std::atoi(v.c_str()), 0, 3);
        else if (k == "fftZoomIdx") ui.fftZoomIdx = std::clamp(std::atoi(v.c_str()), 0, 2);
        else if (k == "rtlDevIdx") ui.rtlDevIdx = std::max(0, std::atoi(v.c_str()));
        else if (k == "rtlRateIdx") ui.rtlRateIdx = std::clamp(std::atoi(v.c_str()), 0, 2);
        else if (k == "rtlAgc") ui.rtlAgc = (v == "1");
        else if (k == "rtlDirectMode") ui.rtlDirectMode = std::clamp(std::atoi(v.c_str()), 0, 2);
        else if (k == "uhdArgs") std::snprintf(ui.uhdArgs, sizeof(ui.uhdArgs), "%s", v.c_str());
        else if (k == "uhdRateIdx") ui.uhdRateIdx = std::clamp(std::atoi(v.c_str()), 0, 2);
        else if (k == "uhdAntenna") std::snprintf(ui.uhdAntenna, sizeof(ui.uhdAntenna), "%s", v.c_str());
        else if (k == "uhdClock") std::snprintf(ui.uhdClock, sizeof(ui.uhdClock), "%s", v.c_str());
        else if (k == "airspyRateIdx") ui.airspyRateIdx = std::clamp(std::atoi(v.c_str()), 0, 1);
        else if (k == "airspyAgc") ui.airspyAgc = (v == "1");
        else if (k == "airspyLna") ui.airspyLna = (v == "1");
        else if (k == "airspyAtt") ui.airspyAtt = std::clamp(std::atoi(v.c_str()), 0, 48);
        else if (k == "hackrfRateIdx") ui.hackrfRateIdx = std::clamp(std::atoi(v.c_str()), 0, 1);
        else if (k == "hackrfLna") ui.hackrfLna = std::clamp(std::atoi(v.c_str()), 0, 40);
        else if (k == "hackrfVga") ui.hackrfVga = std::clamp(std::atoi(v.c_str()), 0, 62);
        else if (k == "hackrfAmp") ui.hackrfAmp = (v == "1");
        else if (k == "netProtoIdx") ui.netProtoIdx = std::clamp(std::atoi(v.c_str()), 0, 2);
        else if (k == "netHost") std::snprintf(ui.netHost, sizeof(ui.netHost), "%s", v.c_str());
        else if (k == "netPort") ui.netPort = std::atoi(v.c_str());
        else if (k == "netPath") std::snprintf(ui.netPath, sizeof(ui.netPath), "%s", v.c_str());
        else if (k == "netReconnect") ui.netReconnect = (v == "1");
        else if (k == "netTls") ui.netTls = (v == "1");
        else if (k == "netRtlRateIdx") ui.netRtlRateIdx = std::clamp(std::atoi(v.c_str()), 0, 2);
        else if (k == "minDb") ui.minDb = float(std::atof(v.c_str()));
        else if (k == "maxDb") ui.maxDb = float(std::atof(v.c_str()));
        else if (k == "volume") ui.volume = std::clamp(float(std::atof(v.c_str())), 0.0f, 1.5f);
        else if (k == "muted") ui.muted = (v == "1");
        else if (k == "audioDeviceName") ui.savedAudioDevName = v;
    }
    if (hasLegacyTuneOffset && !hasPerSourceOffset[size_t(ui.sourceIdx)]) {
        ui.tuneOffsetBySource[size_t(ui.sourceIdx)] = legacyTuneOffset;
    }
    const std::string normLoadedFile = normalizeUiPath(ui.filePath);
    if (hasOwnerPath) {
        const std::string normOwner = normalizeUiPath(loadedOwnerPath);
        if (!normOwner.empty() && !normLoadedFile.empty() && normOwner != normLoadedFile) {
            ui.tuneOffsetBySource[0] = 0.0f;
            ui.fileOffsetOwnerPath = normLoadedFile;
        } else {
            ui.fileOffsetOwnerPath = normOwner.empty() ? normLoadedFile : normOwner;
        }
    } else {
        ui.fileOffsetOwnerPath = normLoadedFile;
    }
    ui.tuneOffsetHz = ui.tuneOffsetBySource[size_t(ui.sourceIdx)];
}

void saveConfig(const AppUiState& ui) {
    namespace fs = std::filesystem;
    const fs::path p(configFilePath());
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::trunc);
    if (!out.is_open()) return;
    const std::string normCurFile = normalizeUiPath(ui.filePath);
    std::array<float, 6> offsetsToSave = ui.tuneOffsetBySource;
    std::string ownerToSave = ui.fileOffsetOwnerPath;
    if (!ownerToSave.empty() && !normCurFile.empty() && normCurFile != ownerToSave) {
        offsetsToSave[0] = 0.0f;
        ownerToSave = normCurFile;
    }
    out << "sourceIdx=" << ui.sourceIdx << "\n"
        << "filePath=" << ui.filePath << "\n"
        << "fileOffsetOwnerPath=" << ownerToSave << "\n"
        << "fileRawRateIdx=" << ui.fileRawRateIdx << "\n"
        << "fileLoop=" << (ui.fileLoop ? 1 : 0) << "\n"
        << "fileSpeedIdx=" << ui.fileSpeedIdx << "\n"
        << "centerKHz=" << ui.centerKHz << "\n"
        << "loOffsetKHz=" << ui.loOffsetKHz << "\n"
        << "tuneOffsetHz=" << offsetsToSave[size_t(ui.sourceIdx)] << "\n";
    for (size_t i = 0; i < offsetsToSave.size(); ++i) {
        out << "tuneOffsetHz_" << i << "=" << offsetsToSave[i] << "\n";
    }
    out << "gainDb=" << ui.gainDb << "\n"
        << "filterBwIdx=" << ui.filterBwIdx << "\n"
        << "fftZoomIdx=" << ui.fftZoomIdx << "\n"
        << "rtlDevIdx=" << ui.rtlDevIdx << "\n"
        << "rtlRateIdx=" << ui.rtlRateIdx << "\n"
        << "rtlAgc=" << (ui.rtlAgc ? 1 : 0) << "\n"
        << "rtlDirectMode=" << ui.rtlDirectMode << "\n"
        << "uhdArgs=" << ui.uhdArgs << "\n"
        << "uhdRateIdx=" << ui.uhdRateIdx << "\n"
        << "uhdAntenna=" << ui.uhdAntenna << "\n"
        << "uhdClock=" << ui.uhdClock << "\n"
        << "airspyRateIdx=" << ui.airspyRateIdx << "\n"
        << "airspyAgc=" << (ui.airspyAgc ? 1 : 0) << "\n"
        << "airspyLna=" << (ui.airspyLna ? 1 : 0) << "\n"
        << "airspyAtt=" << ui.airspyAtt << "\n"
        << "hackrfRateIdx=" << ui.hackrfRateIdx << "\n"
        << "hackrfLna=" << ui.hackrfLna << "\n"
        << "hackrfVga=" << ui.hackrfVga << "\n"
        << "hackrfAmp=" << (ui.hackrfAmp ? 1 : 0) << "\n"
        << "netProtoIdx=" << ui.netProtoIdx << "\n"
        << "netHost=" << ui.netHost << "\n"
        << "netPort=" << ui.netPort << "\n"
        << "netPath=" << ui.netPath << "\n"
        << "netReconnect=" << (ui.netReconnect ? 1 : 0) << "\n"
        << "netTls=" << (ui.netTls ? 1 : 0) << "\n"
        << "netRtlRateIdx=" << ui.netRtlRateIdx << "\n"
        << "minDb=" << ui.minDb << "\n"
        << "maxDb=" << ui.maxDb << "\n"
        << "volume=" << ui.volume << "\n"
        << "muted=" << (ui.muted ? 1 : 0) << "\n";
    if (ui.audioDevIdx >= 0 && ui.audioDevIdx < int(ui.audioDevices.size())) {
        out << "audioDeviceName=" << ui.audioDevices[size_t(ui.audioDevIdx)].name << "\n";
    }
}

void refreshAudioDevices(AppUiState& ui) {
    ui.audioDevices = AudioOut::listOutputDevices();
    ui.audioDevIdx = 0;
    if (!ui.savedAudioDevName.empty()) {
        for (int i = 0; i < int(ui.audioDevices.size()); ++i) {
            if (ui.audioDevices[size_t(i)].name == ui.savedAudioDevName) {
                ui.audioDevIdx = i;
                break;
            }
        }
    }
    if (!ui.audioDevices.empty()) {
        ui.ctrl.setAudioOutputDevice(ui.audioDevices[size_t(ui.audioDevIdx)].index);
    }
}

std::string makeTimestampedWavPath(double centerKHz) {
    namespace fs = std::filesystem;
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char stem[128];
    std::snprintf(stem, sizeof(stem), "kcbs2_%dk_%04d%02d%02d_%02d%02d%02d",
                  int(std::llround(centerKHz)),
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    std::error_code ec;
    std::string candidate = std::string(stem) + ".wav";
    if (!fs::exists(candidate, ec)) return candidate;
    for (int idx = 2; idx < 10000; ++idx) {
        candidate = std::string(stem) + "_" + std::to_string(idx) + ".wav";
        if (!fs::exists(candidate, ec)) return candidate;
    }
    return std::string(stem) + ".wav";
}

bool isRtlBlogV4Label(const std::string& label) {
    return label.find("V4") != std::string::npos || label.find("v4") != std::string::npos;
}

void refreshDevices(AppUiState& ui, int targetSource) {
    if (targetSource == -1 || targetSource == 1) {
        ui.rtlDevices = RtlSdrSource::listDevices();
        if (ui.rtlDevIdx >= int(ui.rtlDevices.size())) ui.rtlDevIdx = 0;
        if (ui.rtlDevIdx >= 0 && ui.rtlDevIdx < int(ui.rtlDevices.size()) &&
            isRtlBlogV4Label(ui.rtlDevices[size_t(ui.rtlDevIdx)])) {
            ui.rtlDirectMode = 0;
        }
    }
    if (targetSource == 2) {
        ui.uhdDevices = UhdSource::listDevices();
        if (ui.uhdDevIdx >= int(ui.uhdDevices.size())) ui.uhdDevIdx = 0;
        if (!ui.uhdDevices.empty() && ui.uhdArgs[0] == '\0') {
            std::snprintf(ui.uhdArgs, sizeof(ui.uhdArgs), "%s", ui.uhdDevices[0].c_str());
        }
    }
    if (targetSource == -1 || targetSource == 3) {
        ui.airspySerials = AirspyHfSource::listDevices();
        ui.airspyDevices.clear();
        for (size_t i = 0; i < ui.airspySerials.size(); ++i) {
            char buf[48];
            std::snprintf(buf, sizeof(buf), "#%zu: 0x%016llx", i, static_cast<unsigned long long>(ui.airspySerials[i]));
            ui.airspyDevices.emplace_back(buf);
        }
        if (ui.airspyDevIdx >= int(ui.airspyDevices.size())) ui.airspyDevIdx = 0;
    }
    if (targetSource == -1 || targetSource == 4) {
        ui.hackrfDevices = HackRfSource::listDevices();
        if (ui.hackrfDevIdx >= int(ui.hackrfDevices.size())) ui.hackrfDevIdx = 0;
    }
}

bool drawDeviceCombo(const char* label, float widthPx, const std::vector<std::string>& items, int& selectedIdx, const char* emptyText) {
    bool changed = false;
    const char* preview = (selectedIdx >= 0 && selectedIdx < int(items.size())) ? items[size_t(selectedIdx)].c_str() : emptyText;
    ImGui::SetNextItemWidth(widthPx);
    if (ImGui::BeginCombo(label, preview)) {
        for (int i = 0; i < int(items.size()); ++i) {
            const bool isSel = (i == selectedIdx);
            if (ImGui::Selectable(items[size_t(i)].c_str(), isSel)) {
                selectedIdx = i;
                changed = true;
            }
            if (isSel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

#ifndef _WIN32
bool hasExecutableInPath(const char* cmd) {
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv || !cmd) return false;
    std::stringstream ss(pathEnv);
    std::string dir;
    while (std::getline(ss, dir, ':')) {
        if (dir.empty()) continue;
        const std::string full = dir + "/" + cmd;
        if (::access(full.c_str(), X_OK) == 0) return true;
    }
    return false;
}

std::string shellSingleQuote(const std::string& s) {
    std::string out = "'";
    for (char ch : s) {
        if (ch == '\'') out += "'\\''";
        else out.push_back(ch);
    }
    out.push_back('\'');
    return out;
}
#endif

bool isIqExtension(const std::filesystem::path& p) {
    std::string ext = p.extension().u8string();
    for (char& ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return ext == ".cf32" || ext == ".flac" || ext == ".wav" ||
           ext == ".cs16" || ext == ".s16" || ext == ".cu8" ||
           ext == ".cs8" || ext == ".s8" || ext == ".u8" || ext == ".iq" || ext == ".raw";
}

void reloadBrowserDir(AppUiState& ui, const std::string& dirPath) {
    namespace fs = std::filesystem;
    ui.browserEntries.clear();
    ui.browserSelectedIdx = -1;
    ui.browserError.clear();

    std::error_code ec;
    fs::path target = dirPath.empty() ? fs::current_path(ec) : fs::u8path(dirPath);
    if (!fs::is_directory(target, ec)) {
        const char* home = std::getenv("HOME");
        target = home ? fs::path(home) : fs::current_path(ec);
    }
    ui.browserDir = fs::weakly_canonical(target, ec).u8string();
    if (ui.browserDir.empty()) ui.browserDir = target.u8string();

    for (fs::directory_iterator it(target, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const auto& entry = *it;
        const std::string fn = entry.path().filename().u8string();
        if (!fn.empty() && fn[0] == '.') continue;
        std::error_code dec;
        const bool isDir = entry.is_directory(dec);
        if (!isDir && ui.browserIqFilter && !isIqExtension(entry.path())) continue;
        ui.browserEntries.push_back(entry);
    }
    if (ec) {
        ui.browserError = ec.message();
    }

    std::sort(ui.browserEntries.begin(), ui.browserEntries.end(), [](const fs::directory_entry& a, const fs::directory_entry& b) {
        std::error_code e1, e2;
        const bool da = a.is_directory(e1);
        const bool db = b.is_directory(e2);
        if (da != db) return da > db;
        return a.path().filename().u8string() < b.path().filename().u8string();
    });
}

std::string normalizeUiPath(const std::string& raw) {
    size_t b = 0;
    size_t e = raw.size();
    while (b < e && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
    std::string s = raw.substr(b, e - b);
    if (s.rfind("file://", 0) == 0) s = s.substr(7);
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

std::string resolveInitialDir(const char* filePath) {
    namespace fs = std::filesystem;
    const std::string clean = filePath ? normalizeUiPath(filePath) : "";
    if (!clean.empty()) {
        std::error_code ec;
        const auto fp = fs::u8path(clean);
        if (fs::is_directory(fp, ec)) return fp.u8string();
        if (fp.has_parent_path() && fs::is_directory(fp.parent_path(), ec)) return fp.parent_path().u8string();
    }
    const char* home = std::getenv("HOME");
#ifdef _WIN32
    if (!home || home[0] == '\0') home = std::getenv("USERPROFILE");
#endif
    return (home && home[0] != '\0') ? std::string(home) : ".";
}

void openBuiltinBrowser(AppUiState& ui) {
    reloadBrowserDir(ui, resolveInitialDir(ui.filePath));
    ui.showFileBrowserModal = true;
}

void launchNativeFilePicker(AppUiState& ui) {
    if (ui.pickerBusy.load(std::memory_order_relaxed)) return;
    if (ui.pickerThread.joinable()) ui.pickerThread.join();

    const std::string initDir = resolveInitialDir(ui.filePath);

    ui.pickerBusy.store(true, std::memory_order_relaxed);
    ui.pickerThread = std::thread([&ui, initDir]() {
        std::string selected;
#ifdef _WIN32
        wchar_t fileBuf[4096]{};
        const auto wideDir = std::filesystem::u8path(initDir);
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFilter = L"IQ Files (*.cf32;*.flac;*.wav;*.cs16;*.cs8;*.cu8)\0*.cf32;*.flac;*.wav;*.cs16;*.cs8;*.cu8;*.iq;*.raw\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = sizeof(fileBuf) / sizeof(fileBuf[0]);
        ofn.lpstrInitialDir = wideDir.c_str();
        ofn.lpstrTitle = L"Select IQ File";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            selected = std::filesystem::path(fileBuf).u8string();
        }
#elif defined(__APPLE__)
        std::string cmd = "osascript -e 'POSIX path of (choose file with prompt \"Select IQ File\")' 2>/dev/null";
        FILE* pipe = ::popen(cmd.c_str(), "r");
        if (pipe) {
            char buf[1024];
            while (std::fgets(buf, sizeof(buf), pipe) != nullptr) selected += buf;
            const int status = ::pclose(pipe);
            while (!selected.empty() && (selected.back() == '\n' || selected.back() == '\r')) selected.pop_back();
            if (status != 0) selected.clear();
        }
#else
        std::string cmd;
        if (hasExecutableInPath("zenity")) {
            const std::string dirArg = initDir + "/";
            cmd = "zenity --file-selection --title=\"Select IQ File\" --filename=" +
                  shellSingleQuote(dirArg) +
                  " --file-filter=\"IQ Files | *.cf32 *.flac *.wav *.cs16 *.cs8 *.cu8 *.iq *.raw\"" +
                  " --file-filter=\"All Files | *\" 2>/dev/null";
        } else if (hasExecutableInPath("kdialog")) {
            cmd = "kdialog --getopenfilename " + shellSingleQuote(initDir) +
                  " \"*.cf32 *.flac *.wav *.cs16 *.cs8 *.cu8 *.iq *.raw|IQ Files\" 2>/dev/null";
        } else if (hasExecutableInPath("yad")) {
            cmd = "yad --file --title=\"Select IQ File\" --filename=" +
                  shellSingleQuote(initDir + "/") + " 2>/dev/null";
        }

        if (cmd.empty()) {
            std::lock_guard<std::mutex> lk(ui.pickerMtx);
            ui.pendingOpenFallbackBrowser = true;
            ui.pickerBusy.store(false, std::memory_order_relaxed);
            return;
        }

        FILE* pipe = ::popen(cmd.c_str(), "r");
        if (pipe) {
            char buf[1024];
            while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
                selected += buf;
            }
            const int status = ::pclose(pipe);
            while (!selected.empty() && (selected.back() == '\n' || selected.back() == '\r')) {
                selected.pop_back();
            }
            if (status != 0) selected.clear();
        }
#endif

        {
            std::lock_guard<std::mutex> lk(ui.pickerMtx);
            if (!selected.empty()) {
                ui.pendingSelectedPath = std::move(selected);
            }
        }
        ui.pickerBusy.store(false, std::memory_order_relaxed);
    });
}

} // namespace

int runGuiApp(const std::string& initialIqFile) {
    if (!glfwInit()) {
        std::fprintf(stderr, "Failed to initialize GLFW\n");
        return 1;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#endif

    const std::string windowTitle = std::string("KCBS2 DRM Player ") + KCBS2_VERSION_DISPLAY;
    int workX = 0, workY = 0, workW = 1440, workH = 920;
    if (auto* monitor = glfwGetPrimaryMonitor())
        glfwGetMonitorWorkarea(monitor, &workX, &workY, &workW, &workH);
    GLFWwindow* window = glfwCreateWindow(std::clamp(workW - 32, 640, 1440),
                                          std::clamp(workH - 64, 480, 920), windowTitle.c_str(), nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        std::fprintf(stderr, "Failed to create GLFW window\n");
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    setupStyle();

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    float uiScale = 1.0f;
#ifdef _WIN32
    float dpiX = 1, dpiY = 1;
    glfwGetWindowContentScale(window, &dpiX, &dpiY);
    uiScale = std::clamp(dpiY, 1.0f, 2.0f);
    ImGui::GetStyle().ScaleAllSizes(uiScale);
#endif
    ImFontConfig baseFont;
    baseFont.SizePixels = 13.0f * uiScale;
    io.Fonts->AddFontDefault(&baseFont);
    const char* cjkCandidates[] = {
#ifdef _WIN32
        "C:/Windows/Fonts/malgun.ttf",
        "C:/Windows/Fonts/gulim.ttc",
        "C:/Windows/Fonts/msyh.ttc",
#elif defined(__APPLE__)
        "/System/Library/Fonts/AppleSDGothicNeo.ttc",
        "/Library/Fonts/AppleGothic.ttf",
#else
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
#endif
    };
    AppUiState ui;
    glfwSetWindowUserPointer(window, &ui);
    glfwSetDropCallback(window, [](GLFWwindow* win, int count, const char** paths) {
        auto* st = static_cast<AppUiState*>(glfwGetWindowUserPointer(win));
        if (!st || count <= 0 || !paths || !paths[0]) return;
        std::lock_guard<std::mutex> lk(st->pickerMtx);
        st->pendingSelectedPath = paths[0];
    });
    static ImVector<ImWchar> koreanRanges;
    if (koreanRanges.empty()) {
        static const ImWchar extraRanges[] = {
            0x00A0, 0x00FF, // Latin-1 Supplement (deg, +/-, middle dot, x, /)
            0x2000, 0x206F, // General Punctuation (en/em dash, ellipsis, quotes, permille)
            0x2100, 0x214F, // Letterlike Symbols (degC, degF, No.)
            0x2190, 0x21FF, // Arrows
            0x2200, 0x22FF, // Mathematical Operators
            0x2460, 0x24FF, // Enclosed Alphanumerics
            0x3000, 0x303F, // CJK Symbols & Punctuation (wave dash U+301C, etc.)
            0x3300, 0x33FF, // CJK Compatibility Units (m2, km, MHz, etc.)
            0xFF00, 0xFFEF, // Halfwidth & Fullwidth Forms (U+FF5E fullwidth tilde, %, fullwidth digits)
            0
        };
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(io.Fonts->GetGlyphRangesKorean());
        builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        builder.AddRanges(extraRanges);
        builder.BuildRanges(&koreanRanges);
    }
    for (const char* path : cjkCandidates) {
        std::ifstream f(path, std::ios::binary);
        if (f.good()) {
            ImFontConfig fcfg;
            fcfg.MergeMode = true;
            fcfg.PixelSnapH = true;
            ui.cjkFont = io.Fonts->AddFontFromFileTTF(path, 17.0f * uiScale, &fcfg, koreanRanges.Data);
#ifndef _WIN32
            break;
#endif
        }
    }

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");

    glGenTextures(1, &ui.wfTex);
    glBindTexture(GL_TEXTURE_2D, ui.wfTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    std::vector<uint32_t> blankWf(size_t(FftWaterfall::kFftSize) * size_t(FftWaterfall::kWfRows), 0xFF0C0503U);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FftWaterfall::kFftSize, FftWaterfall::kWfRows, 0, GL_RGBA, GL_UNSIGNED_BYTE, blankWf.data());

    loadConfig(ui);
    ui.backends = probeAllBackends();
    refreshDevices(ui, -1);
    refreshAudioDevices(ui);
    ui.ctrl.setFftRange(ui.minDb, ui.maxDb);
    ui.ctrl.setTuneOffsetHz(double(ui.tuneOffsetHz));
    ui.ctrl.setLoOffsetHz(ui.loOffsetKHz * 1000.0, false);
    if (!initialIqFile.empty()) {
        if (initialIqFile != ui.filePath) {
            ui.tuneOffsetBySource[0] = 0.0f;
        }
        std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", initialIqFile.c_str());
        ui.sourceIdx = 0;
        ui.tuneOffsetHz = ui.tuneOffsetBySource[0];
        startSelectedSource(ui);
    }

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        {
            std::string chosen;
            bool openFallback = false;
            {
                std::lock_guard<std::mutex> lk(ui.pickerMtx);
                if (!ui.pendingSelectedPath.empty()) {
                    chosen = std::move(ui.pendingSelectedPath);
                    ui.pendingSelectedPath.clear();
                }
                if (ui.pendingOpenFallbackBrowser) {
                    openFallback = true;
                    ui.pendingOpenFallbackBrowser = false;
                }
            }
            if (!chosen.empty()) {
                if (chosen != ui.filePath) {
                    ui.tuneOffsetBySource[0] = 0.0f;
                }
                std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", chosen.c_str());
                ui.sourceIdx = 0;
                ui.tuneOffsetHz = ui.tuneOffsetBySource[0];
                startSelectedSource(ui);
            }
            if (openFallback) {
                openBuiltinBrowser(ui);
            }
        }
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        const UiSnapshot snap = ui.ctrl.snapshot();
        if (!snap.running) {
            ui.activeSourceIdx = -1;
            ui.activeFilePath.clear();
        } else if (ui.activeSourceIdx >= 0 && ui.activeSourceIdx < int(ui.tuneOffsetBySource.size())) {
            if (std::abs(double(ui.tuneOffsetBySource[size_t(ui.activeSourceIdx)]) - snap.tuneOffsetHz) > 0.5) {
                ui.tuneOffsetBySource[size_t(ui.activeSourceIdx)] = float(snap.tuneOffsetHz);
            }
            if (ui.activeSourceIdx == ui.sourceIdx) {
                ui.tuneOffsetHz = ui.tuneOffsetBySource[size_t(ui.sourceIdx)];
            }
        }
        const bool editingActiveSource = (snap.running && ui.activeSourceIdx == ui.sourceIdx);
        if (snap.fft.frameCount != ui.lastWfFrame && snap.fft.waterfallRgba.size() == size_t(FftWaterfall::kFftSize) * size_t(FftWaterfall::kWfRows)) {
            glBindTexture(GL_TEXTURE_2D, ui.wfTex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, FftWaterfall::kFftSize, FftWaterfall::kWfRows,
                            GL_RGBA, GL_UNSIGNED_BYTE, snap.fft.waterfallRgba.data());
            ui.lastWfFrame = snap.fft.frameCount;
        }

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("KCBS2Main", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);

        // Top Bar
        {
            ImGui::BeginChild("TopControls", ImVec2(0, ImGui::GetFrameHeightWithSpacing() * 4 + 32),
                              true, ImGuiWindowFlags_HorizontalScrollbar);

            const char* sourceNames[] = {"IQ File", "RTL-SDR", "USRP B210 (UHD)", "Airspy HF+", "HackRF One", "Network IQ"};
            ImGui::SetNextItemWidth(140);
            if (ImGui::Combo("Source", &ui.sourceIdx, sourceNames, 6)) {
                ui.uiToast.clear();
                ui.tuneOffsetHz = ui.tuneOffsetBySource[size_t(ui.sourceIdx)];
                if (ui.sourceIdx == 1 || ui.sourceIdx == 3 || ui.sourceIdx == 4) {
                    refreshDevices(ui, ui.sourceIdx);
                }
            }
            ImGui::SameLine();

            if (ImGui::Button("3205 kHz")) {
                ui.centerKHz = 3205.0;
                ui.ctrl.setCenterFrequency(3205000.0);
            }
            ImGui::SameLine();
            if (ImGui::Button("6140 kHz")) {
                ui.centerKHz = 6140.0;
                ui.ctrl.setCenterFrequency(6140000.0);
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(100);
            if (ImGui::InputDouble("Center kHz", &ui.centerKHz, 1.0, 50.0, "%.2f", ImGuiInputTextFlags_EnterReturnsTrue)) {
                ui.ctrl.setCenterFrequency(ui.centerKHz * 1000.0);
            }
            ImGui::SameLine();
            const float maxOffset = float(std::max(0.0, snap.sampleRate * 0.48));
            ImGui::SetNextItemWidth(115);
            if (ImGui::SliderFloat("Offset Hz", &ui.tuneOffsetHz, -maxOffset, maxOffset, "%.0f")) {
                ui.tuneOffsetBySource[size_t(ui.sourceIdx)] = ui.tuneOffsetHz;
                if (ui.sourceIdx == 0) {
                    ui.fileOffsetOwnerPath = (editingActiveSource && !ui.activeFilePath.empty())
                        ? ui.activeFilePath
                        : normalizeUiPath(ui.filePath);
                }
                if (editingActiveSource || !snap.running) {
                    ui.ctrl.setTuneOffsetHz(double(ui.tuneOffsetHz));
                }
            }
            ImGui::SameLine();
            if (snap.running) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.22f, 0.22f, 1.0f));
                if (ImGui::Button("STOP", ImVec2(68, 0))) {
                    ui.ctrl.stop();
                    ui.activeSourceIdx = -1;
                    ui.activeFilePath.clear();
                }
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.58f, 0.32f, 1.0f));
                if (ImGui::Button("START", ImVec2(68, 0))) startSelectedSource(ui);
                ImGui::PopStyleColor();
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(76);
            if (ImGui::SliderFloat("Vol", &ui.volume, 0.0f, 1.5f, "%.2f")) ui.ctrl.setAudioVolume(ui.volume);
            ImGui::SameLine();
            if (ImGui::Checkbox("Mute", &ui.muted)) ui.ctrl.setAudioMuted(ui.muted);
            ImGui::SameLine();
            if (snap.recordingWav) {
                if (ImGui::Button("Stop WAV")) {
                    ui.ctrl.stopWavRecording();
                    ui.uiToast = "Saved WAV: " + snap.recordingPath;
                }
            } else {
                if (ImGui::Button("Rec WAV")) {
                    const std::string p = makeTimestampedWavPath(ui.centerKHz);
                    if (ui.ctrl.startWavRecording(p)) {
                        std::string actual = ui.ctrl.recordingPath();
                        if (actual.empty()) actual = p;
                        std::snprintf(ui.wavPath, sizeof(ui.wavPath), "%s", actual.c_str());
                        ui.uiToast = "Recording WAV: " + actual;
                    } else {
                        std::snprintf(ui.wavPath, sizeof(ui.wavPath), "%s", p.c_str());
                        ui.uiToast = "Failed to open WAV: " + p;
                    }
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Credits")) ui.showCreditsModal = true;
            ImGui::SameLine();
            ImGui::TextDisabled("%s", KCBS2_VERSION_DISPLAY);

            // Source-specific row
            if (ui.sourceIdx == 0) {
                ImGui::SetNextItemWidth(275);
                ImGui::InputTextWithHint("##iqpath", "Drop IQ file here or click Browse...", ui.filePath, sizeof(ui.filePath));
                ImGui::SameLine();
                const bool busy = ui.pickerBusy.load(std::memory_order_relaxed);
                if (busy) ImGui::BeginDisabled();
                if (ImGui::Button("Browse...")) {
                    if (ImGui::GetIO().KeyShift) openBuiltinBrowser(ui);
                    else launchNativeFilePicker(ui);
                }
                if (busy) ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("Open file dialog (Shift+Click for built-in browser; or drag & drop file onto window)");
                }
                ImGui::SameLine();
                const char* rNames[] = {"48 kHz", "12 kHz", "192 kHz", "1.024 M", "2.4 M"};
                ImGui::SetNextItemWidth(82);
                ImGui::Combo("Raw SR", &ui.fileRawRateIdx, rNames, 5);
                ImGui::SameLine();
                if (ImGui::Checkbox("Loop", &ui.fileLoop) && editingActiveSource) ui.ctrl.setLoop(ui.fileLoop);
                ImGui::SameLine();
                if (snap.seekable && editingActiveSource) {
                    if (ImGui::Button(snap.paused ? "Resume" : "Pause")) ui.ctrl.setPaused(!snap.paused);
                    ImGui::SameLine();
                    float p = snap.progress;
                    ImGui::SetNextItemWidth(140);
                    if (ImGui::SliderFloat("##seek", &p, 0.0f, 1.0f, "Pos %.1f%%")) ui.ctrl.seek(p);
                    ImGui::SameLine();
                }
                const char* spdNames[] = {"0.5x", "1x", "2x", "4x"};
                ImGui::SetNextItemWidth(64);
                if (ImGui::Combo("Spd", &ui.fileSpeedIdx, spdNames, 4) && editingActiveSource) ui.ctrl.setPlaybackSpeed(kSpeeds[ui.fileSpeedIdx]);
            } else if (ui.sourceIdx == 1) {
                if (drawDeviceCombo("Device##rtl", 220.0f, ui.rtlDevices, ui.rtlDevIdx, "(No RTL-SDR found)")) {
                    if (ui.rtlDevIdx >= 0 && ui.rtlDevIdx < int(ui.rtlDevices.size()) &&
                        isRtlBlogV4Label(ui.rtlDevices[size_t(ui.rtlDevIdx)])) {
                        ui.rtlDirectMode = 0;
                    }
                    if (editingActiveSource) startSelectedSource(ui);
                }
                ImGui::SameLine();
                if (ImGui::Button("Refresh##rtl")) refreshDevices(ui, 1);
                ImGui::SameLine();
                const char* rNames[] = {"1.024 MSPS", "2.048 MSPS", "2.400 MSPS"};
                ImGui::SetNextItemWidth(105);
                if (ImGui::Combo("Rate", &ui.rtlRateIdx, rNames, 3) && editingActiveSource) startSelectedSource(ui);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(95);
                if (ImGui::SliderFloat("Gain dB", &ui.gainDb, 0.0f, 49.6f, "%.1f") && editingActiveSource) ui.ctrl.setGainDb(ui.gainDb);
                ImGui::SameLine();
                if (ImGui::Checkbox("AGC", &ui.rtlAgc) && editingActiveSource) startSelectedSource(ui);
                ImGui::SameLine();
                const char* dsNames[] = {"Off (V4 / Upconv)", "I-Branch", "Q-Branch (V3 HF)"};
                ImGui::SetNextItemWidth(135);
                if (ImGui::Combo("Direct", &ui.rtlDirectMode, dsNames, 3) && editingActiveSource) startSelectedSource(ui);
            } else if (ui.sourceIdx == 2) {
                if (drawDeviceCombo("Device##uhd", 205.0f, ui.uhdDevices, ui.uhdDevIdx, "(Click Refresh or type Args)")) {
                    if (ui.uhdDevIdx >= 0 && ui.uhdDevIdx < int(ui.uhdDevices.size())) {
                        std::snprintf(ui.uhdArgs, sizeof(ui.uhdArgs), "%s", ui.uhdDevices[size_t(ui.uhdDevIdx)].c_str());
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Refresh##uhd")) refreshDevices(ui, 2);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(120);
                ImGui::InputTextWithHint("Args", "type=b200", ui.uhdArgs, sizeof(ui.uhdArgs));
                ImGui::SameLine();
                const char* uRates[] = {"500 kSPS", "1.0 MSPS", "2.0 MSPS"};
                ImGui::SetNextItemWidth(95);
                if (ImGui::Combo("Rate", &ui.uhdRateIdx, uRates, 3) && editingActiveSource) startSelectedSource(ui);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(100);
                if (ImGui::SliderFloat("Gain dB", &ui.gainDb, 0.0f, 76.0f, "%.1f") && editingActiveSource) ui.ctrl.setGainDb(ui.gainDb);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(55);
                ImGui::InputText("Ant", ui.uhdAntenna, sizeof(ui.uhdAntenna));
                ImGui::SameLine();
                ImGui::SetNextItemWidth(70);
                ImGui::InputText("Clk", ui.uhdClock, sizeof(ui.uhdClock));
            } else if (ui.sourceIdx == 3) {
                if (drawDeviceCombo("Device##airspy", 195.0f, ui.airspyDevices, ui.airspyDevIdx, "(No Airspy HF+ found)") && editingActiveSource) {
                    startSelectedSource(ui);
                }
                ImGui::SameLine();
                if (ImGui::Button("Refresh##airspy")) refreshDevices(ui, 3);
                ImGui::SameLine();
                const char* aRates[] = {"192 kSPS", "768 kSPS"};
                ImGui::SetNextItemWidth(95);
                if (ImGui::Combo("Rate", &ui.airspyRateIdx, aRates, 2) && editingActiveSource) startSelectedSource(ui);
                ImGui::SameLine();
                if (ImGui::Checkbox("HF AGC", &ui.airspyAgc) && editingActiveSource) startSelectedSource(ui);
                ImGui::SameLine();
                if (ImGui::Checkbox("HF LNA", &ui.airspyLna) && editingActiveSource) startSelectedSource(ui);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(95);
                if (ImGui::SliderInt("Att dB", &ui.airspyAtt, 0, 48) && editingActiveSource) ui.ctrl.setGainDb(48.0 - ui.airspyAtt);
            } else if (ui.sourceIdx == 4) {
                if (drawDeviceCombo("Device##hackrf", 195.0f, ui.hackrfDevices, ui.hackrfDevIdx, "(No HackRF found)") && editingActiveSource) {
                    startSelectedSource(ui);
                }
                ImGui::SameLine();
                if (ImGui::Button("Refresh##hackrf")) refreshDevices(ui, 4);
                ImGui::SameLine();
                const char* hRates[] = {"2.0 MSPS", "4.0 MSPS"};
                ImGui::SetNextItemWidth(95);
                if (ImGui::Combo("Rate", &ui.hackrfRateIdx, hRates, 2) && editingActiveSource) startSelectedSource(ui);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(85);
                if (ImGui::SliderInt("LNA", &ui.hackrfLna, 0, 40) && editingActiveSource) startSelectedSource(ui);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(85);
                if (ImGui::SliderInt("VGA", &ui.hackrfVga, 0, 62) && editingActiveSource) ui.ctrl.setGainDb(double(ui.hackrfVga));
                ImGui::SameLine();
                if (ImGui::Checkbox("Amp", &ui.hackrfAmp) && editingActiveSource) startSelectedSource(ui);
            } else if (ui.sourceIdx == 5) {
                const char* pNames[] = {"UberSDR WS/WSS", "KiwiSDR WS", "rtl_tcp"};
                ImGui::SetNextItemWidth(135);
                if (ImGui::Combo("Proto", &ui.netProtoIdx, pNames, 3)) {
                    if (ui.netProtoIdx == 0) { ui.netPort = 443; ui.netTls = true; std::snprintf(ui.netPath, sizeof(ui.netPath), "/ws"); }
                    else if (ui.netProtoIdx == 1) { ui.netPort = 8073; ui.netTls = false; std::snprintf(ui.netPath, sizeof(ui.netPath), "/SND"); }
                    else { ui.netPort = 1234; ui.netTls = false; }
                }
                ImGui::SameLine();
                ImGui::SetNextItemWidth(170);
                ImGui::InputText("Host", ui.netHost, sizeof(ui.netHost));
                ImGui::SameLine();
                ImGui::SetNextItemWidth(64);
                ImGui::InputInt("Port", &ui.netPort, 0);
                ImGui::SameLine();
                if (ui.netProtoIdx != 2) {
                    ImGui::SetNextItemWidth(75);
                    ImGui::InputText("Path", ui.netPath, sizeof(ui.netPath));
                    ImGui::SameLine();
                    ImGui::Checkbox("TLS", &ui.netTls);
                } else {
                    const char* nrNames[] = {"1.024 M", "2.048 M", "2.4 M"};
                    ImGui::SetNextItemWidth(85);
                    ImGui::Combo("Rate", &ui.netRtlRateIdx, nrNames, 3);
                }
                ImGui::SameLine();
                ImGui::Checkbox("Retry", &ui.netReconnect);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Reconnect after disconnection (applied on next Start)");
            }

            // Common Filter, External LO Offset, and Audio Output Device at tail of row 2
            if (ImGui::GetContentRegionAvail().x - ImGui::GetItemRectMax().x > 425) ImGui::SameLine();
            static constexpr double kFilterBws[] = {7500.0, 5500.0, 12000.0, 0.0};
            const char* bwNames[] = {"±7.5k", "±5.5k", "±12k", "Auto"};
            ImGui::SetNextItemWidth(76);
            if (ImGui::Combo("LPF", &ui.filterBwIdx, bwNames, 4)) {
                ui.ctrl.setChannelBandwidthHz(kFilterBws[std::clamp(ui.filterBwIdx, 0, 3)]);
            }
            if (ui.sourceIdx != 0) {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(68);
                if (ImGui::InputDouble("LO kHz", &ui.loOffsetKHz, 0.0, 0.0, "%.0f", ImGuiInputTextFlags_EnterReturnsTrue) &&
                    editingActiveSource) {
                    ui.ctrl.setLoOffsetHz(ui.loOffsetKHz * 1000.0);
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("External upconverter LO offset in kHz (e.g. +120000 for SpyVerter)");
                }
            }
            ImGui::SameLine();
            const char* audioPreview = (ui.audioDevIdx >= 0 && ui.audioDevIdx < int(ui.audioDevices.size()))
                                           ? ui.audioDevices[size_t(ui.audioDevIdx)].name.c_str()
                                           : "System Default";
            ImGui::SetNextItemWidth(130);
            if (ImGui::BeginCombo("Out", audioPreview)) {
                for (int i = 0; i < int(ui.audioDevices.size()); ++i) {
                    const bool sel = (i == ui.audioDevIdx);
                    if (ImGui::Selectable(ui.audioDevices[size_t(i)].name.c_str(), sel)) {
                        ui.audioDevIdx = i;
                        ui.savedAudioDevName = ui.audioDevices[size_t(i)].name;
                        ui.ctrl.setAudioOutputDevice(ui.audioDevices[size_t(i)].index);
                    }
                    if (sel) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }

            ImGui::SameLine();
            if (ImGui::SmallButton("Refresh audio")) refreshAudioDevices(ui);

            // Status line
            if (!ui.uiToast.empty() && (snap.running || snap.sourceStatus == "Stopped")) {
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", ui.uiToast.c_str());
            } else {
                ImGui::TextDisabled("Status: %s | Audio: %s | Rate: %.0f Hz | Drops: %llu",
                                    snap.sourceStatus.c_str(),
                                    snap.audioStatus.c_str(),
                                    snap.sampleRate,
                                    static_cast<unsigned long long>(snap.inputChunksDropped));
            }

            ImGui::EndChild();
        }

        // Upper Spectrum + Waterfall Area
        const float availH = ImGui::GetContentRegionAvail().y;
        const float upperH = std::max(240.0f, availH * 0.45f);
        {
            const double span = std::max(1000.0, snap.sampleRate);
            static constexpr double kZoomSpans[] = {0.0, 200000.0, 50000.0};
            double viewSpanHz = span;
            if (ui.fftZoomIdx > 0 && ui.fftZoomIdx < 3) {
                viewSpanHz = std::min(span, kZoomSpans[ui.fftZoomIdx]);
            }
            const double viewCenterOff = (ui.fftZoomIdx == 0)
                ? 0.0
                : std::clamp(snap.tuneOffsetHz, -0.5 * span + 0.5 * viewSpanHz, 0.5 * span - 0.5 * viewSpanHz);
            const double viewMinOff = viewCenterOff - 0.5 * viewSpanHz;
            const double viewMaxOff = viewCenterOff + 0.5 * viewSpanHz;
            const float u0 = float(std::clamp(0.5 + viewMinOff / span, 0.0, 1.0));
            const float u1 = float(std::clamp(0.5 + viewMaxOff / span, 0.0, 1.0));

            ImGui::BeginChild("SpectrumWaterfall", ImVec2(0, upperH), true);
            ImGui::Text("RF Spectrum & Waterfall  (%.3f MHz, View %.1f / %.1f kHz, DRM Passband +/-5 kHz)",
                        (snap.centerHz + snap.tuneOffsetHz) / 1e6,
                        viewSpanHz / 1000.0,
                        span / 1000.0);
            ImGui::SameLine(ImGui::GetWindowWidth() - 440.0f);
            const char* zNames[] = {"Full", "±100k", "±25k"};
            ImGui::SetNextItemWidth(76);
            ImGui::Combo("Zoom", &ui.fftZoomIdx, zNames, 3);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(115);
            if (ImGui::SliderFloat("Min##db", &ui.minDb, -140.0f, -30.0f, "%.0f dB")) ui.ctrl.setFftRange(ui.minDb, ui.maxDb);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(115);
            if (ImGui::SliderFloat("Max##db", &ui.maxDb, -50.0f, 10.0f, "%.0f dB")) ui.ctrl.setFftRange(ui.minDb, ui.maxDb);

            const ImVec2 rem = ImGui::GetContentRegionAvail();
            const float fftH = std::max(95.0f, rem.y * 0.46f);
            const float wfH = std::max(95.0f, rem.y - fftH - 6.0f);
            const float plotW = std::max(200.0f, rem.x);

            // Draw FFT spectrum
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            const ImVec2 p1(p0.x + plotW, p0.y + fftH);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p0, p1, IM_COL32(6, 10, 20, 255));
            dl->AddRect(p0, p1, IM_COL32(55, 65, 85, 255));

            // Round dB horizontal grid + vertical frequency grid
            const float dbSpan = std::max(5.0f, ui.maxDb - ui.minDb);
            const float dbStep = (dbSpan <= 60.0f) ? 10.0f : 20.0f;
            const float firstDb = std::ceil((ui.minDb + 1.0f) / dbStep) * dbStep;
            for (float db = firstDb; db <= ui.maxDb - 1.0f; db += dbStep) {
                const float dbNorm = std::clamp((db - ui.minDb) / dbSpan, 0.0f, 1.0f);
                const float y = p1.y - dbNorm * (fftH - 4.0f) - 2.0f;
                dl->AddLine(ImVec2(p0.x, y), ImVec2(p1.x, y), IM_COL32(28, 36, 54, 255));
            }
            for (int f = 1; f < 6; ++f) {
                const float x = p0.x + (plotW * float(f) / 6.0f);
                dl->AddLine(ImVec2(x, p0.y), ImVec2(x, p1.y), IM_COL32(24, 31, 48, 255));
            }
            // Highlight 10 kHz DRM passband inside current zoomed view
            const float bwPx = std::max(6.0f, float(10000.0 / viewSpanHz) * plotW);
            const float tuneNorm = float((snap.tuneOffsetHz - viewMinOff) / viewSpanHz);
            const float tuneX = p0.x + std::clamp(tuneNorm, 0.0f, 1.0f) * plotW;
            dl->AddRectFilled(ImVec2(std::max(p0.x + 1.0f, tuneX - bwPx * 0.5f), p0.y + 1),
                              ImVec2(std::min(p1.x - 1.0f, tuneX + bwPx * 0.5f), p1.y - 1),
                              IM_COL32(255, 200, 50, 40));
            dl->AddLine(ImVec2(tuneX, p0.y), ImVec2(tuneX, p1.y), IM_COL32(255, 215, 70, 210), 1.5f);

            const auto& bins = snap.fft.spectrumDb;
            if (!bins.empty() && u1 > u0) {
                const int N = int(bins.size());
                const int pixStep = std::max(1, int(plotW));
                std::vector<ImVec2> pts;
                pts.reserve(size_t(pixStep) + 2);
                for (int px = 0; px <= pixStep; ++px) {
                    const float tPx = float(px) / float(pixStep);
                    const float tNext = float(px + 1) / float(pixStep);
                    const float uA = u0 + tPx * (u1 - u0);
                    const float uB = u0 + tNext * (u1 - u0);
                    const float fA = uA * float(N - 1);
                    const float fB = uB * float(N - 1);
                    float dbVal = ui.minDb;
                    if (fB - fA > 1.25f) {
                        const int i0 = std::clamp(int(std::floor(fA)), 0, N - 1);
                        const int i1 = std::clamp(int(std::ceil(fB)), i0, N - 1);
                        double sum = 0.0;
                        for (int bi = i0; bi <= i1; ++bi) sum += bins[size_t(bi)];
                        dbVal = float(sum / double(i1 - i0 + 1));
                    } else {
                        const int i0 = std::clamp(int(std::floor(fA)), 0, N - 1);
                        const int i1 = std::min(N - 1, i0 + 1);
                        const float frac = fA - float(i0);
                        dbVal = bins[size_t(i0)] * (1.0f - frac) + bins[size_t(i1)] * frac;
                    }
                    const float dbNorm = std::clamp((dbVal - ui.minDb) / dbSpan, 0.0f, 1.0f);
                    pts.emplace_back(p0.x + tPx * plotW, p1.y - dbNorm * (fftH - 4.0f) - 2.0f);
                }
                for (size_t pi = 1; pi < pts.size(); ++pi) {
                    dl->AddQuadFilled(
                        ImVec2(pts[pi - 1].x, p1.y - 1.0f),
                        pts[pi - 1],
                        pts[pi],
                        ImVec2(pts[pi].x, p1.y - 1.0f),
                        IM_COL32(35, 130, 225, 42)
                    );
                }
                dl->AddPolyline(pts.data(), int(pts.size()), IM_COL32(95, 220, 255, 255), ImDrawFlags_None, 1.6f);
            }

            // Left-edge dB scale labels & bottom frequency ticks (drawn after curve for readability)
            for (float db = firstDb; db <= ui.maxDb - 1.0f; db += dbStep) {
                const float dbNorm = std::clamp((db - ui.minDb) / dbSpan, 0.0f, 1.0f);
                const float y = p1.y - dbNorm * (fftH - 4.0f) - 2.0f;
                if (y < p0.y + 8.0f || y > p1.y - 14.0f) continue;
                char dbBuf[24];
                std::snprintf(dbBuf, sizeof(dbBuf), "%.0f dB", db);
                const ImVec2 ts = ImGui::CalcTextSize(dbBuf);
                const ImVec2 lp(p0.x + 5.0f, y - ts.y * 0.5f);
                dl->AddRectFilled(ImVec2(lp.x - 2.0f, lp.y - 1.0f), ImVec2(lp.x + ts.x + 3.0f, lp.y + ts.y + 1.0f),
                                  IM_COL32(6, 10, 20, 185), 2.0f);
                dl->AddText(lp, IM_COL32(170, 195, 225, 230), dbBuf);
            }
            for (int f = 1; f < 6; ++f) {
                const float frac = float(f) / 6.0f;
                const float x = p0.x + plotW * frac;
                const double fKHz = (snap.centerHz + viewMinOff + double(frac) * viewSpanHz) / 1000.0;
                char fBuf[24];
                std::snprintf(fBuf, sizeof(fBuf), "%.1f kHz", fKHz);
                const ImVec2 ts = ImGui::CalcTextSize(fBuf);
                const ImVec2 lp(x - ts.x * 0.5f, p1.y - ts.y - 3.0f);
                dl->AddRectFilled(ImVec2(lp.x - 2.0f, lp.y - 1.0f), ImVec2(lp.x + ts.x + 2.0f, lp.y + ts.y + 1.0f),
                                  IM_COL32(6, 10, 20, 175), 2.0f);
                dl->AddText(lp, IM_COL32(150, 170, 195, 210), fBuf);
            }

            // Click anywhere on FFT to tune offset
            ImGui::InvisibleButton("FftClickZone", ImVec2(plotW, fftH));
            if (ImGui::IsItemHovered()) {
                const float mx = std::clamp((ImGui::GetMousePos().x - p0.x) / plotW, 0.0f, 1.0f);
                const double maxClickOff = std::max(0.0, snap.sampleRate * 0.48);
                const double clickOffHz = std::clamp(viewMinOff + double(mx) * viewSpanHz, -maxClickOff, maxClickOff);
                const double hoverHz = snap.centerHz + clickOffHz;
                ImGui::SetTooltip("%.3f kHz (%+.1f kHz)", hoverHz / 1000.0, clickOffHz / 1000.0);
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    if (snap.running && ui.activeSourceIdx >= 0 && ui.activeSourceIdx < int(ui.tuneOffsetBySource.size())) {
                        ui.ctrl.setTuneOffsetHz(clickOffHz);
                        ui.tuneOffsetBySource[size_t(ui.activeSourceIdx)] = float(clickOffHz);
                        if (ui.activeSourceIdx == 0 && !ui.activeFilePath.empty()) {
                            ui.fileOffsetOwnerPath = ui.activeFilePath;
                        }
                        if (ui.activeSourceIdx == ui.sourceIdx) {
                            ui.tuneOffsetHz = float(clickOffHz);
                        }
                    } else {
                        ui.tuneOffsetHz = float(clickOffHz);
                        ui.tuneOffsetBySource[size_t(ui.sourceIdx)] = ui.tuneOffsetHz;
                        if (ui.sourceIdx == 0) {
                            ui.fileOffsetOwnerPath = normalizeUiPath(ui.filePath);
                        }
                    }
                }
            }

            // Waterfall Image directly below (cropped to zoomed UV range)
            const ImVec2 wfP0 = ImGui::GetCursorScreenPos();
            ImGui::Image(reinterpret_cast<ImTextureID>(static_cast<intptr_t>(ui.wfTex)),
                         ImVec2(plotW, wfH), ImVec2(u0, 0.0f), ImVec2(u1, 1.0f));
            dl->AddLine(ImVec2(tuneX, wfP0.y), ImVec2(tuneX, wfP0.y + wfH), IM_COL32(255, 215, 70, 140), 1.0f);

            ImGui::EndChild();
        }

        // Lower Decode Details Deck
        {
            ImGui::BeginChild("DecodeDetails", ImVec2(0, 0), false, ImGuiWindowFlags_HorizontalScrollbar);
            const float totalW = ImGui::GetContentRegionAvail().x;
            const float col1W = std::max(330.0f, totalW * 0.34f);
            const float col2W = std::max(320.0f, totalW * 0.28f);

            // Column 1: Sync + RF Metrics + 4-Role EVS Mode Timeline
            ImGui::BeginChild("ColSyncEvs", ImVec2(col1W, 0), true);
            ImGui::Text("DRM & EVS Decode Telemetry");
            ImGui::Separator();

            const drm::Status& st = snap.drmStatus;
            drawSyncPill("TIME", st.timeSync, IM_COL32(65, 210, 110, 255));
            ImGui::SameLine();
            drawSyncPill("FAC", st.facSync, IM_COL32(65, 210, 110, 255));
            ImGui::SameLine();
            drawSyncPill("SDC", st.sdcSync, IM_COL32(65, 210, 110, 255));
            ImGui::SameLine();
            drawSyncPill("AUDIO", st.audioSync, IM_COL32(80, 185, 250, 255));
            ImGui::SameLine();
            drawSyncPill("EVS", st.evsActive, IM_COL32(250, 195, 65, 255));

            ImGui::Spacing();
            ImGui::Columns(2, "MetricsCols", false);
            ImGui::Text("SNR: %.2f dB", st.snr);
            ImGui::Text("FAC: %d / %d", st.facGood, st.facTotal);
            ImGui::Text("Mode: %c | Spec: %d", st.facGood > 0 ? ('A' + st.mode) : '-', st.spectrum);
            ImGui::Text("PCM RMS: %.4f", snap.outputRms);
            ImGui::NextColumn();
            ImGui::Text("Offset: %+.1f Hz", st.offset);
            ImGui::Text("SDC: %d / %d", st.sdcGood, st.sdcTotal);
            ImGui::Text("MSC QAM: %d | SDC: %d", st.mscQam, st.sdcQam);
            ImGui::Text("Clips: %llu | AGC: %.2f", static_cast<unsigned long long>(snap.clippedSamples), st.agcGain);
            ImGui::Columns(1);

            ImGui::Spacing();
            ImGui::Separator();
            drawEvsTimeline(snap, std::max(240.0f, ImGui::GetContentRegionAvail().x));

            ImGui::EndChild();
            ImGui::SameLine();

            // Column 2: Constellations & CIR
            ImGui::BeginChild("ColConstCir", ImVec2(col2W, 0), true);
            ImGui::Text("Constellations & Channel Response");
            ImGui::Separator();
            const float boxSz = std::clamp((col2W - 38.0f) / 3.0f, 75.0f, 120.0f);
            drawConstellationBox("FAC", st.facConstellation, IM_COL32(100, 220, 255, 230), boxSz);
            ImGui::SameLine();
            drawConstellationBox("SDC", st.sdcConstellation, IM_COL32(120, 240, 150, 230), boxSz);
            ImGui::SameLine();
            drawConstellationBox("MSC", st.mscConstellation, IM_COL32(255, 200, 80, 200), boxSz);

            ImGui::Spacing();
            const float cirH = std::max(80.0f, ImGui::GetContentRegionAvail().y - 26.0f);
            drawCirBox(st, std::max(180.0f, ImGui::GetContentRegionAvail().x), cirH);
            ImGui::EndChild();
            ImGui::SameLine();

            // Column 3: Service & Live Korean Text Log
            ImGui::BeginChild("ColText", ImVec2(std::max(285.0f, ImGui::GetContentRegionAvail().x), 0), true);
            ImGui::PushTextWrapPos(0.0f);
            if (!st.services.empty()) {
                const auto& svc = st.services[0];
                ImGui::Text("Service: 0x%06X  %s  [%s]", svc.id, svc.label.c_str(), svc.codec.c_str());
            } else {
                ImGui::TextDisabled("Service: Waiting for FAC/SDC service label...");
            }
            if (!snap.latestTextHeader.empty()) {
                ImGui::TextColored(ImVec4(0.45f, 0.85f, 1.0f, 1.0f), "%s", snap.latestTextHeader.c_str());
            }
            ImGui::PopTextWrapPos();
            ImGui::Separator();

            // Prominent live subtitle card
            ImGui::BeginChild("LiveSubtitleCard", ImVec2(0, 82), true);
            ImGui::PushTextWrapPos(0.0f);
            if (snap.latestKoreanText.empty()) {
                ImGui::TextDisabled("(Waiting for UTF-16LE Korean text key recovery...)");
            } else {
                ImGui::TextColored(ImVec4(1.0f, 0.94f, 0.65f, 1.0f), "%s", snap.latestKoreanText.c_str());
            }
            ImGui::PopTextWrapPos();
            ImGui::EndChild();

            ImGui::TextDisabled("Decoded Korean Bulletin Log (%zu entries):", snap.textLog.size());
            ImGui::BeginChild("TextHistoryScroll", ImVec2(0, 0), true);
            ImGui::PushTextWrapPos(0.0f);
            for (auto it = snap.textLog.rbegin(); it != snap.textLog.rend(); ++it) {
                ImGui::TextDisabled("[%s]", it->timestamp.c_str());
                ImGui::SameLine();
                ImGui::TextUnformatted(it->body.c_str());
            }
            ImGui::PopTextWrapPos();
            ImGui::EndChild();

            ImGui::EndChild();

            ImGui::EndChild();
        }

        if (ui.showFileBrowserModal) {
            ImGui::OpenPopup("Browse IQ File");
            ui.showFileBrowserModal = false;
        }
        if (ImGui::BeginPopupModal("Browse IQ File", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            namespace fs = std::filesystem;
            ImGui::Text("Directory: %s", ui.browserDir.c_str());
            if (ImGui::Button("Up (..)")) {
                const auto cur = fs::u8path(ui.browserDir);
                if (cur.has_parent_path()) reloadBrowserDir(ui, cur.parent_path().u8string());
            }
            ImGui::SameLine();
            if (ImGui::Checkbox("IQ files only (.cf32/.flac/.wav/.cs16/.cs8/.cu8)", &ui.browserIqFilter)) {
                reloadBrowserDir(ui, ui.browserDir);
            }
            if (!ui.browserError.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", ui.browserError.c_str());
            }
            ImGui::BeginChild("FileListBox", ImVec2(560, 300), true);
            for (int i = 0; i < int(ui.browserEntries.size()); ++i) {
                const auto& entry = ui.browserEntries[size_t(i)];
                std::error_code ec;
                const bool isDir = entry.is_directory(ec);
                const std::string label = (isDir ? "[DIR] " : "      ") + entry.path().filename().u8string();
                const bool sel = (i == ui.browserSelectedIdx);
                if (ImGui::Selectable(label.c_str(), sel, ImGuiSelectableFlags_AllowDoubleClick)) {
                    ui.browserSelectedIdx = i;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        if (isDir) {
                            reloadBrowserDir(ui, entry.path().u8string());
                        } else {
                            const std::string chosenPath = entry.path().u8string();
                            if (chosenPath != ui.filePath) {
                                ui.tuneOffsetBySource[0] = 0.0f;
                            }
                            std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", chosenPath.c_str());
                            ui.sourceIdx = 0;
                            ui.tuneOffsetHz = ui.tuneOffsetBySource[0];
                            startSelectedSource(ui);
                            ImGui::CloseCurrentPopup();
                        }
                    }
                }
            }
            ImGui::EndChild();

            const bool canOpen = (ui.browserSelectedIdx >= 0 && ui.browserSelectedIdx < int(ui.browserEntries.size()));
            if (!canOpen) ImGui::BeginDisabled();
            if (ImGui::Button("Open", ImVec2(90, 0))) {
                const auto& entry = ui.browserEntries[size_t(ui.browserSelectedIdx)];
                std::error_code ec;
                if (entry.is_directory(ec)) {
                    reloadBrowserDir(ui, entry.path().u8string());
                } else {
                    const std::string chosenPath = entry.path().u8string();
                    if (chosenPath != ui.filePath) {
                        ui.tuneOffsetBySource[0] = 0.0f;
                    }
                    std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", chosenPath.c_str());
                    ui.sourceIdx = 0;
                    ui.tuneOffsetHz = ui.tuneOffsetBySource[0];
                    startSelectedSource(ui);
                    ImGui::CloseCurrentPopup();
                }
            }
            if (!canOpen) ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90, 0))) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (ui.showCreditsModal) {
            ImGui::OpenPopup("Credits & Backends");
            ui.showCreditsModal = false;
        }
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(vp->WorkSize.x * .94f, vp->WorkSize.y * .90f));
        if (ImGui::BeginPopupModal("Credits & Backends", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("KCBS2 DRM Player %s", KCBS2_VERSION_DISPLAY);
            ImGui::TextUnformatted("PWxDev  |  GPL-2.0-or-later");
            ImGui::TextUnformatted("https://github.com/PWxDev/kcbs2-drm-player");
            ImGui::Separator();
            for (const auto& b : ui.backends) {
                ImGui::Text("%s %-36s : %s (%s)",
                            b.available ? "[OK]" : "[--]",
                            b.name.c_str(),
                            b.note.c_str(),
                            b.library.c_str());
            }
            ImGui::Separator();
            ImGui::TextWrapped(
                "Inspired by & grateful to: KoryoFront/kcbs2-drm-decode (counter, selective XOR, ks[0..15] reuse, EVS 13.2k), "
                "martynw/kcbsdrm (corpus & Nov UTF-16LE CRC-16 text stream), and skgsara/kcbs-drm (public IQ captures, masks, blind-test benchmarks). "
                "See HISTORY.md and ACKNOWLEDGMENTS.md for full technical attribution."
            );
            if (ImGui::Button("Close", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        ImGui::End();

        ImGui::Render();
        int dw = 0, dh = 0;
        glfwGetFramebufferSize(window, &dw, &dh);
        glViewport(0, 0, dw, dh);
        glClearColor(0.06f, 0.08f, 0.11f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }

    saveConfig(ui);
    if (ui.pickerThread.joinable()) {
        ui.pickerThread.join();
    }
    ui.ctrl.stop();
    glDeleteTextures(1, &ui.wfTex);
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}

} // namespace player
