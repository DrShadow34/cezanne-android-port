#define LOG_TAG "cezanne-radio"

#include "Radio.h"

#include <android-base/logging.h>
#include <android-base/strings.h>

namespace cezanne::radio {

using ::android::base::StartsWith;
using ndk::ScopedAStatus;

namespace {

// a +CUSD string: UCS2 as hex when the DCS says so (else the MD gives text)
std::string ussdText(const std::string& s, int dcs) {
    bool ucs2 = dcs == 72 || (dcs >= 0 && (dcs & 0xcc) == 0x48);
    if (!ucs2 || s.size() % 4 || s.find_first_not_of("0123456789ABCDEFabcdef") != std::string::npos)
        return s;
    std::string out;
    for (size_t i = 0; i < s.size(); i += 4) {
        unsigned c = static_cast<unsigned>(toInt(s.substr(i, 4), 0, 16));
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xc0 | c >> 6);
            out += static_cast<char>(0x80 | (c & 0x3f));
        } else {
            out += static_cast<char>(0xe0 | c >> 12);
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (c & 0x3f));
        }
    }
    return out;
}

}  // namespace

// MIUI's RIL call setup (same syntax): no auto answer, CLIP / COLP / CNAP,
// call waiting, supplementary service notes, USSD, every +ECPI event
void RadioVoice::init() {
    for (const char* c : {"AT+CMOD=0", "AT+CSSN=1,1", "ATS0=0", "AT+COLP=1", "AT+CCWA=1",
                          "AT+CUSD=1", "AT+CMUT=0", "AT+CLIP=1", "AT+ECPI=4294967295",
                          "AT+CNAP=1"})
        mModem->at.send(c);
}

bool RadioVoice::isUrc(const std::string& l) {
    return l == "RING" || l == "NO CARRIER" || l == "BUSY" || l == "NO ANSWER" ||
           StartsWith(l, "+CRING:") || StartsWith(l, "+CLIP:") || StartsWith(l, "+ECPI:") ||
           StartsWith(l, "+CCWA:") || StartsWith(l, "+COLP:") || StartsWith(l, "+CUSD:") ||
           StartsWith(l, "+CSSI:") || StartsWith(l, "+CSSU:") || StartsWith(l, "+CNAP:");
}

void RadioVoice::onUrc(const std::string& line) {
    if (StartsWith(line, "+CUSD:")) {
        auto p = atParams(line.substr(6));
        int m = p.empty() ? 2 : toInt(p[0], 2);
        std::string text = p.size() > 1 ? ussdText(p[1], p.size() > 2 ? toInt(p[2], -1) : -1) : "";
        LOG(INFO) << "USSD mode " << m;
        if (mIndication)
            mIndication->onUssd(kUnsol, static_cast<voice::UssdModeType>(std::clamp(m, 0, 5)), text);
        return;
    }
    if (StartsWith(line, "+ECPI:")) {
        auto p = atParams(line.substr(6));
        LOG(INFO) << "call " << (p.size() > 0 ? p[0] : "?") << ": event "
                  << (p.size() > 1 ? p[1] : "?");
        // 6: connected (MIUI's call log), the mute state on the new call
        if (p.size() > 1 && p[1] == "6" && mMuted) mModem->at.send("AT+CMUT=1");
    } else if (line == "RING" || StartsWith(line, "+CRING:")) {
        if (mIndication) mIndication->callRing(kUnsol, true, {});
    }
    if (mIndication) mIndication->callStateChanged(kUnsol);
}

void RadioVoice::simple(int32_t serial, const std::string& cmd,
                        std::function<void(const RadioResponseInfo&)> respond, int timeoutMs) {
    mModem->post([this, serial, cmd, respond, timeoutMs] {
        AtResponse r = mModem->at.send(cmd, "", timeoutMs);
        if (!r.ok) LOG(WARNING) << cmd << ": " << (r.timeout ? "timeout" : r.final);
        if (mResponse) respond(r.ok ? ok(serial) : fail(serial, atError(r)));
    });
}

