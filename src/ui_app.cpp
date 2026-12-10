#include "ui_app.h"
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
    int sourceIdx = 0; // 0=File, 1=RTL-SDR, 2=USRP B210, 3=AirspyHF, 4=HackRF, 5=Network
    char filePath[512] = "";
    int fileRawRateIdx = 0; // 0=48k, 1=12k, 2=192k, 3=1024k, 4=2400k
    bool fileLoop = true;
    int fileSpeedIdx = 1; // 0=0.5x, 1=1x, 2=2x, 3=4x

    double centerKHz = 3205.0;
    float tuneOffsetHz = 0.0f;
    float gainDb = 38.0f;

    // Enumerated hardware devices
    std::vector<std::string> rtlDevices;
    std::vector<std::string> uhdDevices;
    std::vector<uint64_t> airspySerials;
    std::vector<std::string> airspyDevices;
    std::vector<std::string> hackrfDevices;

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
    int netRtlRateIdx = 0;

    // Display & Audio
    float minDb = -110.0f;
    float maxDb = -10.0f;
    float volume = 0.85f;
    bool muted = false;
    char wavPath[256] = "kcbs2_decoded.wav";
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
    const ImVec2 sz(64.0f, 22.0f);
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
        const float minDb = -40.0f;
        const float maxDb = 5.0f;

        if (st.cirGuardEndMs > st.cirGuardStartMs) {
            const float gx0 = p.x + std::clamp((st.cirGuardStartMs - minMs) / (maxMs - minMs), 0.0f, 1.0f) * widthPx;
            const float gx1 = p.x + std::clamp((st.cirGuardEndMs - minMs) / (maxMs - minMs), 0.0f, 1.0f) * widthPx;
            dl->AddRectFilled(ImVec2(gx0, p.y + 1), ImVec2(gx1, br.y - 1), IM_COL32(30, 90, 60, 75));
        }

        const size_t n = st.cirDb.size();
        for (size_t i = 1; i < n; ++i) {
            const float x0 = p.x + ((st.cirMs[i - 1] - minMs) / (maxMs - minMs)) * widthPx;
            const float x1 = p.x + ((st.cirMs[i] - minMs) / (maxMs - minMs)) * widthPx;
            const float y0 = br.y - std::clamp((st.cirDb[i - 1] - minDb) / (maxDb - minDb), 0.0f, 1.0f) * (heightPx - 6.0f) - 3.0f;
            const float y1 = br.y - std::clamp((st.cirDb[i] - minDb) / (maxDb - minDb), 0.0f, 1.0f) * (heightPx - 6.0f) - 3.0f;
            dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(90, 220, 175, 255), 1.5f);
        }
    }
    ImGui::Dummy(ImVec2(widthPx, heightPx));
}

void drawEvsTimeline(const UiSnapshot& snap, float widthPx) {
    const uint64_t tot = std::max<uint64_t>(1, snap.evsTotalFrames);
    ImGui::Text(
        "4-Role EVS Modes (60/1.2s): HQ %.1f%% | TCX %.1f%% | ACELP %.1f%% | Inact %.1f%% | Decoded %.1f%%",
        100.0 * double(snap.evsHq) / double(tot),
        100.0 * double(snap.evsTcx) / double(tot),
        100.0 * double(snap.evsAcelp) / double(tot),
        100.0 * double(snap.evsInact) / double(tot),
        100.0 * double(snap.evsDecoded) / double(tot)
    );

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
    ImGui::TextDisabled("Legend: Cyan=HQ | Green=TCX20 | Amber=ACELP | Grey=Inact (Bright=Recovered)");
}

