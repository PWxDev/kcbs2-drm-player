#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace drm {

class DprkEvsDecoder {
public:
    using AudioCallback = std::function<void(const float* stereoInterleaved, size_t stereoFrames)>;

    DprkEvsDecoder();
    ~DprkEvsDecoder();

    DprkEvsDecoder(const DprkEvsDecoder&) = delete;
    DprkEvsDecoder& operator=(const DprkEvsDecoder&) = delete;

    void setAudioCallback(AudioCallback cb);
    void setFrameModeCallback(std::function<void(const uint8_t*, size_t)> cb) { frameModeCb_ = std::move(cb); }
    // Optional sample position in the 48 kHz receiver input stream.
    void feedDataUnit(const uint8_t* data, size_t len, std::optional<uint64_t> inputSample = std::nullopt);
    void flush();

    size_t units() const { return unitCount_; }
    size_t groups() const { return groupCount_; }
    size_t keyedGroups() const { return keyedGroupCount_; }
    size_t textKeyedGroups() const { return textKeyedGroupCount_; }
    size_t blindKeyedGroups() const { return blindKeyedGroupCount_; }
    size_t carouselHits() const { return carouselHitCount_; }
    size_t role1Decoded() const { return role1DecodedCount_; }
    size_t role1Ber() const { return role1BerCount_; }
    void setRole1DonorEnabled(bool en) { role1DonorEnabled_ = en; }
    void setAcelpRtEnabled(bool en) { acelpRtEnabled_ = en; }
    void setTcxRtEnabled(bool en) { tcxRtEnabled_ = en; }
    void setHqRtEnabled(bool en) { hqRtEnabled_ = en; }
    void setHqRole1Enabled(bool en) { hqRole1Enabled_ = en; }
    void setHqSynthMode(int mode) { hqSynthMode_ = mode; }
    size_t acelpRtGroups() const { return acelpRtTimesMs_.size(); }
    const std::vector<double>& acelpRtTimesMs() const { return acelpRtTimesMs_; }
    size_t tcxRtGroups() const { return tcxRtTimesMs_.size(); }
    const std::vector<double>& tcxRtTimesMs() const { return tcxRtTimesMs_; }
    size_t hqRtGroups() const { return hqRtTimesMs_.size(); }
    const std::vector<double>& hqRtTimesMs() const { return hqRtTimesMs_; }
    size_t hqRole2Solved() const { return hqRole2SolvedCount_; }
    size_t hqRole3Solved() const { return hqRole3SolvedCount_; }
    size_t hqFramesDecoded() const { return hqFramesDecodedCount_; }
    size_t verifiedTextRecords() const { return verifiedRecordCount_; }
    bool hasSuperframe() const { return hasSf_; }
    uint32_t superframe() const { return sfCounter_; }
    size_t hqFrames() const { return hqFrames_; }
    size_t tcxFrames() const { return tcxFrames_; }
    size_t acelpFrames() const { return acelpFrames_; }
    size_t inactFrames() const { return inactFrames_; }
    std::string latestText() const;

private:
    struct PendingPhase {
        int phase = -1;
        uint8_t du[716]{};
    };
    struct PhaseTiming {
        uint64_t sample;
        int phase;
    };
    struct EvsImpl;

    void flushGroup();
    bool recoverGroupKey(const std::vector<PendingPhase>& grp, uint8_t outKs[16], int& outCribType, int& outCribOffset);
    void cacheKnownTextBlock(const uint8_t plain16[16]);
    void appendTextBlock(const uint8_t plain16[16], bool valid);
    void scanVerifiedRecords();
    void decodeGroupAudio(const std::vector<PendingPhase>& grp, const uint8_t* ksOrNull);

    AudioCallback audioCb_;
    std::function<void(const uint8_t*, size_t)> frameModeCb_;
    EvsImpl* evs_ = nullptr;
    std::vector<PendingPhase> pending_;
    std::optional<PhaseTiming> previousTiming_;

    size_t unitCount_ = 0;
    size_t groupCount_ = 0;
    size_t keyedGroupCount_ = 0;
    size_t textKeyedGroupCount_ = 0;
    size_t blindKeyedGroupCount_ = 0;
    size_t carouselHitCount_ = 0;
    size_t role1DecodedCount_ = 0;
    size_t role1BerCount_ = 0;
    bool role1DonorEnabled_ = false;
    bool acelpRtEnabled_ = true;
    bool tcxRtEnabled_ = true;
    bool hqRtEnabled_ = true;
    bool hqRole1Enabled_ = true;
    int hqSynthMode_ = 3;
    bool textKeysEnabled_ = true;
    int32_t lastKeyedLastUnit_ = -1;
    std::vector<double> acelpRtTimesMs_;
    std::vector<double> tcxRtTimesMs_;
    std::vector<double> hqRtTimesMs_;
    size_t hqRole2SolvedCount_ = 0;
    size_t hqRole3SolvedCount_ = 0;
    size_t hqFramesDecodedCount_ = 0;
    size_t verifiedRecordCount_ = 0;
    size_t unkeyedRun_ = 0;
    bool hasSf_ = false;
    uint32_t sfCounter_ = 0;
    size_t hqFrames_ = 0, tcxFrames_ = 0, acelpFrames_ = 0, inactFrames_ = 0;

    std::vector<std::array<uint8_t, 16>> knownTextBlocks_;
    std::vector<uint8_t> textBuf_;
    std::vector<uint8_t> textFlags_;
    bool textBreakBeforeNextBlock_ = false;
    std::string latestVerifiedText_;
    std::string latestFragmentText_;
};

} // namespace drm
