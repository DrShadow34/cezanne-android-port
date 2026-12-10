#define LOG_TAG "cezanne-radio"

#include "Radio.h"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

namespace cezanne::radio {

using ::android::base::StartsWith;

namespace {
// reports that belong to the MD's IMS side; the ones with the subscriber's
// addresses in them are logged by name only
const char* const kUrcs[] = {"+CIREGU:", "+CIREPI:", "+CIREPH:", "+EIMSPDN:", "+EIMS:", "+EIMCFLAG:",
                             "+EIMSDEREG:", "+ESIPCPI:", "+EIMSESS:", "+EIREG:", "+EVADSREP:",
                             "+EIMSUI:", "+EIMSREGRESP:", "+EIMSCMODE:", "+ECCTRL:", "+EIMSPDNOOS",
                             "+EIMSREGURI:", "+ESIPREGINFO:", "+EIMSXUI:", "+EIMSGEO:"};
const char* const kPrivate[] = {"+EIMSREGURI:", "+ESIPREGINFO:", "+EIMSXUI:", "+EIMSGEO:"};
}  // namespace

bool Ims::isUrc(const std::string& line) {
    for (const char* u : kUrcs)
        if (StartsWith(line, u)) return true;
    return false;
}

void Ims::init() {
    // registration and "IMS voice over PS" reports, as MIUI's RIL at its start
    mModem->at.send("AT+CIREG=2");
    mModem->at.send("AT+CIREP=1");
    auto p = atParams(mModem->at.send("AT+CIREG?", "+CIREG:").first("+CIREG:"));
    if (p.size() > 1) mRegistered = toInt(p[1], 0) == 1;
    p = atParams(mModem->at.send("AT+CIREP?", "+CIREP:").first("+CIREP:"));
    if (p.size() > 1) mVoicePs = toInt(p[1], -1);
}

/*
 * What the MD's IMS stack may do, MIUI's AT+EIMSCFG=<VoLTE>, <ViLTE>,
 * <VoWiFi>, <ViWiFi>, <SMS over IMS>, <emergency over IMS> (libmtk-ril.so,
 * RmcImsControlRequestHandler::requestSetImsCfg; MIUI sent 0,0,0,0,1,1 for
 * this operator: no VoLTE). Voice on with persist.vendor.radio.volte = 1.
 */
bool Ims::wanted() const {
    return ::android::base::GetIntProperty("persist.vendor.radio.volte", 0) != 0;
}

void Ims::simReady() {
    int want = wanted() ? 1 : 0;
    if (want == mConfigured || (want == 0 && mConfigured < 0)) return;
    if (want) {
        // the MD asks before it brings its IMS context up ("+EIMSPDN: ...")
        mModem->at.send("AT+EIMSPDN= \"onoff\", 1");
        /*
         * The MD's IMS side only works for the operators on its list
         * (imc_check_mncmcc_whitelist in the MD's symbols), unless this
         * value of its configuration is 1: engineer mode's "mncmcc check".
         * Kept by the MD; in effect from its next start.
         */
        auto p = atParams(mModem->at.send("AT+ECFGGET=\"mncmcc_pass_flag\"", "+ECFGGET:").first("+ECFGGET:"));
        if (p.size() > 1 && p[1] == "0") {
            AtResponse f = mModem->at.send("AT+ECFGSET=\"mncmcc_pass_flag\",\"1\"", "", 10000);
            LOG(INFO) << "slot " << mModem->slot + 1 << ": IMS for any operator: " << (f.ok ? "ok" : f.final);
        }
        mModem->data->syncApns();
    }
    AtResponse r = mModem->at.send("AT+EIMSCFG=" + std::to_string(want) + ",0,0,0,1,1", "", 30000);
    LOG(INFO) << "slot " << mModem->slot + 1 << ": IMS voice " << (want ? "on" : "off") << ": "
              << (r.ok ? "ok" : r.timeout ? "no answer" : r.final);
    if (r.ok) mConfigured = want;
}

void Ims::simRemoved() {
    mConfigured = -1;
    if (mRegistered) {
        mRegistered = false;
        mModem->network->imsChanged();
    }
}

void Ims::onUrc(const std::string& line) {
    bool hide = false;
    for (const char* u : kPrivate) hide |= StartsWith(line, u);
    LOG(INFO) << "slot " << mModem->slot + 1 << " IMS: " << (hide ? line.substr(0, line.find(':') + 1) : line);
    if (StartsWith(line, "+CIREGU:")) {
        // <registered>[, <capabilities, hex>]
        auto p = atParams(line.substr(8));
        bool reg = toInt(p[0], 0) == 1;
        mCapabilities = p.size() > 1 ? toInt(p[1], 0, 16) : 0;
        if (reg != mRegistered) {
            mRegistered = reg;
            mModem->network->imsChanged();
        }
    } else if (StartsWith(line, "+CIREPI:")) {
        mVoicePs = toInt(atParams(line.substr(8))[0], -1);
    }
}

std::string Ims::state() const {
    return std::string("IMS ") + (mRegistered ? "registered" : "not registered") + ", capabilities " +
           std::to_string(mCapabilities) + ", voice over PS " +
           (mVoicePs < 0 ? "unknown" : mVoicePs ? "supported" : "not supported") + ", voice " +
           (mConfigured < 0 ? "not configured" : mConfigured ? "on" : "off");
}

}  // namespace cezanne::radio