void startSelectedSource(AppUiState& ui) {
    const double hz = ui.centerKHz * 1000.0;
    ui.uiToast.clear();
    bool ok = false;
    switch (ui.sourceIdx) {
        case 0: {
            FileSourceConfig cfg;
            cfg.path = ui.filePath;
            cfg.rawSampleRate = kFileRates[ui.fileRawRateIdx];
            cfg.centerHz = hz;
            cfg.loop = ui.fileLoop;
            cfg.realtimePacing = true;
            cfg.playbackSpeed = kSpeeds[ui.fileSpeedIdx];
            ok = ui.ctrl.startFile(cfg, true);
            break;
        }
        case 1: {
            RtlSdrConfig cfg;
            cfg.deviceIndex = ui.rtlDevIdx;
            cfg.centerHz = hz;
            cfg.sampleRate = kRtlRates[ui.rtlRateIdx];
            cfg.gainDb = ui.gainDb;
            cfg.agc = ui.rtlAgc;
            cfg.directSampling = ui.rtlDirectMode;
            ok = ui.ctrl.startRtlSdr(cfg, true);
            break;
        }
        case 2: {
            UhdConfig cfg;
            cfg.deviceArgs = ui.uhdArgs;
            cfg.centerHz = hz;
            cfg.sampleRate = kUhdRates[ui.uhdRateIdx];
            cfg.gainDb = ui.gainDb;
            cfg.antenna = ui.uhdAntenna;
            cfg.clockSource = ui.uhdClock;
            ok = ui.ctrl.startUhd(cfg, true);
            break;
        }
        case 3: {
            AirspyHfConfig cfg;
            if (ui.airspyDevIdx >= 0 && ui.airspyDevIdx < int(ui.airspySerials.size())) {
                cfg.serial = ui.airspySerials[size_t(ui.airspyDevIdx)];
            }
            cfg.centerHz = hz;
            cfg.sampleRate = kAirspyRates[ui.airspyRateIdx];
            cfg.hfAgc = ui.airspyAgc;
            cfg.hfLna = ui.airspyLna;
            cfg.attDb = ui.airspyAtt;
            ok = ui.ctrl.startAirspyHf(cfg, true);
            break;
        }
        case 4: {
            HackRfConfig cfg;
            if (ui.hackrfDevIdx >= 0 && ui.hackrfDevIdx < int(ui.hackrfDevices.size())) {
                cfg.serial = ui.hackrfDevices[size_t(ui.hackrfDevIdx)];
            }
            cfg.centerHz = hz;
            cfg.sampleRate = kHackrfRates[ui.hackrfRateIdx];
            cfg.lnaGainDb = ui.hackrfLna;
            cfg.vgaGainDb = ui.hackrfVga;
            cfg.ampEnable = ui.hackrfAmp;
            ok = ui.ctrl.startHackRf(cfg, true);
            break;
        }
        case 5: {
            NetIqConfig cfg;
            cfg.protocol = static_cast<NetProtocol>(ui.netProtoIdx);
            cfg.host = ui.netHost;
            cfg.port = ui.netPort;
            cfg.path = ui.netPath;
            cfg.useTls = ui.netTls;
            cfg.centerHz = hz;
            cfg.rtlTcpSampleRate = kRtlRates[ui.netRtlRateIdx];
            cfg.rtlTcpGainTenths = int(ui.gainDb * 10.0f);
            ok = ui.ctrl.startNetwork(cfg, true);
            break;
        }
    }
    if (ok) {
        ui.ctrl.setTuneOffsetHz(double(ui.tuneOffsetHz));
        ui.ctrl.setFftRange(ui.minDb, ui.maxDb);
        ui.ctrl.setAudioVolume(ui.volume);
        ui.ctrl.setAudioMuted(ui.muted);
    } else {
        ui.uiToast = "Start failed: " + ui.ctrl.snapshot().sourceStatus;
    }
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
    std::string ext = p.extension().string();
    for (char& ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return ext == ".cf32" || ext == ".flac" || ext == ".wav" ||
           ext == ".cs16" || ext == ".s16" || ext == ".cu8" ||
           ext == ".u8" || ext == ".iq" || ext == ".raw";
}

void reloadBrowserDir(AppUiState& ui, const std::string& dirPath) {
    namespace fs = std::filesystem;
    ui.browserEntries.clear();
    ui.browserSelectedIdx = -1;
    ui.browserError.clear();

    std::error_code ec;
    fs::path target = dirPath.empty() ? fs::current_path(ec) : fs::path(dirPath);
    if (!fs::is_directory(target, ec)) {
        const char* home = std::getenv("HOME");
        target = home ? fs::path(home) : fs::current_path(ec);
    }
    ui.browserDir = fs::weakly_canonical(target, ec).string();
    if (ui.browserDir.empty()) ui.browserDir = target.string();

    for (fs::directory_iterator it(target, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const auto& entry = *it;
        const std::string fn = entry.path().filename().string();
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
        return a.path().filename().string() < b.path().filename().string();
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
        fs::path fp(clean);
        if (fs::is_directory(fp, ec)) return fp.string();
        if (fp.has_parent_path() && fs::is_directory(fp.parent_path(), ec)) return fp.parent_path().string();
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
        char fileBuf[1024]{};
        OPENFILENAMEA ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFilter = "IQ Files (*.cf32;*.flac;*.wav;*.cs16;*.cu8)\0*.cf32;*.flac;*.wav;*.cs16;*.cu8;*.iq;*.raw\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = sizeof(fileBuf);
        ofn.lpstrInitialDir = initDir.c_str();
        ofn.lpstrTitle = "Select IQ File";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameA(&ofn)) {
            selected = fileBuf;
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
                  " --file-filter=\"IQ Files | *.cf32 *.flac *.wav *.cs16 *.cu8 *.iq *.raw\"" +
                  " --file-filter=\"All Files | *\" 2>/dev/null";
        } else if (hasExecutableInPath("kdialog")) {
            cmd = "kdialog --getopenfilename " + shellSingleQuote(initDir) +
                  " \"*.cf32 *.flac *.wav *.cs16 *.cu8 *.iq *.raw|IQ Files\" 2>/dev/null";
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

    GLFWwindow* window = glfwCreateWindow(1440, 920, "KCBS2 DRM Player (Real-time 4-Role EVS + Text)", nullptr, nullptr);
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
    io.Fonts->AddFontDefault();
    const char* cjkCandidates[] = {
#ifdef _WIN32
        "C:/Windows/Fonts/malgun.ttf",
        "C:/Windows/Fonts/gulim.ttc",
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
    for (const char* path : cjkCandidates) {
        std::ifstream f(path, std::ios::binary);
        if (f.good()) {
            ImFontConfig fcfg;
            fcfg.MergeMode = true;
            fcfg.PixelSnapH = true;
            ui.cjkFont = io.Fonts->AddFontFromFileTTF(path, 17.0f, &fcfg, io.Fonts->GetGlyphRangesKorean());
            break;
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
    std::vector<uint32_t> blankWf(size_t(FftWaterfall::kFftSize) * size_t(FftWaterfall::kWfRows), 0xFF180A08U);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FftWaterfall::kFftSize, FftWaterfall::kWfRows, 0, GL_RGBA, GL_UNSIGNED_BYTE, blankWf.data());

    ui.backends = probeAllBackends();
    refreshDevices(ui, -1);
    if (!initialIqFile.empty()) {
        std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", initialIqFile.c_str());
        ui.sourceIdx = 0;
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
                std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", chosen.c_str());
                ui.sourceIdx = 0;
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
            ImGui::BeginChild("TopControls", ImVec2(0, 96), true);

            const char* sourceNames[] = {"IQ File", "RTL-SDR", "USRP B210 (UHD)", "Airspy HF+", "HackRF One", "Network IQ"};
            ImGui::SetNextItemWidth(155);
            if (ImGui::Combo("Source", &ui.sourceIdx, sourceNames, 6)) {
                ui.uiToast.clear();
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
            ImGui::SetNextItemWidth(110);
            if (ImGui::InputDouble("Center kHz", &ui.centerKHz, 1.0, 50.0, "%.2f", ImGuiInputTextFlags_EnterReturnsTrue)) {
                ui.ctrl.setCenterFrequency(ui.centerKHz * 1000.0);
            }
            ImGui::SameLine();
            const float maxOffset = float(std::max(4000.0, snap.sampleRate * 0.48));
            ImGui::SetNextItemWidth(130);
            if (ImGui::SliderFloat("Offset Hz", &ui.tuneOffsetHz, -maxOffset, maxOffset, "%.0f")) {
                ui.ctrl.setTuneOffsetHz(double(ui.tuneOffsetHz));
            }
            ImGui::SameLine();
            if (snap.running) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.22f, 0.22f, 1.0f));
                if (ImGui::Button("STOP", ImVec2(76, 0))) ui.ctrl.stop();
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.58f, 0.32f, 1.0f));
                if (ImGui::Button("START", ImVec2(76, 0))) startSelectedSource(ui);
                ImGui::PopStyleColor();
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(85);
            if (ImGui::SliderFloat("Vol", &ui.volume, 0.0f, 1.5f, "%.2f")) ui.ctrl.setAudioVolume(ui.volume);
            ImGui::SameLine();
            if (ImGui::Checkbox("Mute", &ui.muted)) ui.ctrl.setAudioMuted(ui.muted);
            ImGui::SameLine();
            if (snap.recordingWav) {
                if (ImGui::Button("Stop WAV")) ui.ctrl.stopWavRecording();
            } else {
                if (ImGui::Button("Rec WAV")) ui.ctrl.startWavRecording(ui.wavPath);
            }
            ImGui::SameLine();
            if (ImGui::Button("Credits")) ui.showCreditsModal = true;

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
                if (ImGui::Checkbox("Loop", &ui.fileLoop)) ui.ctrl.setLoop(ui.fileLoop);
                ImGui::SameLine();
                if (snap.seekable && snap.running) {
                    if (ImGui::Button(snap.paused ? "Resume" : "Pause")) ui.ctrl.setPaused(!snap.paused);
                    ImGui::SameLine();
                    float p = snap.progress;
                    ImGui::SetNextItemWidth(140);
                    if (ImGui::SliderFloat("##seek", &p, 0.0f, 1.0f, "Pos %.1f%%")) ui.ctrl.seek(p);
                    ImGui::SameLine();
                }
                const char* spdNames[] = {"0.5x", "1x", "2x", "4x"};
                ImGui::SetNextItemWidth(64);
                if (ImGui::Combo("Spd", &ui.fileSpeedIdx, spdNames, 4)) ui.ctrl.setPlaybackSpeed(kSpeeds[ui.fileSpeedIdx]);
            } else if (ui.sourceIdx == 1) {
                if (drawDeviceCombo("Device##rtl", 240.0f, ui.rtlDevices, ui.rtlDevIdx, "(No RTL-SDR found)")) {
                    if (ui.rtlDevIdx >= 0 && ui.rtlDevIdx < int(ui.rtlDevices.size()) &&
                        isRtlBlogV4Label(ui.rtlDevices[size_t(ui.rtlDevIdx)])) {
                        ui.rtlDirectMode = 0;
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Refresh##rtl")) refreshDevices(ui, 1);
                ImGui::SameLine();
                const char* rNames[] = {"1.024 MSPS", "2.048 MSPS", "2.400 MSPS"};
                ImGui::SetNextItemWidth(110);
                ImGui::Combo("Rate", &ui.rtlRateIdx, rNames, 3);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(105);
                if (ImGui::SliderFloat("Gain dB", &ui.gainDb, 0.0f, 49.6f, "%.1f")) ui.ctrl.setGainDb(ui.gainDb);
                ImGui::SameLine();
                ImGui::Checkbox("AGC", &ui.rtlAgc);
                ImGui::SameLine();
                const char* dsNames[] = {"Off (V4 / Upconv)", "I-Branch", "Q-Branch (V3 HF)"};
                ImGui::SetNextItemWidth(145);
                ImGui::Combo("Direct", &ui.rtlDirectMode, dsNames, 3);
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
                ImGui::Combo("Rate", &ui.uhdRateIdx, uRates, 3);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(100);
                if (ImGui::SliderFloat("Gain dB", &ui.gainDb, 0.0f, 76.0f, "%.1f")) ui.ctrl.setGainDb(ui.gainDb);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(55);
                ImGui::InputText("Ant", ui.uhdAntenna, sizeof(ui.uhdAntenna));
                ImGui::SameLine();
                ImGui::SetNextItemWidth(70);
                ImGui::InputText("Clk", ui.uhdClock, sizeof(ui.uhdClock));
            } else if (ui.sourceIdx == 3) {
                drawDeviceCombo("Device##airspy", 210.0f, ui.airspyDevices, ui.airspyDevIdx, "(No Airspy HF+ found)");
                ImGui::SameLine();
                if (ImGui::Button("Refresh##airspy")) refreshDevices(ui, 3);
                ImGui::SameLine();
                const char* aRates[] = {"192 kSPS", "768 kSPS"};
                ImGui::SetNextItemWidth(100);
                ImGui::Combo("Rate", &ui.airspyRateIdx, aRates, 2);
                ImGui::SameLine();
                ImGui::Checkbox("HF AGC", &ui.airspyAgc);
                ImGui::SameLine();
                ImGui::Checkbox("HF LNA", &ui.airspyLna);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(105);
                if (ImGui::SliderInt("Att dB", &ui.airspyAtt, 0, 48)) ui.ctrl.setGainDb(48.0 - ui.airspyAtt);
            } else if (ui.sourceIdx == 4) {
                drawDeviceCombo("Device##hackrf", 210.0f, ui.hackrfDevices, ui.hackrfDevIdx, "(No HackRF found)");
                ImGui::SameLine();
                if (ImGui::Button("Refresh##hackrf")) refreshDevices(ui, 4);
                ImGui::SameLine();
                const char* hRates[] = {"2.0 MSPS", "4.0 MSPS"};
                ImGui::SetNextItemWidth(100);
                ImGui::Combo("Rate", &ui.hackrfRateIdx, hRates, 2);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(90);
                ImGui::SliderInt("LNA", &ui.hackrfLna, 0, 40);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(90);
                if (ImGui::SliderInt("VGA", &ui.hackrfVga, 0, 62)) ui.ctrl.setGainDb(double(ui.hackrfVga));
                ImGui::SameLine();
                ImGui::Checkbox("Amp", &ui.hackrfAmp);
            } else if (ui.sourceIdx == 5) {
                const char* pNames[] = {"UberSDR WS/WSS", "KiwiSDR WS", "rtl_tcp"};
                ImGui::SetNextItemWidth(135);
                if (ImGui::Combo("Proto", &ui.netProtoIdx, pNames, 3)) {
                    if (ui.netProtoIdx == 0) { ui.netPort = 443; ui.netTls = true; std::snprintf(ui.netPath, sizeof(ui.netPath), "/ws"); }
                    else if (ui.netProtoIdx == 1) { ui.netPort = 8073; ui.netTls = false; std::snprintf(ui.netPath, sizeof(ui.netPath), "/SND"); }
                    else { ui.netPort = 1234; ui.netTls = false; }
                }
                ImGui::SameLine();
                ImGui::SetNextItemWidth(190);
                ImGui::InputText("Host", ui.netHost, sizeof(ui.netHost));
                ImGui::SameLine();
                ImGui::SetNextItemWidth(72);
                ImGui::InputInt("Port", &ui.netPort, 0);
                ImGui::SameLine();
                if (ui.netProtoIdx != 2) {
                    ImGui::SetNextItemWidth(95);
                    ImGui::InputText("Path", ui.netPath, sizeof(ui.netPath));
                    ImGui::SameLine();
                    ImGui::Checkbox("TLS", &ui.netTls);
                } else {
                    const char* nrNames[] = {"1.024 M", "2.048 M", "2.4 M"};
                    ImGui::SetNextItemWidth(90);
                    ImGui::Combo("Rate", &ui.netRtlRateIdx, nrNames, 3);
                }
            }

            // Status line
            if (!ui.uiToast.empty()) {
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
            ImGui::BeginChild("SpectrumWaterfall", ImVec2(0, upperH), true);
            ImGui::Text("RF Spectrum & Waterfall  (%.3f MHz, Span %.1f kHz, DRM Passband +/-5 kHz)",
                        (snap.centerHz + snap.tuneOffsetHz) / 1e6,
                        snap.sampleRate / 1000.0);
            ImGui::SameLine(ImGui::GetWindowWidth() - 320.0f);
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
            dl->AddRectFilled(p0, p1, IM_COL32(10, 14, 22, 255));
            dl->AddRect(p0, p1, IM_COL32(55, 65, 85, 255));

            const float span = float(std::max(1000.0, snap.sampleRate));
            // Horizontal dB grid
            for (int g = 1; g <= 4; ++g) {
                const float y = p0.y + (fftH * float(g) / 5.0f);
                dl->AddLine(ImVec2(p0.x, y), ImVec2(p1.x, y), IM_COL32(35, 42, 56, 255));
            }
            // Highlight 10 kHz DRM passband
            const float bwPx = std::max(6.0f, (10000.0f / span) * plotW);
            const float tuneNorm = 0.5f + float(snap.tuneOffsetHz) / span;
            const float tuneX = p0.x + std::clamp(tuneNorm, 0.0f, 1.0f) * plotW;
            dl->AddRectFilled(ImVec2(tuneX - bwPx * 0.5f, p0.y + 1), ImVec2(tuneX + bwPx * 0.5f, p1.y - 1),
                              IM_COL32(255, 200, 50, 40));
            dl->AddLine(ImVec2(tuneX, p0.y), ImVec2(tuneX, p1.y), IM_COL32(255, 215, 70, 210), 1.5f);

            const auto& bins = snap.fft.spectrumDb;
            if (!bins.empty()) {
                const int N = int(bins.size());
                const int pixStep = std::max(1, int(plotW));
                std::vector<ImVec2> pts;
                pts.reserve(size_t(pixStep) + 2);
                for (int px = 0; px <= pixStep; ++px) {
                    const float u = float(px) / float(pixStep);
                    const int bi = std::clamp(int(u * float(N - 1)), 0, N - 1);
                    const float dbNorm = std::clamp((bins[size_t(bi)] - ui.minDb) / std::max(5.0f, ui.maxDb - ui.minDb), 0.0f, 1.0f);
                    pts.emplace_back(p0.x + u * plotW, p1.y - dbNorm * (fftH - 4.0f) - 2.0f);
                }
                dl->AddPolyline(pts.data(), int(pts.size()), IM_COL32(75, 210, 255, 255), ImDrawFlags_None, 1.4f);
            }

            // Click anywhere on FFT to tune offset
            ImGui::InvisibleButton("FftClickZone", ImVec2(plotW, fftH));
            if (ImGui::IsItemHovered()) {
                const float mx = (ImGui::GetMousePos().x - p0.x) / plotW;
                const double hoverHz = snap.centerHz + (double(mx) - 0.5) * snap.sampleRate;
                ImGui::SetTooltip("%.3f kHz", hoverHz / 1000.0);
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    ui.tuneOffsetHz = float((double(mx) - 0.5) * snap.sampleRate);
                    ui.ctrl.setTuneOffsetHz(double(ui.tuneOffsetHz));
                }
            }

            // Waterfall Image directly below
            const ImVec2 wfP0 = ImGui::GetCursorScreenPos();
            ImGui::Image(reinterpret_cast<ImTextureID>(static_cast<intptr_t>(ui.wfTex)), ImVec2(plotW, wfH));
            dl->AddLine(ImVec2(tuneX, wfP0.y), ImVec2(tuneX, wfP0.y + wfH), IM_COL32(255, 215, 70, 140), 1.0f);

            ImGui::EndChild();
        }

        // Lower Decode Details Deck
        {
            ImGui::BeginChild("DecodeDetails", ImVec2(0, 0), false);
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
            ImGui::Text("Mode: %c | Spec: %d", st.mode ? ('A' + st.mode) : '-', st.spectrum);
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
            ImGui::BeginChild("ColText", ImVec2(0, 0), true);
            if (!st.services.empty()) {
                const auto& svc = st.services[0];
                ImGui::Text("Service: 0x%06X  %s  [%s]", svc.id, svc.label.c_str(), svc.codec.c_str());
            } else {
                ImGui::TextDisabled("Service: Waiting for FAC/SDC service label...");
            }
            if (!snap.latestTextHeader.empty()) {
                ImGui::TextColored(ImVec4(0.45f, 0.85f, 1.0f, 1.0f), "%s", snap.latestTextHeader.c_str());
            }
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
                fs::path cur(ui.browserDir);
                if (cur.has_parent_path()) reloadBrowserDir(ui, cur.parent_path().string());
            }
            ImGui::SameLine();
            if (ImGui::Checkbox("IQ files only (.cf32/.flac/.wav/.cs16/.cu8)", &ui.browserIqFilter)) {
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
                const std::string label = (isDir ? "[DIR] " : "      ") + entry.path().filename().string();
                const bool sel = (i == ui.browserSelectedIdx);
                if (ImGui::Selectable(label.c_str(), sel, ImGuiSelectableFlags_AllowDoubleClick)) {
                    ui.browserSelectedIdx = i;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        if (isDir) {
                            reloadBrowserDir(ui, entry.path().string());
                        } else {
                            std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", entry.path().string().c_str());
                            ui.sourceIdx = 0;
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
                    reloadBrowserDir(ui, entry.path().string());
                } else {
                    std::snprintf(ui.filePath, sizeof(ui.filePath), "%s", entry.path().string().c_str());
                    ui.sourceIdx = 0;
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
        if (ImGui::BeginPopupModal("Credits & Backends", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("KCBS2 DRM Player — Runtime Backends & Attribution");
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