// +CLCC: <id>, <dir>, <stat>, <mode>, <mpty>[, <number>, <type>[, <alpha>]]
ScopedAStatus RadioVoice::getCurrentCalls(int32_t serial) {
    mModem->post([this, serial] {
        // a stack that is off the air does not answer AT+CLCC at all (15 s on its channel)
        AtResponse r;
        r.ok = true;
        if (mModem->radioState == aidlr::modem::RadioState::ON)
            r = mModem->at.send("AT+CLCC", "+CLCC:");
        std::vector<voice::Call> calls;
        for (const auto& l : r.lines) {
            auto p = atParams(l.substr(6));
            if (p.size() < 5) continue;
            voice::Call c;
            c.index = toInt(p[0], 0);
            c.isMT = toInt(p[1], 0) == 1;
            c.state = std::clamp(toInt(p[2], 0), 0, 5);
            // mode 20: a voice call over IMS (MIUI's RIL takes 20 and up as IMS / Wi-Fi calls)
            int mode = toInt(p[3], 0);
            c.isVoice = mode == 0 || mode == 20;
            if (mode >= 20) LOG(INFO) << "call " << c.index << " over IMS (mode " << mode << ")";
            c.isMpty = toInt(p[4], 0) == 1;
            c.number = p.size() > 5 ? p[5] : "";
            c.toa = p.size() > 6 ? toInt(p[6], 129) : 129;
            c.name = p.size() > 7 ? p[7] : "";
            c.numberPresentation = c.number.empty() && c.isMT ? voice::Call::PRESENTATION_RESTRICTED
                                                              : voice::Call::PRESENTATION_ALLOWED;
            c.namePresentation = voice::Call::PRESENTATION_ALLOWED;
            c.als = 0;
            c.isVoicePrivacy = false;
            calls.push_back(c);
        }
        if (mResponse)
            mResponse->getCurrentCallsResponse(r.ok ? ok(serial) : fail(serial, atError(r)), calls);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::dial(int32_t serial, const voice::Dial& d) {
    std::string cmd = "ATD" + d.address;
    if (d.clir == voice::Dial::CLIR_INVOCATION) cmd += "I";
    else if (d.clir == voice::Dial::CLIR_SUPPRESSION) cmd += "i";
    LOG(INFO) << "dial";
    simple(serial, cmd + ";", [this](const RadioResponseInfo& i) { mResponse->dialResponse(i); }, 60000);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::emergencyDial(int32_t serial, const voice::Dial& d, int32_t,
                                        const std::vector<std::string>&, voice::EmergencyCallRouting,
                                        bool, bool) {
    LOG(INFO) << "emergency dial";
    simple(serial, "ATD" + d.address + ";",
           [this](const RadioResponseInfo& i) { mResponse->emergencyDialResponse(i); }, 60000);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::acceptCall(int32_t serial) {
    simple(serial, "ATA", [this](const RadioResponseInfo& i) { mResponse->acceptCallResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::rejectCall(int32_t serial) {
    simple(serial, "AT+CHLD=0", [this](const RadioResponseInfo& i) { mResponse->rejectCallResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::hangup(int32_t serial, int32_t index) {
    simple(serial, "AT+CHLD=1" + std::to_string(index),
           [this](const RadioResponseInfo& i) { mResponse->hangupConnectionResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::hangupWaitingOrBackground(int32_t serial) {
    simple(serial, "AT+CHLD=0",
           [this](const RadioResponseInfo& i) { mResponse->hangupWaitingOrBackgroundResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::hangupForegroundResumeBackground(int32_t serial) {
    simple(serial, "AT+CHLD=1", [this](const RadioResponseInfo& i) {
        mResponse->hangupForegroundResumeBackgroundResponse(i);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::switchWaitingOrHoldingAndActive(int32_t serial) {
    simple(serial, "AT+CHLD=2", [this](const RadioResponseInfo& i) {
        mResponse->switchWaitingOrHoldingAndActiveResponse(i);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::conference(int32_t serial) {
    simple(serial, "AT+CHLD=3", [this](const RadioResponseInfo& i) { mResponse->conferenceResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::explicitCallTransfer(int32_t serial) {
    simple(serial, "AT+CHLD=4",
           [this](const RadioResponseInfo& i) { mResponse->explicitCallTransferResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::separateConnection(int32_t serial, int32_t index) {
    simple(serial, "AT+CHLD=2" + std::to_string(index),
           [this](const RadioResponseInfo& i) { mResponse->separateConnectionResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::sendDtmf(int32_t serial, const std::string& s) {
    mModem->post([this, serial, s] {
        AtResponse r;
        r.ok = true;
        for (char c : s) {
            r = mModem->at.send(std::string("AT+VTS=") + c);
            if (!r.ok) break;
        }
        if (mResponse) mResponse->sendDtmfResponse(r.ok ? ok(serial) : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

// a tone per key press (VTS: its standard duration), nothing to stop
ScopedAStatus RadioVoice::startDtmf(int32_t serial, const std::string& s) {
    simple(serial, "AT+VTS=" + s.substr(0, 1),
           [this](const RadioResponseInfo& i) { mResponse->startDtmfResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::stopDtmf(int32_t serial) {
    if (mResponse) mResponse->stopDtmfResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::getLastCallFailCause(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+CEER", "+CEER:");
        std::string v = r.first("+CEER:");
        voice::LastCallFailCauseInfo info;
        size_t d = v.find_first_of("0123456789");
        int cause = d == std::string::npos ? -1 : atoi(v.c_str() + d);
        info.causeCode = cause > 0 && cause < 256 ? static_cast<voice::LastCallFailCause>(cause)
                                                  : voice::LastCallFailCause::NORMAL;
        info.vendorCause = v;
        if (mResponse) mResponse->getLastCallFailCauseResponse(ok(serial), info);
    });
    return ScopedAStatus::ok();
}

// kept, and applied while a call is up (the MD refuses +CMUT without one)
ScopedAStatus RadioVoice::setMute(int32_t serial, bool enable) {
    mModem->post([this, serial, enable] {
        mMuted = enable;
        mModem->at.send(enable ? "AT+CMUT=1" : "AT+CMUT=0");
        if (mResponse) mResponse->setMuteResponse(ok(serial));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::getMute(int32_t serial) {
    if (mResponse) mResponse->getMuteResponse(ok(serial), mMuted);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::getClir(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+CLIR?", "+CLIR:", 30000);
        auto p = atParams(r.first("+CLIR:"));
        if (mResponse)
            mResponse->getClirResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                       p.size() > 0 ? toInt(p[0], 0) : 0,
                                       p.size() > 1 ? toInt(p[1], 2) : 2);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::setClir(int32_t serial, int32_t status) {
    simple(serial, "AT+CLIR=" + std::to_string(status),
           [this](const RadioResponseInfo& i) { mResponse->setClirResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::getClip(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+CLIP?", "+CLIP:", 30000);
        auto p = atParams(r.first("+CLIP:"));
        int m = p.size() > 1 ? toInt(p[1], 2) : 2;
        if (mResponse)
            mResponse->getClipResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                       m == 1 ? voice::ClipStatus::CLIP_PROVISIONED
                                       : m == 0 ? voice::ClipStatus::CLIP_UNPROVISIONED
                                                : voice::ClipStatus::UNKNOWN);
    });
    return ScopedAStatus::ok();
}

// +CCWA: <status>, <class>, one line per class
ScopedAStatus RadioVoice::getCallWaiting(int32_t serial, int32_t serviceClass) {
    mModem->post([this, serial, serviceClass] {
        std::string cmd = "AT+CCWA=1,2";
        if (serviceClass > 0) cmd += "," + std::to_string(serviceClass);
        AtResponse r = mModem->at.send(cmd, "+CCWA:", 30000);
        bool enabled = false;
        int classes = 0;
        for (const auto& l : r.lines) {
            auto p = atParams(l.substr(6));
            if (p.size() > 0 && toInt(p[0], 0) == 1) {
                enabled = true;
                classes |= p.size() > 1 ? toInt(p[1], 0) : 0;
            }
        }
        if (mResponse)
            mResponse->getCallWaitingResponse(r.ok ? ok(serial) : fail(serial, atError(r)), enabled,
                                              classes);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::setCallWaiting(int32_t serial, bool enable, int32_t serviceClass) {
    std::string cmd = std::string("AT+CCWA=1,") + (enable ? "1" : "0");
    if (serviceClass > 0) cmd += "," + std::to_string(serviceClass);
    simple(serial, cmd, [this](const RadioResponseInfo& i) { mResponse->setCallWaitingResponse(i); });
    return ScopedAStatus::ok();
}

// the answer comes as +CUSD (onUssd)
ScopedAStatus RadioVoice::sendUssd(int32_t serial, const std::string& ussd) {
    LOG(INFO) << "USSD request";
    simple(serial, "AT+CUSD=1," + quote(ussd) + ",15",
           [this](const RadioResponseInfo& i) { mResponse->sendUssdResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::cancelPendingUssd(int32_t serial) {
    simple(serial, "AT+CUSD=2", [this](const RadioResponseInfo& i) { mResponse->cancelPendingUssdResponse(i); });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::exitEmergencyCallbackMode(int32_t serial) {
    if (mResponse) mResponse->exitEmergencyCallbackModeResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::getTtyMode(int32_t serial) {
    if (mResponse) mResponse->getTtyModeResponse(ok(serial), voice::TtyMode::OFF);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioVoice::setTtyMode(int32_t serial, voice::TtyMode) {
    if (mResponse) mResponse->setTtyModeResponse(ok(serial));
    return ScopedAStatus::ok();
}

// a call the SIM toolkit asks for, confirmed by the user (MIUI's RIL: AT+STKCALL=<0 yes | 1 no>)
ScopedAStatus RadioVoice::handleStkCallSetupRequestFromSim(int32_t serial, bool accept) {
    mModem->post([this, serial, accept] {
        AtResponse r = mModem->at.send(accept ? "AT+STKCALL=0" : "AT+STKCALL=1", "", 30000);
        if (mResponse)
            mResponse->handleStkCallSetupRequestFromSimResponse(
                    r.ok ? ok(serial) : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

}  // namespace cezanne::radio
