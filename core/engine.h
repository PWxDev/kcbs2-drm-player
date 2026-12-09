#pragma once
#include <array>
#include <complex>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
namespace drm {
constexpr int inputRate=48000,outputRate=48000;
using Stereo=std::array<float,2>;
enum class EvsFrameMode : uint8_t { None = 0, Hq = 1, Tcx = 2, Acelp = 3, Inact = 4 };
constexpr uint8_t kEvsModeMask = 0x07;
constexpr uint8_t kEvsModeDecodedFlag = 0x08;
struct Service {int index=0;uint32_t id=0;std::string label,codec,text;float bitrate=0;bool audio=false;};
struct Status {
    bool timeSync=false,facSync=false,sdcSync=false,audioSync=false,evsActive=false;
    int mode=0,spectrum=0,mscQam=0,sdcQam=0,facGood=0,facTotal=0,sdcGood=0,sdcTotal=0,audioGood=0;
    float snr=0,offset=0,inputRms=0,agcGain=1.f;uint64_t pcmSamples=0;
    std::vector<std::complex<float>> facConstellation,sdcConstellation,mscConstellation;
    std::vector<float> cirDb,cirMs;float cirGuardStartMs=0.f,cirGuardEndMs=0.f;
    // Adapter health, populated by the Radio demodulator rather than the engine.
    unsigned inputGaps=0,audioUnderruns=0,audioOverflows=0,bufferedSamples=0;
    int selected=0;std::vector<Service> services;
};
// Synchronous engine, owned and called exclusively by a decoder worker.
class Engine {
public:
    explicit Engine(std::function<void(const Stereo*,size_t)> audio);
    ~Engine();
    void process(const std::complex<float>*,size_t);
    void selectService(int index);
    void setEvsModeCallback(std::function<void(const uint8_t*, size_t)> cb);
    Status status();
private:
    class Impl;std::unique_ptr<Impl> impl;
};
}
