#include "dprk_evs.h"
#include "dprk_acelp_rt.h"
#include "dprk_hq_rt.h"
#include "dprk_tcx_rt.h"
#include "dprk_text_keys.h"
#include "engine.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

extern "C" {
#include "options.h"
#include "cnst.h"
#include "prot.h"
#include "rom_com.h"
}
#undef min
#undef max
#undef SWAP

namespace drm {

namespace {

constexpr uint8_t TextKnown = 1;
constexpr uint8_t TextBreakBefore = 2;
constexpr uint8_t TextRecordCounted = 4;

uint16_t crc16_ccitt(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= uint16_t(data[i]) << 8;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x8000) ? uint16_t((crc << 1) ^ 0x1021) : uint16_t(crc << 1);
        }
    }
    return uint16_t(crc ^ 0xFFFF);
}

bool isTextUnit(uint16_t c) {
    if (c >= 0xAC00 && c <= 0xD7A3) return true; // Hangul Syllables
    if (c >= 0x3130 && c <= 0x318F) return true; // Hangul Compat Jamo
    if (c >= 0x0020 && c <= 0x007E) return true; // ASCII printable
    return c == 0x000A || c == 0x000D || c == 0x0009 || c == 0x00B0 || c == 0x2103 || c == 0x33A7 || c == 0x3000;
}

bool isHangulOrAsciiPunct(uint16_t c) {
    return (c >= 0x0020 && c <= 0x007E) || c == 0x000A || c == 0x000D || c == 0x00B0 || c == 0x2103 || c == 0x33A7;
}

bool isBodyOrOpenHeader(uint8_t b0, uint8_t b1) {
    if ((b0 & 0x7F) == 0x45 && b1 == 0xFC) return true;
    const int len = ((b0 & 7) << 4) | (b1 & 0x0F);
    if ((b0 & 0x7F) == 5 && len == 92) return true;
    if ((b0 & 0x7F) >= 0x20 && (b0 & 0x7F) <= 0x27 && len >= 2 && len <= 92 && (len % 2) == 0) return true;
    return false;
}

