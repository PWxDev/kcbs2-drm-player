#include "engine.h"
#include "dprk_evs.h"
#include "DrmReceiver.h"
#include "util/Settings.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <stdexcept>
#include <mutex>

namespace drm {
// FFTW's double-precision planner is shared by all DRM instances.
static std::mutex engineMutex;
class Input : public CSoundInInterface {
public:
    std::deque<std::complex<float>> pending;
    size_t consumed=0;
    double rmsSq=0.0;
    bool rmsInit=false;
    float agcGain=1.f;
    float lastRms=0.f;
    bool Init(int rate,int,bool) override {if(rate!=inputRate)throw std::runtime_error("DRM input rate changed");return false;}
    bool Read(CVector<short>& data) override {
        const size_t n=size_t(data.Size()/2);
        if(pending.size()<n)throw std::runtime_error("DRM input underrun");
        float startGain=agcGain;
        if(n>0){
            double blockPower=0.0;
            for(size_t i=0;i<n;++i){const auto& v=pending[i];blockPower+=double(v.real())*v.real()+double(v.imag())*v.imag();}
            blockPower/=double(n);
            rmsSq=rmsInit?(0.95*rmsSq+0.05*blockPower):blockPower;
            const float rms=float(std::sqrt(std::max(rmsSq,0.0)));
            lastRms=rms;
            if(!rmsInit){
                // Snap immediately on first block so Dream sees a clean initial signal level.
                agcGain=(rms>1e-6f)?std::clamp(0.15f/rms,0.05f,256.f):1.f;
                startGain=agcGain;
                rmsInit=true;
            }else if(rms>1e-6f){
                const float scaledRms=rms*agcGain;
                // Hold gain flat within [0.04, 0.28] to avoid modulating OFDM channel estimates during fading.
                if(scaledRms>0.28f){
                    const float desired=std::clamp(0.15f/rms,0.05f,256.f);
                    agcGain=0.95f*agcGain+0.05f*desired;
                }else if(scaledRms<0.04f){
                    const float desired=std::clamp(0.15f/rms,0.05f,256.f);
                    agcGain=0.99f*agcGain+0.01f*desired;
                }
            }
        }
        const float gainStep=(n>1)?((agcGain-startGain)/float(n-1)):0.f;
        for(size_t k=0;k<n;++k){
            const auto v=pending.front();pending.pop_front();++consumed;
            const float scale=(startGain+gainStep*float(k))*32768.f;
            data[int(2*k)]=short(std::clamp(v.real()*scale,-32768.f,32767.f));
            data[int(2*k+1)]=short(std::clamp(v.imag()*scale,-32768.f,32767.f));
        }
        return false;
    }
    void Close() override {}
    void Enumerate(std::vector<std::string>&,std::vector<std::string>&,std::string&) override {}
    std::string GetDev() override {return "SDR++ IQ";}
    void SetDev(std::string) override {}
    std::string GetVersion() override {return "SDR++ IQ";}
};
class Output : public CSoundOutInterface {
public:
    std::function<void(const Stereo*,size_t)> callback;
    uint64_t samples=0;
    bool Init(int rate,int,bool) override {if(rate!=outputRate)throw std::runtime_error("DRM PCM rate changed");return false;}
    bool Write(CVector<short>& data) override {
        std::vector<Stereo> pcm(size_t(data.Size()/2));
        for(size_t i=0;i<pcm.size();++i)pcm[i]={data[int(2*i)]/32768.f,data[int(2*i+1)]/32768.f};
        samples+=pcm.size();if(callback)callback(pcm.data(),pcm.size());return false;
    }
    void Close() override {}
    void Enumerate(std::vector<std::string>&,std::vector<std::string>&,std::string&) override {}
    std::string GetDev() override {return "SDR++ PCM";}
    void SetDev(std::string) override {}
    std::string GetVersion() override {return "SDR++ PCM";}
};
class Engine::Impl {
public:
    Input input;Output output;CSettings settings;CDRMReceiver receiver;
    DprkEvsDecoder dprk;
    int dprkPacketId=-1;
    Impl(std::function<void(const Stereo*,size_t)> callback):receiver(&settings){
        output.callback=std::move(callback);
        receiver.LoadSettings();
        receiver.GetReceiveData()->AttachInput(&input);
        receiver.GetReceiveData()->SetInChanSel(CS_IQ_POS_ZERO);
        receiver.GetWriteData()->AttachOutput(&output);
        receiver.GetParameters()->SetNewSigSampleRate(inputRate);
        receiver.GetParameters()->SetNewAudSampleRate(outputRate);
        receiver.GetAudSorceDec()->SetReverbEffect(false);
        receiver.GetFreqSyncAcq()->SetSearchWindow(VIRTUAL_INTERMED_FREQ,2000);
        dprk.setAudioCallback([this](const float* stereo,size_t n){
            std::vector<Stereo> pcm(n);
            for(size_t i=0;i<n;++i)pcm[i]={stereo[2*i],stereo[2*i+1]};
            output.samples+=n;
            if(output.callback)output.callback(pcm.data(),n);
        });
        receiver.GetDataDecoder()->SetRawDataUnitCallback([this](int packetId,const uint8_t* data,size_t len){
            const size_t before=dprk.units();
            dprk.feedDataUnit(data,len,input.consumed);
            if(dprk.units()>before)dprkPacketId=packetId;
        });
        receiver.InitReceiverMode();receiver.SetInStartMode();
    }
    ~Impl(){dprk.flush();receiver.CloseSoundInterfaces();}
};
Engine::Engine(std::function<void(const Stereo*,size_t)> audio){std::lock_guard<std::mutex> lock(engineMutex);impl=std::make_unique<Impl>(std::move(audio));}
Engine::~Engine(){std::lock_guard<std::mutex> lock(engineMutex);impl.reset();}
void Engine::process(const std::complex<float>* input,size_t count){
    std::lock_guard<std::mutex> lock(engineMutex);
    impl->input.pending.insert(impl->input.pending.end(),input,input+count);
    // Maximum half-symbol input at 48 kHz is 640 samples; allow initialization
    // and mode changes to adjust read size without underrunning.
    while(impl->input.pending.size()>=1280){
        auto before=impl->input.consumed;impl->receiver.process();
        if(impl->input.consumed==before)throw std::runtime_error("DRM decoder did not consume input");
    }
}
void Engine::selectService(int index){if(index>=0&&index<4)impl->receiver.GetParameters()->SetCurSelAudioService(index);}
void Engine::setEvsModeCallback(std::function<void(const uint8_t*, size_t)> cb){impl->dprk.setFrameModeCallback(std::move(cb));}
Status Engine::status(){
    auto& p=*impl->receiver.GetParameters();Status s;
    s.timeSync=p.ReceiveStatus.TSync.GetStatus()==RX_OK;s.facSync=p.ReceiveStatus.FAC.GetStatus()==RX_OK;
    s.sdcSync=p.ReceiveStatus.SDC.GetStatus()==RX_OK;s.audioSync=(p.ReceiveStatus.SLAudio.GetStatus()==RX_OK)||((impl->dprk.keyedGroups()+impl->dprk.textKeyedGroups()+impl->dprk.blindKeyedGroups())>0);
    s.evsActive=(impl->dprk.units()>0);
    s.mode=int(p.GetWaveMode());s.spectrum=int(p.GetSpectrumOccup());s.snr=float(p.GetSNR());s.offset=float(p.GetDCFrequency());
    auto qamOrder=[](ECodScheme cs){
        switch(cs){
            case CS_1_SM: return 4;
            case CS_2_SM: return 16;
            case CS_3_SM:
            case CS_3_HMSYM:
            case CS_3_HMMIX: return 64;
            default: return 0;
        }
    };
    s.mscQam=qamOrder(p.eMSCCodingScheme);
    s.sdcQam=qamOrder(p.eSDCCodingScheme);
    auto copyConstellation=[](CMLCDecoder* dec,std::vector<std::complex<float>>& dst,size_t maxPts){
        if(!dec)return;
        CVector<_COMPLEX> vec;
        dec->GetVectorSpace(vec);
        const int sz=vec.Size();
        if(sz<=0)return;
        bool nonZero=false;
        const size_t step=std::max<size_t>(1,size_t(sz)/maxPts);
        dst.reserve(std::min(size_t(sz),maxPts));
        for(int i=0;i<sz;i+=int(step)){
            const float re=float(vec[i].real()),im=float(vec[i].imag());
            if(!std::isfinite(re)||!std::isfinite(im))continue;
            if(re!=0.f||im!=0.f)nonZero=true;
            dst.emplace_back(re,im);
            if(dst.size()>=maxPts)break;
        }
        if(!nonZero)dst.clear();
    };
    copyConstellation(impl->receiver.GetFACMLC(),s.facConstellation,120);
    copyConstellation(impl->receiver.GetSDCMLC(),s.sdcConstellation,200);
    copyConstellation(impl->receiver.GetMSCMLC(),s.mscConstellation,512);
    if(s.timeSync){
        if(auto* ch=impl->receiver.GetChannelEstimation()){
            CVector<_REAL> cirData,cirScale;
            _REAL lb=0,hb=0,gs=0,ge=0,pb=0,pe=0;
            ch->GetAvPoDeSp(cirData,cirScale,lb,hb,gs,ge,pb,pe);
            const int nCir=cirData.Size();
            if(nCir>=2&&cirScale.Size()==nCir){
                bool hasSignal=false;
                s.cirDb.reserve(size_t(nCir));s.cirMs.reserve(size_t(nCir));
                for(int i=0;i<nCir;++i){
                    const double dv=double(cirData[i]),ms=double(cirScale[i]);
                    if(!std::isfinite(ms))continue;
                    const float db=(!std::isfinite(dv)||dv<=-100.0)?-100.f:float(dv);
                    if(db>-99.f)hasSignal=true;
                    s.cirDb.push_back(db);s.cirMs.push_back(float(ms));
                }
                if(!hasSignal||s.cirMs.size()<2){s.cirDb.clear();s.cirMs.clear();}
                else{s.cirGuardStartMs=float(gs);s.cirGuardEndMs=float(ge);}
            }
        }
    }
    s.inputRms=impl->input.lastRms;s.agcGain=impl->input.agcGain;
    s.facGood=p.ReceiveStatus.FAC.GetOKCount();s.facTotal=p.ReceiveStatus.FAC.GetCount();
    s.sdcGood=p.ReceiveStatus.SDC.GetOKCount();s.sdcTotal=p.ReceiveStatus.SDC.GetCount();
    s.audioGood=p.ReceiveStatus.SLAudio.GetOKCount();s.pcmSamples=impl->output.samples;s.selected=p.GetCurSelAudioService();
    for(size_t i=0;i<p.Service.size();++i){auto& v=p.Service[i];if(!v.IsActive())continue;
        Service svc;svc.index=int(i);svc.id=v.iServiceID;svc.label=v.strLabel;svc.text=v.AudioParam.strTextMessage;
        svc.audio=v.eAudDataFlag==CService::SF_AUDIO;svc.bitrate=float(p.GetBitRateKbps(int(i),false));
        if (!svc.audio) {
            svc.codec="Data";
            if (impl->dprk.units()>0 && v.DataParam.ePacketModInd==CDataParam::PM_PACKET_MODE && v.DataParam.iPacketID==impl->dprkPacketId) {
                svc.codec="EVS 13.2k (4-Role RT + Text)";
                const size_t tot=std::max<size_t>(1,impl->dprk.hqFrames()+impl->dprk.tcxFrames()+impl->dprk.acelpFrames()+impl->dprk.inactFrames());
                char info[192];
                if (impl->dprk.hasSuperframe())
                    std::snprintf(info,sizeof(info),"Units %zu | Keyed %zu+%zu+%zu/%zu (Carousel %zu) | SF 0x%08X | HQ %zu%% TCX %zu%% ACELP %zu%%",
                        impl->dprk.units(),impl->dprk.keyedGroups(),impl->dprk.textKeyedGroups(),impl->dprk.blindKeyedGroups(),impl->dprk.groups(),impl->dprk.carouselHits(),impl->dprk.superframe(),
                        (impl->dprk.hqFrames()*100)/tot,(impl->dprk.tcxFrames()*100)/tot,(impl->dprk.acelpFrames()*100)/tot);
                else
                    std::snprintf(info,sizeof(info),"Units %zu | Keyed %zu+%zu+%zu/%zu (Carousel %zu) | HQ %zu%% TCX %zu%% ACELP %zu%%",
                        impl->dprk.units(),impl->dprk.keyedGroups(),impl->dprk.textKeyedGroups(),impl->dprk.blindKeyedGroups(),impl->dprk.groups(),impl->dprk.carouselHits(),
                        (impl->dprk.hqFrames()*100)/tot,(impl->dprk.tcxFrames()*100)/tot,(impl->dprk.acelpFrames()*100)/tot);
                svc.text=info;
                const std::string decodedTxt=impl->dprk.latestText();
                if (!decodedTxt.empty()) {
                    svc.text += "\n";
                    svc.text += decodedTxt;
                }
            }
        }
        else switch (v.AudioParam.eAudioCoding) {
            case CAudioParam::AC_xHE_AAC: svc.codec="xHE-AAC"; break;
            case CAudioParam::AC_AAC: svc.codec="AAC"; break;
            case CAudioParam::AC_OPUS: svc.codec="Unsupported coding 1"; break;
            case CAudioParam::AC_RESERVED: svc.codec="Unsupported coding 2"; break;
            default: svc.codec="No audio config"; break;
        }
        s.services.push_back(std::move(svc));
    }
    return s;
}
}
