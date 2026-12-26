#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace player {

using IqCallback = std::function<void(const std::complex<float>* samples, size_t count, double sampleRate)>;

enum class SourceKind {
    File = 0,
    RtlSdr = 1,
    UsrpB210 = 2,
    AirspyHf = 3,
    HackRf = 4,
    NetworkIq = 5
};

enum class NetProtocol {
    UberSdr = 0,
    KiwiSdr = 1,
    RtlTcp = 2
};

struct BackendInfo {
    std::string name;
    std::string library;
    bool available = false;
    std::string note;
};

struct FileSourceConfig {
    std::string path;
    double rawSampleRate = 48000.0;
    double centerHz = 3205000.0;
    bool loop = true;
    bool realtimePacing = true;
    float playbackSpeed = 1.0f;
    double maxSeconds = 0.0; // >0 stops automatically after maxSeconds of IQ
};

struct RtlSdrConfig {
    int deviceIndex = 0;
    double centerHz = 3205000.0;
    double sampleRate = 1024000.0;
    double gainDb = 32.0;
    bool agc = false;
    int directSampling = 2; // 0=Off, 1=I, 2=Q (default Q-branch for HF)
};

struct UhdConfig {
    std::string deviceArgs;
    double centerHz = 3205000.0;
    double sampleRate = 500000.0;
    double gainDb = 45.0;
    std::string antenna = "RX2";
    std::string clockSource = "internal";
};

struct AirspyHfConfig {
    uint64_t serial = 0;
    double centerHz = 3205000.0;
    double sampleRate = 192000.0;
    bool hfAgc = true;
    bool hfLna = true;
    int attDb = 0; // 0..48 in 6 dB steps
};

struct HackRfConfig {
    std::string serial;
    double centerHz = 3205000.0;
    double sampleRate = 2000000.0;
    int lnaGainDb = 32; // 0..40 step 8
    int vgaGainDb = 24; // 0..62 step 2
    bool ampEnable = false;
};

struct NetIqConfig {
    NetProtocol protocol = NetProtocol::UberSdr;
    std::string host = "127.0.0.1";
    int port = 8080;
    std::string path = "/ws";
    bool useTls = false;
    bool autoReconnect = false;
    double centerHz = 3205000.0;
    double rtlTcpSampleRate = 1024000.0;
    int rtlTcpGainTenths = 320;
    int rtlTcpDirectSampling = 2;
};

class IqSource {
public:
    virtual ~IqSource() = default;

    virtual const char* name() const = 0;
    virtual bool start(IqCallback cb) = 0;
    virtual void stop() = 0;

    virtual bool setFrequency(double hz) = 0;
    virtual bool setGain(double gainDb) = 0;

    virtual double sampleRate() const = 0;
    virtual double frequency() const = 0;
    virtual bool isRunning() const = 0;

    virtual bool isSeekable() const { return false; }
    virtual float progress() const { return 0.0f; }
    virtual bool seek(float /*norm01*/) { return false; }
    virtual void setPaused(bool /*paused*/) {}
    virtual bool isPaused() const { return false; }
    virtual void setLoop(bool /*loop*/) {}
    virtual void setPlaybackSpeed(float /*speed*/) {}

    virtual std::string statusText() const = 0;
};

std::vector<BackendInfo> probeAllBackends();

} // namespace player