void appendUtf8(std::string& out, uint16_t cp) {
    if (cp == '\r') return;
    if (cp == '\n') { out.push_back(' '); return; }
    if (cp < 0x80) {
        out.push_back(char(cp));
    } else if (cp < 0x800) {
        out.push_back(char(0xC0 | (cp >> 6)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(char(0xE0 | (cp >> 12)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    }
}

std::string decodeUtf16LeUnits(const uint8_t* bytes, size_t len) {
    std::string out;
    for (size_t i = 0; i + 1 < len; i += 2) {
        const uint16_t cp = uint16_t(bytes[i]) | (uint16_t(bytes[i + 1]) << 8);
        if (cp == 0x0000 || cp == 0xBBBB || cp == 0xFFFF) continue;
        if (!isTextUnit(cp)) continue;
        appendUtf8(out, cp);
    }
    return out;
}

bool checkRole0EvsBits(const uint8_t* du, size_t nPhases, const uint8_t ks[16], int& outChecks) {
    int checks = 0;
    for (size_t p = 0; p < nPhases; ++p) {
        const uint8_t* u = du + p * 716;
        for (int c = 0; c < 5; ++c) {
            const uint8_t b0 = u[2 + c];
            const uint8_t p0 = uint8_t(u[7 + 131 * c] ^ ks[0]);
            if (b0 >= 0xF8 && b0 <= 0xFA) {
                ++checks;
                if ((p0 >> 7) & 1) return false;
            } else if (b0 == 0xFF) {
                ++checks;
                if (!((p0 >> 7) & 1)) return false;
            } else if (b0 == 0xFE) {
                ++checks;
                if ((p0 >> 6) & 1) return false;
            }
        }
    }
    outChecks = checks;
    return true;
}

} // namespace

struct DprkEvsDecoder::EvsImpl {
    Decoder_State st{};
    float out48k[L_FRAME48k]{};
    bool initialized = false;
    DprkAcelpRtSolver acelpSolver;
    DprkHqRtSolver hqSolver;
    DprkTcxRtSolver tcxSolver;
    DprkTextKeySolver textKeySolver;
    bool prevHqPartialOrBfi = false;

    void init() {
        if (initialized) destroy_decoder(&st);
        std::memset(&st, 0, sizeof(st));
        st.output_Fs = 48000;
        st.bitstreamformat = MIME;
        st.total_brate = ACELP_13k20;
        st.codec_mode = MODE1;
        init_decoder(&st);
        st.ini_frame = 0;
        initialized = true;
    }

    ~EvsImpl() {
        if (initialized) destroy_decoder(&st);
    }
};

DprkEvsDecoder::DprkEvsDecoder() : evs_(new EvsImpl()) {
    evs_->init();
    if (const char* env = std::getenv("SDRPP_DRM_ACELP_RT")) {
        if (std::strcmp(env, "0") == 0) {
            acelpRtEnabled_ = false;
        }
    }
    if (const char* env = std::getenv("SDRPP_DRM_TCX_RT")) {
        if (std::strcmp(env, "0") == 0) {
            tcxRtEnabled_ = false;
        }
    }
    if (const char* env = std::getenv("SDRPP_DRM_HQ_RT")) {
        if (std::strcmp(env, "0") == 0) {
            hqRtEnabled_ = false;
        }
    }
    if (const char* env = std::getenv("SDRPP_DRM_HQ_ROLE1")) {
        if (std::strcmp(env, "0") == 0) {
            hqRole1Enabled_ = false;
        }
    }
    if (const char* env = std::getenv("SDRPP_DRM_HQ_SYNTH")) {
        const int m = std::atoi(env);
        if (m >= 1 && m <= 3) {
            hqSynthMode_ = m;
        }
    }
    if (const char* env = std::getenv("SDRPP_DRM_TEXT_KEYS")) {
        if (std::strcmp(env, "0") == 0) {
            textKeysEnabled_ = false;
        }
    }
}

DprkEvsDecoder::~DprkEvsDecoder() {
    delete evs_;
}

void DprkEvsDecoder::setAudioCallback(AudioCallback cb) {
    audioCb_ = std::move(cb);
}

void DprkEvsDecoder::feedDataUnit(const uint8_t* data, size_t len, std::optional<uint64_t> inputSample) {
    if (!data || len != 716) return;
    if (data[0] != 0x40 || (data[1] != 0x00 && data[1] != 0x10 && data[1] != 0x20) ||
        data[662] != 0x00 || data[663] != 0x00) {
        return;
    }
    const uint16_t expectedCrc = (uint16_t(data[len - 2]) << 8) | uint16_t(data[len - 1]);
    if (crc16_ccitt(data, len - 2) != expectedCrc) return;

    size_t valid = 0, hq = 0, tcx = 0, acelp = 0, inact = 0;
    for (int g = 0; g < 5; ++g) {
        const uint8_t b[4] = {
            data[2 + g], data[7 + 131 * g + 32], data[7 + 131 * g + 65], data[7 + 131 * g + 98]
        };
        for (uint8_t toc : b) {
            if (toc >= 0xF8 && toc <= 0xFA) { ++hq; ++valid; }
            else if (toc >= 0xFC) { ++tcx; ++valid; }
            else if (toc >= 0x74 && toc <= 0x77) { ++inact; ++valid; }
            else if ((toc >= 0x50 && toc <= 0x63) || toc == 0x99) { ++acelp; ++valid; }
        }
    }
    if (valid < 16) return;

    ++unitCount_;
    hqFrames_ += hq;
    tcxFrames_ += tcx;
    acelpFrames_ += acelp;
    inactFrames_ += inact;

    const int phase = data[1] >> 4;
    bool newGroup = !pending_.empty() && phase <= pending_.back().phase;
    bool textDiscontinuity = false;
    if (inputSample && previousTiming_) {
        constexpr uint64_t samplesPerPhase = 19200;
        constexpr uint64_t slack = samplesPerPhase / 2;
        const int phaseStep = phase - previousTiming_->phase;
        if (*inputSample < previousTiming_->sample) {
            textDiscontinuity = true;
        } else {
            const uint64_t elapsed = *inputSample - previousTiming_->sample;
            newGroup = newGroup || (phaseStep > 0 && elapsed > phaseStep * samplesPerPhase + slack);
            // A group difference of at least two leaves a whole missing group.
            textDiscontinuity = elapsed > (6 + phaseStep) * samplesPerPhase - slack;
        }
    }
    if (newGroup || textDiscontinuity) flushGroup();
    if (textDiscontinuity) textBreakBeforeNextBlock_ = true;
    if (inputSample) previousTiming_ = PhaseTiming{*inputSample, phase};
    else previousTiming_.reset();

    if (phase == 0) {
        sfCounter_ = (uint32_t(data[664]) << 24) | (uint32_t(data[665]) << 16) |
                     (uint32_t(data[666]) << 8) | uint32_t(data[667]);
        hasSf_ = true;
    }

    PendingPhase item;
    item.phase = phase;
    std::memcpy(item.du, data, 716);
    pending_.push_back(item);

    if (phase == 2) {
        flushGroup();
    }
}

void DprkEvsDecoder::flush() {
    if (!pending_.empty()) {
        flushGroup();
    }
}

void DprkEvsDecoder::flushGroup() {
    if (pending_.empty()) return;
    std::vector<PendingPhase> grp = std::move(pending_);
    pending_.clear();
    ++groupCount_;

    uint8_t ks[16]{};
    int cribType = 0;
    int cribOffset = -1;
    bool hasKey = recoverGroupKey(grp, ks, cribType, cribOffset);
    bool fromTextModel = false;
    if (!hasKey && textKeysEnabled_ && grp.size() == 3 &&
        grp[0].phase == 0 && grp[1].phase == 1 && grp[2].phase == 2) {
        uint8_t dus[3][716];
        for (int p = 0; p < 3; ++p) std::memcpy(dus[p], grp[p].du, 716);
        float margin05 = 0.0f;
        bool isIdle = false;
        int choice = -1;
        const int32_t prevUnit = textBreakBeforeNextBlock_ ? -1 : lastKeyedLastUnit_;
        if (evs_->textKeySolver.solveGroup(dus, 3, prevUnit, ks, margin05, isIdle, choice)) {
            hasKey = true;
            fromTextModel = true;
            cribType = isIdle ? 0xFF : 0x54;
        }
    }

    if (hasKey) {
        if (fromTextModel) ++textKeyedGroupCount_;
        else ++keyedGroupCount_;
        if (cribType == 0xCC) ++carouselHitCount_;
        unkeyedRun_ = 0;

        // Place recovered 16B blocks at phase positions 0, 1, 2 in the rolling stream.
        int grpIdx = 0;
        for (int ph = 0; ph < 3; ++ph) {
            if (grpIdx < int(grp.size()) && grp[grpIdx].phase == ph) {
                uint8_t plain[16];
                for (int j = 0; j < 16; ++j) {
                    plain[j] = uint8_t(grp[grpIdx].du[698 + j] ^ ks[j]);
                }
                appendTextBlock(plain, true);
                cacheKnownTextBlock(plain);
                if (ph == 2) {
                    lastKeyedLastUnit_ = int32_t(uint16_t(plain[14]) | (uint16_t(plain[15]) << 8));
                }
                ++grpIdx;
            } else {
                uint8_t zeros[16]{};
                appendTextBlock(zeros, false);
                if (ph == 2) lastKeyedLastUnit_ = -1;
            }
        }
        scanVerifiedRecords();

        if (cribType == 0xBB || cribType == 0xCC || cribType == 0x54) {
            std::string frag;
            for (const auto& pp : grp) {
                uint8_t plain[16];
                for (int j = 0; j < 16; ++j) plain[j] = uint8_t(pp.du[698 + j] ^ ks[j]);
                bool allFill = true;
                for (int j = 0; j < 16; ++j) if (plain[j] != 0xBB) { allFill = false; break; }
                if (allFill) continue;
                size_t start = 0;
                size_t end = 16;
                // Skip 2B record header at start if present, and 2B CRC right before 00 padding
                if (isBodyOrOpenHeader(plain[0], plain[1])) {
                    start = ((plain[0] & 0x7F) == 0x45 && plain[1] == 0xFC) ? 16 : 2;
                }
                if (end >= 4 && !isTextUnit(uint16_t(plain[end - 2]) | (uint16_t(plain[end - 1]) << 8))) {
                    // likely trailing CRC or padding
                    for (size_t k = start; k + 1 < end; k += 2) {
                        uint16_t cp = uint16_t(plain[k]) | (uint16_t(plain[k + 1]) << 8);
                        if (cp == 0x0000 || cp == 0xBBBB) { end = k; break; }
                    }
                }
                if (start < end) {
                    frag += decodeUtf16LeUnits(plain + start, end - start);
                }
            }
            if (!frag.empty()) {
                if (!latestFragmentText_.empty()) latestFragmentText_ += " ";
                latestFragmentText_ += frag;
                if (latestFragmentText_.size() > 260) {
                    size_t cut = latestFragmentText_.size() - 220;
                    while (cut < latestFragmentText_.size() && (uint8_t(latestFragmentText_[cut]) & 0xC0) == 0x80) {
                        ++cut;
                    }
                    latestFragmentText_.erase(0, cut);
                }
            }
        }
    } else {
        ++unkeyedRun_;
        lastKeyedLastUnit_ = -1;
        uint8_t zeros[16]{};
        for (int ph = 0; ph < 3; ++ph) appendTextBlock(zeros, false);
    }

    decodeGroupAudio(grp, hasKey ? ks : nullptr);
}

bool DprkEvsDecoder::recoverGroupKey(const std::vector<PendingPhase>& grp, uint8_t outKs[16], int& outCribType, int& outCribOffset) {
    const size_t nPh = grp.size();
    const size_t nBytes = nPh * 16;
    if (nBytes < 16 || nPh > 3) return false;

    uint8_t tails[48]{};
    uint8_t dusFlat[3 * 716]{};
    for (size_t p = 0; p < nPh; ++p) {
        std::memcpy(tails + p * 16, grp[p].du + 698, 16);
        std::memcpy(dusFlat + p * 716, grp[p].du, 716);
    }

    int bestScore = -1;
    uint8_t bestKs[16]{};
    int bestCrib = 0;
    int bestOff = -1;

    // 1) Try 0xBB * 16 fill block (prioritizing aligned offsets 0, 16, 32).
    for (size_t off = 0; off + 16 <= nBytes; off += 16) {
        uint8_t ks[16]{};
        for (size_t j = 0; j < 16; ++j) ks[j] = uint8_t(tails[off + j] ^ 0xBB);

        int evsChecks = 0;
        if (!checkRole0EvsBits(dusFlat, nPh, ks, evsChecks)) continue;

        uint8_t plain[48]{};
        for (size_t k = 0; k < nBytes; ++k) plain[k] = uint8_t(tails[k] ^ ks[k % 16]);

        int hangul = 0, asciiPunct = 0, bad = 0, extraBB = 0;
        bool hasValidHdrAfter = false;
        if (off + 18 <= nBytes && isBodyOrOpenHeader(plain[off + 16], plain[off + 17])) {
            hasValidHdrAfter = true;
        }
        for (size_t k = 0; k < nBytes; k += 2) {
            if (k >= off && k < off + 16) continue;
            const uint16_t u16 = uint16_t(plain[k]) | (uint16_t(plain[k + 1]) << 8);
            if (u16 == 0xBBBB) { ++extraBB; continue; }
            if (u16 == 0x0000) continue;
            if (u16 >= 0xAC00 && u16 <= 0xD7A3) ++hangul;
            else if (isHangulOrAsciiPunct(u16)) ++asciiPunct;
            else if (isTextUnit(u16)) ++asciiPunct;
            else ++bad;
        }
        if (bad > 2 || extraBB > 0) continue;
        if (hangul < 3) continue;
        if (!hasValidHdrAfter && asciiPunct == 0) continue;

        const int score = hangul * 4 + asciiPunct * 2 + (hasValidHdrAfter ? 20 : 0) + evsChecks - bad * 4;
        if (score > bestScore) {
            bestScore = score;
            std::memcpy(bestKs, ks, 16);
            bestCrib = 0xBB;
            bestOff = int(off);
        }
    }

    // 2) Try 0xFF * 16 idle block when >=2 phases are present and all phases are 0xFFFF or padding/text.
    if (bestScore < 0 && nPh >= 2) {
        for (size_t off = 0; off + 16 <= nBytes; off += 16) {
            uint8_t ks[16]{};
            for (size_t j = 0; j < 16; ++j) ks[j] = uint8_t(tails[off + j] ^ 0xFF);
            int evsChecks = 0;
            if (!checkRole0EvsBits(dusFlat, nPh, ks, evsChecks)) continue;
            uint8_t plain[48]{};
            for (size_t k = 0; k < nBytes; ++k) plain[k] = uint8_t(tails[k] ^ ks[k % 16]);
            int ffUnits = 0, bad = 0;
            for (size_t k = 0; k < nBytes; k += 2) {
                const uint16_t u16 = uint16_t(plain[k]) | (uint16_t(plain[k + 1]) << 8);
                if (u16 == 0xFFFF) ++ffUnits;
                else if (u16 != 0x0000 && !isTextUnit(u16)) ++bad;
            }
            if (ffUnits >= 16 && bad <= 1) {
                const int score = ffUnits * 2 + evsChecks;
                if (score > bestScore) {
                    bestScore = score;
                    std::memcpy(bestKs, ks, 16);
                    bestCrib = 0xFF;
                    bestOff = int(off);
                }
            }
        }
    }

    // 3) Carousel XOR-link: match against cached known 16B text blocks (3-phase groups only to prevent false positives).
    if (bestScore < 0 && nPh == 3 && !knownTextBlocks_.empty()) {
        for (const auto& knownBlk : knownTextBlocks_) {
            for (size_t p = 0; p < nPh; ++p) {
                uint8_t ks[16]{};
                for (size_t j = 0; j < 16; ++j) ks[j] = uint8_t(tails[p * 16 + j] ^ knownBlk[j]);

                int evsChecks = 0;
                if (!checkRole0EvsBits(dusFlat, nPh, ks, evsChecks)) continue;
                if (evsChecks < 4) continue;

                uint8_t plain[48]{};
                for (size_t k = 0; k < nBytes; ++k) plain[k] = uint8_t(tails[k] ^ ks[k % 16]);

                int hangul = 0, asciiPunct = 0, spacesOrNl = 0, bad = 0, extraBB = 0;
                for (size_t k = 0; k < nBytes; k += 2) {
                    if (k >= p * 16 && k < (p + 1) * 16) continue;
                    const uint16_t u16 = uint16_t(plain[k]) | (uint16_t(plain[k + 1]) << 8);
                    if (u16 == 0xBBBB) { ++extraBB; continue; }
                    if (u16 == 0x0000) continue;
                    if (u16 >= 0xAC00 && u16 <= 0xD7A3) ++hangul;
                    else if (isHangulOrAsciiPunct(u16) || isTextUnit(u16)) {
                        ++asciiPunct;
                        if (u16 == 0x0020 || u16 == 0x000D || u16 == 0x000A) ++spacesOrNl;
                    } else {
                        ++bad;
                    }
                }
                if (bad > 0 || extraBB > 0 || hangul < 8 || asciiPunct < 2 || spacesOrNl < 1) continue;

                const int score = hangul * 4 + asciiPunct * 2 + evsChecks;
                if (score > bestScore) {
                    bestScore = score;
                    std::memcpy(bestKs, ks, 16);
                    bestCrib = 0xCC;
                    bestOff = int(p * 16);
                }
            }
        }
    }

    if (bestScore >= 0) {
        std::memcpy(outKs, bestKs, 16);
        outCribType = bestCrib;
        outCribOffset = bestOff;
        return true;
    }
    return false;
}

void DprkEvsDecoder::cacheKnownTextBlock(const uint8_t plain16[16]) {
    int hangul = 0, good = 0;
    bool hasFill = false;
    for (size_t k = 0; k < 16; k += 2) {
        const uint16_t u16 = uint16_t(plain16[k]) | (uint16_t(plain16[k + 1]) << 8);
        if (u16 == 0xBBBB || u16 == 0xFFFF) { hasFill = true; break; }
        if (u16 >= 0xAC00 && u16 <= 0xD7A3) { ++hangul; ++good; }
        else if (isTextUnit(u16) || u16 == 0x0000) { ++good; }
    }
    if (hasFill || good < 7 || hangul < 2) return;

    std::array<uint8_t, 16> blk{};
    std::memcpy(blk.data(), plain16, 16);
    for (const auto& existing : knownTextBlocks_) {
        if (existing == blk) return;
    }
    if (knownTextBlocks_.size() >= 1024) {
        knownTextBlocks_.erase(knownTextBlocks_.begin());
    }
    knownTextBlocks_.push_back(blk);
}

void DprkEvsDecoder::appendTextBlock(const uint8_t plain16[16], bool valid) {
    const size_t start = textFlags_.size();
    textBuf_.insert(textBuf_.end(), plain16, plain16 + 16);
    textFlags_.insert(textFlags_.end(), 16, valid ? TextKnown : 0);
    if (textBreakBeforeNextBlock_) {
        textFlags_[start] |= TextBreakBefore;
        textBreakBeforeNextBlock_ = false;
    }
    if (textBuf_.size() > 4096) {
        const size_t drop = textBuf_.size() - 2048;
        textBuf_.erase(textBuf_.begin(), textBuf_.begin() + ptrdiff_t(drop));
        textFlags_.erase(textFlags_.begin(), textFlags_.begin() + ptrdiff_t(drop));
    }
}

void DprkEvsDecoder::scanVerifiedRecords() {
    size_t pos = 0;
    std::string combined;
    while (pos + 16 <= textBuf_.size()) {
        if (!(textFlags_[pos] & TextKnown) || !(textFlags_[pos + 1] & TextKnown)) {
            pos += 16;
            continue;
        }
        const uint8_t b0 = textBuf_[pos];
        const uint8_t b1 = textBuf_[pos + 1];
        const size_t bodyLen = size_t(((b0 & 7) << 4) | (b1 & 0x0F));
        const bool finalRec = (b0 & 0x20) != 0;
        if (bodyLen == 0 || (bodyLen % 2) != 0) {
            pos += 16;
            continue;
        }
        const size_t bodyEnd = pos + 2 + bodyLen;
        const size_t crcEnd = bodyEnd + 2;
        const size_t padEnd = ((crcEnd + 15) / 16) * 16;
        const size_t reqEnd = finalRec ? padEnd : (padEnd + 16);
        if (reqEnd > textBuf_.size()) {
            pos += 16;
            continue;
        }
        bool allKnown = true;
        for (size_t k = pos; k < reqEnd; ++k) {
            if (!(textFlags_[k] & TextKnown) || (k != pos && (textFlags_[k] & TextBreakBefore))) {
                allKnown = false;
                break;
            }
        }
        if (!allKnown) {
            pos += 16;
            continue;
        }
        const uint16_t gotCrc = uint16_t(textBuf_[bodyEnd] << 8) | uint16_t(textBuf_[bodyEnd + 1]);
        if (crc16_ccitt(textBuf_.data() + pos, 2 + bodyLen) != gotCrc) {
            pos += 16;
            continue;
        }
        bool padOk = true;
        for (size_t k = crcEnd; k < padEnd; ++k) {
            if (textBuf_[k] != 0) { padOk = false; break; }
        }
        if (!padOk) {
            pos += 16;
            continue;
        }
        if (!finalRec) {
            for (size_t k = padEnd; k < padEnd + 16; ++k) {
                if (textBuf_[k] != 0xBB) { padOk = false; break; }
            }
            if (!padOk) {
                pos += 16;
                continue;
            }
        }

        size_t textStart = pos + 2;
        if ((b0 & 0x7F) == 0x45 && b1 == 0xFC && bodyLen >= 36) {
            textStart = pos + 38;
        }
        if (textStart < bodyEnd) {
            std::string s = decodeUtf16LeUnits(textBuf_.data() + textStart, bodyEnd - textStart);
            if (!s.empty()) {
                if (!combined.empty()) combined += " | ";
                combined += s;
            }
        }
        if (!(textFlags_[pos] & TextRecordCounted)) {
            textFlags_[pos] |= TextRecordCounted;
            ++verifiedRecordCount_;
        }
        pos = reqEnd;
    }
    if (!combined.empty()) {
        if (combined.size() > 260) {
            size_t cut = combined.size() - 220;
            while (cut < combined.size() && (uint8_t(combined[cut]) & 0xC0) == 0x80) ++cut;
            combined.erase(0, cut);
        }
        latestVerifiedText_ = combined;
    }
}

void DprkEvsDecoder::decodeGroupAudio(const std::vector<PendingPhase>& grp, const uint8_t* ksOrNull) {
    if (!audioCb_ || !evs_ || !evs_->initialized) return;

    bool acelpSolved = false;
    bool tcxSolved = false;
    bool hqSolved = false;
    uint8_t rawRoles[4][15][33]{};
    AcelpRtOutput acelpOut;
    HqRtOutput hqOut;
    uint8_t solvedTcxMasks[4][11]{};
    bool tcxRoleSolved[4]{};
    if ((acelpRtEnabled_ || tcxRtEnabled_ || hqRtEnabled_) && !grp.empty() && grp.size() <= 3) {
        int acelpTotal = 0;
        int tcxTotal = 0;
        int hqTotal = 0;
        for (size_t p = 0; p < grp.size(); ++p) {
            const uint8_t* u = grp[p].du;
            for (int c = 0; c < 5; ++c) {
                const int s = int(p) * 5 + c;
                rawRoles[0][s][0] = u[2 + c];
                std::memcpy(rawRoles[0][s] + 1, u + 7 + 131 * c, 32);
                std::memcpy(rawRoles[1][s], u + 7 + 131 * c + 32, 33);
                std::memcpy(rawRoles[2][s], u + 7 + 131 * c + 65, 33);
                std::memcpy(rawRoles[3][s], u + 7 + 131 * c + 98, 33);
                for (int r = 0; r < 4; ++r) {
                    const uint8_t h = rawRoles[r][s][0];
                    if (h >= 0x50 && h <= 0x63) ++acelpTotal;
                    else if (h >= 0xFD && h <= 0xFF) ++tcxTotal;
                    else if (h >= 0xF8 && h <= 0xFA) ++hqTotal;
                }
            }
        }
        if (hqRtEnabled_ && ksOrNull != nullptr && hqTotal >= 1) {
            double solveMs = 0.0;
            hqSolved = evs_->hqSolver.solveSuperframe(
                rawRoles, int(grp.size() * 5), ksOrNull, hqOut, solveMs
            );
            if (hqOut.ranBeamSearch) {
                hqRtTimesMs_.push_back(solveMs);
            }
            if (hqOut.roleAccepted[2]) ++hqRole2SolvedCount_;
            if (hqOut.roleAccepted[3]) ++hqRole3SolvedCount_;
        }
        AcelpHqCrossHint hqHint;
        const AcelpHqCrossHint* hqHintPtr = nullptr;
        if (hqSolved) {
            for (int r = 0; r < 4; ++r) {
                hqHint.roleAccepted[r] = hqOut.roleAccepted[r];
                hqHint.roleHqCount[r] = hqOut.roleHqCount[r];
                hqHint.stage1J01[r][0] = hqOut.stage1Masks[r][0];
                hqHint.stage1J01[r][1] = hqOut.stage1Masks[r][1];
            }
            hqHintPtr = &hqHint;
        }
        if (grp.size() == 3 && acelpRtEnabled_ && ((ksOrNull != nullptr && acelpTotal >= 4) || acelpTotal >= 16)) {
            double solveMs = 0.0;
            acelpSolved = evs_->acelpSolver.solveSuperframe(
                rawRoles, 15, ksOrNull, ksOrNull != nullptr, acelpOut, solveMs, hqHintPtr
            );
            if (acelpSolved) {
                acelpRtTimesMs_.push_back(solveMs);
            }
        }
        if (grp.size() == 3 && tcxRtEnabled_ && ksOrNull != nullptr && tcxTotal >= 12) {
            double solveMs = 0.0;
            tcxSolved = evs_->tcxSolver.solveSuperframe(
                rawRoles, 15, ksOrNull, solvedTcxMasks, tcxRoleSolved, solveMs
            );
            if (tcxSolved) {
                tcxRtTimesMs_.push_back(solveMs);
            }
        }
        if (ksOrNull == nullptr && (acelpSolved || tcxSolved)) {
            ++blindKeyedGroupCount_;
            unkeyedRun_ = 0;
        }
    }

    const bool longUnkeyed = (ksOrNull == nullptr) && !acelpSolved && !tcxSolved && (unkeyedRun_ > 4);
    if (longUnkeyed) {
        const size_t totalSamples = grp.size() * 20 * 960;
        std::vector<float> zeros(totalSamples * 2, 0.f);
        if (frameModeCb_) {
            std::vector<uint8_t> zerosModes(grp.size() * 20, 0);
            frameModeCb_(zerosModes.data(), zerosModes.size());
        }
        audioCb_(zeros.data(), totalSamples);
        return;
    }

    std::vector<float> stereoOut;
    stereoOut.reserve(grp.size() * 20 * 960 * 2);
    std::vector<uint8_t> frameModes;
    frameModes.reserve(grp.size() * 20);
    // -2.2 dB headroom matching kcbs2-drm-decode listening attenuation
    constexpr float scale = 0.776247f / 32768.0f;
    uint8_t dummy[33]{};

    uint8_t role0Frame[33]{};
    bool hasRole0 = false;

    for (size_t ppIdx = 0; ppIdx < grp.size(); ++ppIdx) {
        const auto& pp = grp[ppIdx];
        const uint8_t* u = pp.du;
        for (int c = 0; c < 5; ++c) {
            const int sIdx = int(ppIdx) * 5 + c;
            for (int r = 0; r < 4; ++r) {
                const uint8_t hdr = (r == 0) ? u[2 + c] : u[7 + 131 * c + 32 + 33 * (r - 1)];
                auto evsMode = EvsFrameMode::None;
                if (hdr >= 0xF8 && hdr <= 0xFA) evsMode = EvsFrameMode::Hq;
                else if (hdr >= 0xFC) evsMode = EvsFrameMode::Tcx;
                else if (hdr >= 0x74 && hdr <= 0x77) evsMode = EvsFrameMode::Inact;
                else if ((hdr >= 0x50 && hdr <= 0x63) || hdr == 0x99) evsMode = EvsFrameMode::Acelp;
                bool decodedNormal = false;

                sdrpp_evs_partial_mode = 0;
                if (r == 0 && ksOrNull != nullptr) {
                    role0Frame[0] = u[2 + c];
                    std::memcpy(role0Frame + 1, u + 7 + 131 * c, 32);
                    for (int j = 0; j < 11; ++j) {
                        role0Frame[1 + 3 * j] ^= ksOrNull[j];
                    }
                    hasRole0 = true;
                    read_indices_from_djb(&evs_->st, role0Frame, 264, 0, 0);
                    if (evs_->st.bfi) {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_MISSING);
                    } else {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_NORMAL);
                        decodedNormal = true;
                    }
                    evs_->prevHqPartialOrBfi = evs_->st.bfi || !decodedNormal;
                } else if (tcxSolved && tcxRoleSolved[r] &&
                           rawRoles[r][sIdx][0] >= 0xFD && rawRoles[r][sIdx][0] <= 0xFF) {
                    uint8_t fr[33];
                    std::memcpy(fr, rawRoles[r][sIdx], 33);
                    for (int j = 0; j < 11; ++j) {
                        fr[1 + 3 * j] ^= solvedTcxMasks[r][j];
                    }
                    read_indices_from_djb(&evs_->st, fr, 264, 0, 0);
                    if (evs_->st.bfi) {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_MISSING);
                    } else {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_NORMAL);
                        decodedNormal = true;
                    }
                    evs_->prevHqPartialOrBfi = evs_->st.bfi || !decodedNormal;
                } else if (hqSolved && r >= 1 && hqOut.frameAccepted[r][sIdx] &&
                           hqOut.solvedFrames[r][sIdx][0] >= 0xF8 && hqOut.solvedFrames[r][sIdx][0] <= 0xFA &&
                           (r == 1 ? hqRole1Enabled_ : hqOut.roleAccepted[r])) {
                    sdrpp_evs_partial_mode = 4;
                    sdrpp_evs_hq_synth_mode = hqSynthMode_;
                    sdrpp_evs_hq_ecu_prev_bfi = evs_->prevHqPartialOrBfi ? 1 : 0;
                    read_indices_from_djb(&evs_->st, hqOut.solvedFrames[r][sIdx], 264, 0, 0);
                    if (evs_->st.bfi) {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_MISSING);
                    } else {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_NORMAL);
                        decodedNormal = true;
                    }
                    sdrpp_evs_partial_mode = 0;
                    sdrpp_evs_hq_synth_mode = 3;
                    sdrpp_evs_hq_ecu_prev_bfi = 0;
                    evs_->prevHqPartialOrBfi = true;
                    if (decodedNormal) {
                        ++hqFramesDecodedCount_;
                        if (r == 1) ++role1DecodedCount_;
                    }
                } else if (acelpSolved && acelpOut.frameAccepted[r][sIdx] &&
                           ((acelpOut.solvedFrames[r][sIdx][0] >= 0x50 && acelpOut.solvedFrames[r][sIdx][0] <= 0x63) || acelpOut.gscSafe[r][sIdx])) {
                    sdrpp_evs_partial_mode = acelpOut.partialMode;
                    read_indices_from_djb(&evs_->st, acelpOut.solvedFrames[r][sIdx], 264, 0, 0);
                    if (evs_->st.bfi) {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_MISSING);
                    } else {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_NORMAL);
                        decodedNormal = true;
                    }
                    sdrpp_evs_partial_mode = 0;
                    evs_->prevHqPartialOrBfi = true;
                } else if (r == 1 && role1DonorEnabled_ && ksOrNull != nullptr && hasRole0 &&
                           ((u[7 + 131 * c + 32] & 0xFC) == (role0Frame[0] & 0xFC))) {
                    uint8_t fr[33];
                    std::memcpy(fr, u + 7 + 131 * c + 32, 33);
                    // Unmask first 5 masked bytes from ks[11..15]; fill remaining 6 from adjacent Role-0 donor.
                    for (int j = 0; j < 5; ++j) {
                        fr[1 + 3 * j] ^= ksOrNull[11 + j];
                    }
                    for (int j = 5; j < 11; ++j) {
                        fr[1 + 3 * j] = role0Frame[1 + 3 * j];
                    }
                    read_indices_from_djb(&evs_->st, fr, 264, 0, 0);
                    if (evs_->st.bfi) {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_MISSING);
                    } else {
                        evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_NORMAL);
                        decodedNormal = true;
                    }
                    ++role1DecodedCount_;
                    if (evs_->st.BER_detect) ++role1BerCount_;
                    evs_->prevHqPartialOrBfi = true;
                } else {
                    read_indices_from_djb(&evs_->st, dummy, 0, 0, 0);
                    evs_dec(&evs_->st, evs_->out48k, FRAMEMODE_MISSING);
                    evs_->prevHqPartialOrBfi = true;
                }
                if (evs_->st.ini_frame < MAX_FRAME_COUNTER) {
                    evs_->st.ini_frame++;
                }
                frameModes.push_back(static_cast<uint8_t>(static_cast<uint8_t>(evsMode) | (decodedNormal ? kEvsModeDecodedFlag : 0)));
                for (int i = 0; i < 960; ++i) {
                    const float s = std::clamp(evs_->out48k[i] * scale, -0.99f, 0.99f);
                    stereoOut.push_back(s);
                    stereoOut.push_back(s);
                }
            }
        }
    }

    if (!stereoOut.empty()) {
        if (frameModeCb_ && !frameModes.empty()) {
            frameModeCb_(frameModes.data(), frameModes.size());
        }
        audioCb_(stereoOut.data(), stereoOut.size() / 2);
    }
}

std::string DprkEvsDecoder::latestText() const {
    if (!latestVerifiedText_.empty()) return latestVerifiedText_;
    return latestFragmentText_;
}

} // namespace drm
