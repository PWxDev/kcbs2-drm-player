#include "speexresampler.h"
#include <cstring>
#include <algorithm>
#include <iostream>
using namespace std;

#define RESAMPLING_QUALITY 6 /* 0-10 : 0=fast/bad 10=slow/good */

SpeexResampler::SpeexResampler():resampler(nullptr), vecfInput(), vecfOutput(), iInputBuffered(0)
{
}

SpeexResampler::~SpeexResampler()
{
    Free();
}

void SpeexResampler::Free()
{
    if (resampler != nullptr)
    {
        speex_resampler_destroy(resampler);
        resampler = nullptr;
    }
    vecfInput.resize(0);
    vecfOutput.resize(0);
}

/* this function is only called when the input and output sample rates are different */
void SpeexResampler::Resample(CVector<_REAL>& rInput, CVector<_REAL>& rOutput)
{    
    // SDR++: keep unconsumed input and never index beyond a decoded frame.
    if (!resampler) Init(rInput.Size(), _REAL(rOutput.Size()) / rInput.Size());
    vecfInput.resize(iInputBuffered + size_t(rInput.Size()));
    for (int i=0;i<rInput.Size();++i) vecfInput[iInputBuffered+i]=float(rInput[i]);
    vecfOutput.assign(size_t(rOutput.Size()), 0.0f);
    spx_uint32_t used=spx_uint32_t(vecfInput.size()), generated=spx_uint32_t(vecfOutput.size());
    int err=speex_resampler_process_float(resampler,0,vecfInput.data(),&used,vecfOutput.data(),&generated);
    if(err!=RESAMPLER_ERR_SUCCESS) { Reset(); used=0; generated=0; }
    for(int i=0;i<rOutput.Size();++i) rOutput[i]=i<int(generated)?vecfOutput[i]:0.0;
    iInputBuffered=vecfInput.size()-used;
    std::move(vecfInput.begin()+used,vecfInput.end(),vecfInput.begin());
    vecfInput.resize(iInputBuffered);

}

size_t SpeexResampler::GetFreeInputSize() const
{
    return vecfInput.size() - iInputBuffered;
}

void SpeexResampler::Reset()
{
    iInputBuffered = 0;
    if (resampler != nullptr)
    {
        int err = speex_resampler_reset_mem(resampler);
        if (err != RESAMPLER_ERR_SUCCESS)
            cerr << "SpeexResampler::Init(): libspeexdsp error: " << speex_resampler_strerror(err) << endl;
    }
}

void SpeexResampler::Init(const int iNewInputBlockSize, const _REAL rNewRatio)
{
    Free();
    if (iNewInputBlockSize==0)
        return;
    if(rNewRatio<0.1) {
        cerr << "resampler initialised with too great a compression ratio" << endl;
        return;
    }
    size_t iInputBlockSize = size_t(iNewInputBlockSize);
    size_t iOutputBlockSize = size_t(iNewInputBlockSize * rNewRatio);
    iInputBuffered = 0;
    int err;
    resampler = speex_resampler_init(1, spx_uint32_t(iInputBlockSize), spx_uint32_t(iOutputBlockSize), RESAMPLING_QUALITY, &err);
    if (resampler == nullptr)
        cerr << "SpeexResampler::Init(): libspeexdsp error: " << speex_resampler_strerror(err)<< endl;
    vecfInput.resize(size_t(iInputBlockSize));
    vecfOutput.resize(size_t(iOutputBlockSize));
}

void SpeexResampler::Init(int iNewOutputBlockSize, int iInputSamplerate, int iOutputSamplerate)
{
    size_t iInputBlockSize = size_t((iInputSamplerate * iNewOutputBlockSize) / iOutputSamplerate);
    size_t iOutputBlockSize = size_t(iNewOutputBlockSize);
    int err = RESAMPLER_ERR_SUCCESS;
    if (resampler == nullptr)
    {
        resampler = speex_resampler_init(1, spx_uint32_t(iInputSamplerate), spx_uint32_t(iOutputSamplerate), RESAMPLING_QUALITY, &err);
        iInputBuffered = 0;
    }
    else
    {
        err = speex_resampler_set_rate(resampler, spx_uint32_t(iInputSamplerate), spx_uint32_t(iOutputSamplerate));
    }
    if (err == RESAMPLER_ERR_SUCCESS) {
        vecfInput.resize(std::max(iInputBuffered, size_t(iInputBlockSize)));
        vecfOutput.resize(size_t(iOutputBlockSize));
    }
    else {
        cerr << "SpeexResampler::Init(): libspeexdsp error: " << speex_resampler_strerror(err) << endl;
        Free();
    }
}
