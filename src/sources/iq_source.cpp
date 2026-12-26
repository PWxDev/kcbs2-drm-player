// SPDX-License-Identifier: GPL-2.0-or-later
// KCBS2 DRM Player | PWxDev | https://github.com/PWxDev/kcbs2-drm-player
#include "iq_source.h"
#include "file_source.h"
#include "rtlsdr_source.h"
#include "uhd_source.h"
#include "airspyhf_source.h"
#include "hackrf_source.h"

namespace player {

std::vector<BackendInfo> probeAllBackends() {
    std::vector<BackendInfo> out;
    out.push_back({"IQ File (.cf32/.cs16/.cs8/.cu8)", "Built-in C++ stdio", true, "Always available"});
    out.push_back({"IQ Audio (.flac/.wav via libsndfile)", "libsndfile", FileSource::isSndfileAvailable(),
                   FileSource::isSndfileAvailable() ? "Loaded dynamically" : "Not found"});
    const auto rtlDevs = RtlSdrSource::listDevices();
    std::string rtlNote = "Not found";
    if (RtlSdrSource::isAvailable()) {
        rtlNote = "Loaded (" + std::to_string(rtlDevs.size()) + " device(s))";
        if (!rtlDevs.empty()) {
            rtlNote += ": ";
            for (size_t i = 0; i < rtlDevs.size(); ++i) {
                if (i > 0) rtlNote += "; ";
                rtlNote += rtlDevs[i];
            }
        }
    }
    out.push_back({"RTL-SDR", "librtlsdr", RtlSdrSource::isAvailable(), rtlNote});
    out.push_back({"USRP B210 (UHD)", "libuhd", UhdSource::isAvailable(),
                   UhdSource::isAvailable() ? "Loaded dynamically" : "Not found"});
    const auto airspyDevs = AirspyHfSource::listDevices();
    out.push_back({"Airspy HF+", "libairspyhf", AirspyHfSource::isAvailable(),
                   AirspyHfSource::isAvailable() ? ("Loaded (" + std::to_string(airspyDevs.size()) + " device(s))") : "Not found"});
    const auto hackDevs = HackRfSource::listDevices();
    out.push_back({"HackRF One", "libhackrf", HackRfSource::isAvailable(),
                   HackRfSource::isAvailable() ? ("Loaded (" + std::to_string(hackDevs.size()) + " device(s))") : HackRfSource::availabilityError()});
    out.push_back({"Network IQ (UberSDR / KiwiSDR / rtl_tcp)", "Sockets + OpenSSL", true, "Always available"});
    return out;
}

} // namespace player
