#define LOG_TAG "cezanne-radio"

#include "Radio.h"

#include <android-base/logging.h>
#include <android-base/strings.h>

#include <algorithm>

namespace cezanne::radio {

using ::android::base::StartsWith;
using ndk::ScopedAStatus;
using network::RegState;
using aidlr::RadioTechnology;

namespace {

// 27.007 <AcT> -> the framework's technology (13: E-UTRA with an NR leg, EN-DC)
RadioTechnology ratOf(int act, bool data) {
    switch (act) {
        case 0: return data ? RadioTechnology::GPRS : RadioTechnology::GSM;
        case 3: return RadioTechnology::EDGE;
        case 2: return RadioTechnology::UMTS;
        case 4: return RadioTechnology::HSDPA;
        case 5: return RadioTechnology::HSUPA;
        case 6: return RadioTechnology::HSPA;
        case 7: case 9: case 10: case 13: return RadioTechnology::LTE;
        case 11: case 12: return RadioTechnology::NR;
        default: return RadioTechnology::UNKNOWN;
    }
}

RegState regOf(int stat) {
    switch (stat) {
        case 1: case 6: case 9: return RegState::REG_HOME;
        case 5: case 7: case 10: return RegState::REG_ROAMING;
        case 2: return RegState::NOT_REG_MT_SEARCHING_OP;
        case 3: return RegState::REG_DENIED;
        case 4: return RegState::UNKNOWN;
        case 8: return RegState::NOT_REG_MT_NOT_SEARCHING_OP_EM;
        default: return RegState::NOT_REG_MT_NOT_SEARCHING_OP;
    }
}

int clampOr(int v, int lo, int hi) {
    return v < lo || v > hi ? kUnavailable : v;
}

network::LteSignalStrength noLte() {
    return {kUnavailable, kUnavailable, kUnavailable, kUnavailable, kUnavailable, kUnavailable,
            kUnavailable};
}

}  // namespace

RadioNetwork::Reg RadioNetwork::parseReg(const std::string& payload) {
    auto p = atParams(payload);
    Reg r;
    r.stat = p.size() > 0 ? toInt(p[0], 0) : 0;
    r.lac = p.size() > 1 ? toInt(p[1], -1, 16) : -1;
    r.ci = p.size() > 2 ? toInt(p[2], -1, 16) : -1;
    r.act = p.size() > 3 ? toInt(p[3], -1) : -1;
    r.cause = p.size() > 5 ? toInt(p[5], -1) : -1;
    return r;
}

// a query answers <n>,<stat>,...: the <n> dropped
RadioNetwork::Reg RadioNetwork::query(const char* cmd, const char* prefix) {
    std::string v = mModem->at.send(cmd, prefix).first(prefix);
    size_t comma = v.find(',');
    return parseReg(comma == std::string::npos ? "" : v.substr(comma + 1));
}

void RadioNetwork::refreshOperator() {
    std::string names[3];
    for (int f = 0; f < 3; f++) {
        mModem->at.send("AT+COPS=3," + std::to_string(f));
        auto p = atParams(mModem->at.send("AT+COPS?", "+COPS:").first("+COPS:"));
        if (p.size() > 0) mSelectionMode = toInt(p[0], 0);
        names[f] = p.size() > 2 ? p[2] : "";
    }
    mOpLong = names[0];
    mOpShort = names[1];
    mOpNumeric = names[2];
}

network::CellIdentity RadioNetwork::cellIdentity(const Reg& r) {
    network::OperatorInfo op;
    op.alphaLong = mOpLong;
    op.alphaShort = mOpShort;
    op.operatorNumeric = mOpNumeric;
    op.status = network::OperatorInfo::STATUS_CURRENT;
    std::string mcc = mOpNumeric.size() >= 5 ? mOpNumeric.substr(0, 3) : "";
    std::string mnc = mOpNumeric.size() >= 5 ? mOpNumeric.substr(3) : "";
    RadioTechnology rat = ratOf(r.act, false);
    if (!r.registered()) return network::CellIdentity::make<network::CellIdentity::noinit>(true);
    if (rat == RadioTechnology::LTE) {
        network::CellIdentityLte c;
        c.mcc = mcc;
        c.mnc = mnc;
        c.ci = r.ci >= 0 ? r.ci : kUnavailable;
        c.pci = kUnavailable;
        c.tac = r.lac >= 0 ? r.lac : kUnavailable;
        c.earfcn = kUnavailable;
        c.operatorNames = op;
        c.bandwidth = kUnavailable;
        return network::CellIdentity::make<network::CellIdentity::lte>(c);
    }
    if (rat == RadioTechnology::NR) {
        network::CellIdentityNr c;
        c.mcc = mcc;
        c.mnc = mnc;
        c.nci = r.ci >= 0 ? r.ci : INT64_MAX;
        c.pci = kUnavailable;
        c.tac = r.lac >= 0 ? r.lac : kUnavailable;
        c.nrarfcn = kUnavailable;
        c.operatorNames = op;
        return network::CellIdentity::make<network::CellIdentity::nr>(c);
    }
    if (rat == RadioTechnology::GSM || rat == RadioTechnology::GPRS || rat == RadioTechnology::EDGE) {
        network::CellIdentityGsm c;
        c.mcc = mcc;
        c.mnc = mnc;
        c.lac = r.lac >= 0 ? r.lac : kUnavailable;
        c.cid = r.ci >= 0 ? r.ci : kUnavailable;
        c.arfcn = kUnavailable;
        c.bsic = 0xff;
        c.operatorNames = op;
        return network::CellIdentity::make<network::CellIdentity::gsm>(c);
    }
    network::CellIdentityWcdma c;
    c.mcc = mcc;
    c.mnc = mnc;
    c.lac = r.lac >= 0 ? r.lac : kUnavailable;
    c.cid = r.ci >= 0 ? r.ci : kUnavailable;
    c.psc = kUnavailable;
    c.uarfcn = kUnavailable;
    c.operatorNames = op;
    return network::CellIdentity::make<network::CellIdentity::wcdma>(c);
}

network::RegStateResult RadioNetwork::regState(const Reg& r, bool data) {
    network::RegStateResult res;
    res.regState = regOf(r.stat);
    res.rat = r.registered() ? ratOf(r.act, data) : RadioTechnology::UNKNOWN;
    res.reasonForDenial = r.stat == 3 && r.cause >= 0
                                  ? static_cast<network::RegistrationFailCause>(r.cause)
                                  : network::RegistrationFailCause::NONE;
    res.cellIdentity = cellIdentity(r);
    res.registeredPlmn = r.registered() ? mOpNumeric : "";
    if (data && r.registered() && res.rat == RadioTechnology::LTE) {
        network::EutranRegistrationInfo e;
        e.lteVopsInfo = {false, false};
        e.nrIndicators.isEndcAvailable = r.act == 13;
        e.nrIndicators.isDcNrRestricted = false;
        e.nrIndicators.isNrAvailable = r.act == 13;
        e.lteAttachResultType = network::EutranRegistrationInfo::AttachResultType::COMBINED;
        res.accessTechnologySpecificInfo =
                network::AccessTechnologySpecificInfo::make<
                        network::AccessTechnologySpecificInfo::eutranInfo>(e);
    } else {
        res.accessTechnologySpecificInfo = network::AccessTechnologySpecificInfo::make<
                network::AccessTechnologySpecificInfo::noinit>(true);
    }
    return res;
}

ScopedAStatus RadioNetwork::getVoiceRegistrationState(int32_t serial) {
    mModem->post([this, serial] {
        mVoiceReg = query("AT+CREG?", "+CREG:");
        if (mVoiceReg.registered() && mOpNumeric.empty()) refreshOperator();
        if (mResponse) mResponse->getVoiceRegistrationStateResponse(ok(serial), regState(mVoiceReg, false));
    });
    return ScopedAStatus::ok();
}

// packet service: EPS (LTE / NR NSA) first, else GPRS / UMTS
ScopedAStatus RadioNetwork::getDataRegistrationState(int32_t serial) {
    mModem->post([this, serial] {
        Reg r = query("AT+CEREG?", "+CEREG:");
        if (!r.registered()) {
            Reg g = query("AT+CGREG?", "+CGREG:");
            if (g.registered() || r.stat == 0) r = g;
        }
        mDataReg = r;
        if (r.registered() && mOpNumeric.empty()) refreshOperator();
        if (mResponse) mResponse->getDataRegistrationStateResponse(ok(serial), regState(r, true));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getOperator(int32_t serial) {
    mModem->post([this, serial] {
        refreshOperator();
        if (mResponse) mResponse->getOperatorResponse(ok(serial), mOpLong, mOpShort, mOpNumeric);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getNetworkSelectionMode(int32_t serial) {
    mModem->post([this, serial] {
        auto p = atParams(mModem->at.send("AT+COPS?", "+COPS:").first("+COPS:"));
        mSelectionMode = p.size() > 0 ? toInt(p[0], 0) : 0;
        if (mResponse) mResponse->getNetworkSelectionModeResponse(ok(serial), mSelectionMode == 1);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setNetworkSelectionModeAutomatic(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+COPS=0", "", 120000);
        if (mResponse)
            mResponse->setNetworkSelectionModeAutomaticResponse(r.ok ? ok(serial)
                                                                     : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

/*
 * +ECSQ (MIUI's RIL: AT+ECSQ=1 for reports, AT+ECSQ to read): sig1, sig2,
 * rssi, rscp, ecn0, rsrq, rsrp (all in 1/4 dB), act (4096 LTE, 32768 the NR
 * leg; below: GSM / UMTS), sig3 (LTE: SNR in 1/10 dB), serving band, ...
 */
void RadioNetwork::parseEcsq(const std::string& payload) {
    auto p = atParams(payload);
    if (p.size() < 9) return;
    int rssi = toInt(p[2], 0), rscp = toInt(p[3], 0), ecno = toInt(p[4], 0);
    int rsrq = toInt(p[5], 0), rsrp = toInt(p[6], 0), act = toInt(p[7], 0), sig3 = toInt(p[8], 0);
    if (!mHaveSignal) {
        mSignal.gsm = {kUnavailable, kUnavailable, kUnavailable};
        mSignal.lte = noLte();
        mSignal.tdscdma = {kUnavailable, kUnavailable, kUnavailable};
        mSignal.wcdma = {kUnavailable, kUnavailable, kUnavailable, kUnavailable};
        mSignal.nr = {kUnavailable, kUnavailable, kUnavailable, kUnavailable, kUnavailable,
                      kUnavailable, kUnavailable, {}, kUnavailable};
        mHaveSignal = true;
    }
    int asu = rssi ? std::clamp((rssi / 4 + 113) / 2, 0, 31) : 99;
    if (act == 4096) {
        if (!rsrp) {
            mSignal.lte = noLte();
            return;
        }
        mSignal.lte = noLte();
        mSignal.lte.signalStrength = asu;
        mSignal.lte.rsrp = clampOr(-rsrp / 4, 44, 140);
        mSignal.lte.rsrq = clampOr(-rsrq / 4, 3, 20);
        mSignal.lte.rssnr = clampOr(sig3, -200, 300);
        mSignal.wcdma = {kUnavailable, kUnavailable, kUnavailable, kUnavailable};
        mSignal.gsm = {kUnavailable, kUnavailable, kUnavailable};
    } else if (act == 32768) {
        mSignal.nr.ssRsrp = rsrp ? clampOr(-rsrp / 4, 44, 140) : kUnavailable;
        mSignal.nr.ssRsrq = rsrp ? clampOr(-rsrq / 4, -20, 43) : kUnavailable;
    } else if (act >= 8 && act < 4096 && rscp) {
        mSignal.wcdma = {asu, 99, clampOr(rscp / 4 + 120, 0, 96), clampOr((ecno / 4 + 24) * 2, 0, 49)};
        mSignal.lte = noLte();
        mSignal.gsm = {kUnavailable, kUnavailable, kUnavailable};
    } else if (act > 0 && act < 8 && rssi) {
        mSignal.gsm = {asu, 99, kUnavailable};
        mSignal.lte = noLte();
        mSignal.wcdma = {kUnavailable, kUnavailable, kUnavailable, kUnavailable};
    }
}

network::SignalStrength RadioNetwork::signal() {
    if (!mHaveSignal) parseEcsq("0,0,0,0,0,0,0,0,0,0");
    return mSignal;
}

ScopedAStatus RadioNetwork::getSignalStrength(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+ECSQ", "+ECSQ:");
        for (const auto& l : r.lines) parseEcsq(l.substr(6));
        if (mResponse) mResponse->getSignalStrengthResponse(ok(serial), signal());
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getCellInfoList(int32_t serial) {
    mModem->post([this, serial] {
        std::vector<network::CellInfo> cells;
        if (mDataReg.registered() && ratOf(mDataReg.act, true) == RadioTechnology::LTE) {
            network::CellInfoLte lte;
            lte.cellIdentityLte = cellIdentity(mDataReg).get<network::CellIdentity::lte>();
            lte.signalStrengthLte = signal().lte;
            network::CellInfo c;
            c.registered = true;
            c.connectionStatus = network::CellConnectionStatus::PRIMARY_SERVING;
            c.ratSpecificInfo =
                    network::CellInfoRatSpecificInfo::make<network::CellInfoRatSpecificInfo::lte>(lte);
            cells.push_back(c);
        }
        if (mResponse) mResponse->getCellInfoListResponse(ok(serial), cells);
    });
    return ScopedAStatus::ok();
}

void RadioNetwork::onUrc(const std::string& line) {
    if (StartsWith(line, "+ECSQ:")) {
        parseEcsq(line.substr(6));
        if (mIndication) mIndication->currentSignalStrength(kUnsol, signal());
        return;
    }
    if (StartsWith(line, "+CREG:")) mVoiceReg = parseReg(line.substr(6));
    else if (StartsWith(line, "+CEREG:")) mDataReg = parseReg(line.substr(7));
    else if (StartsWith(line, "+CGREG:") && !onLte()) mDataReg = parseReg(line.substr(7));
    if (mVoiceReg.registered() || mDataReg.registered()) refreshOperator();
    else mOpLong = mOpShort = mOpNumeric = "";
    // the SMS setup fails while the stack is off the air (a boot): again once registered
    if (mVoiceReg.stat == 1 || mVoiceReg.stat == 5) mModem->messaging->simReady();
    // the report itself without its location fields (stat, AcT, cause type, reject cause)
    auto f = atParams(line.substr(line.find(':') + 1));
    LOG(INFO) << "slot " << mModem->slot + 1 << " registration: CS " << mVoiceReg.stat << " PS "
              << mDataReg.stat << " act " << mDataReg.act << " " << mOpNumeric << " ["
              << line.substr(0, line.find(':')) << " " << (f.size() > 0 ? f[0] : "") << " act "
              << (f.size() > 3 ? f[3] : "-") << " cause " << (f.size() > 4 ? f[4] : "-") << ","
              << (f.size() > 5 ? f[5] : "-") << "]";
    if (mIndication) mIndication->networkStateChanged(kUnsol);
}

ScopedAStatus RadioNetwork::getAllowedNetworkTypesBitmap(int32_t serial) {
    using F = aidlr::RadioAccessFamily;
    if (!mAllowedTypes)
        mAllowedTypes = static_cast<int>(F::GSM) | static_cast<int>(F::GPRS) |
                        static_cast<int>(F::EDGE) | static_cast<int>(F::UMTS) |
                        static_cast<int>(F::HSDPA) | static_cast<int>(F::HSUPA) |
                        static_cast<int>(F::HSPA) | static_cast<int>(F::HSPAP) |
                        static_cast<int>(F::LTE) | static_cast<int>(F::NR);
    if (mResponse) mResponse->getAllowedNetworkTypesBitmapResponse(ok(serial), mAllowedTypes);
    return ScopedAStatus::ok();
}

// kept, not applied yet: the MD stays on its own preference (all RATs)
ScopedAStatus RadioNetwork::setAllowedNetworkTypesBitmap(int32_t serial, int32_t bitmap) {
    mAllowedTypes = bitmap;
    if (mResponse) mResponse->setAllowedNetworkTypesBitmapResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getBarringInfo(int32_t serial) {
    mModem->post([this, serial] {
        if (mResponse) mResponse->getBarringInfoResponse(ok(serial), cellIdentity(mDataReg), {});
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getImsRegistrationState(int32_t serial) {
    mModem->post([this, serial] {
        if (mResponse)
            mResponse->getImsRegistrationStateResponse(ok(serial), mModem->ims.registered(),
                                                       aidlr::RadioTechnologyFamily::THREE_GPP);
    });
    return ScopedAStatus::ok();
}

void RadioNetwork::imsChanged() {
    LOG(INFO) << "slot " << mModem->slot + 1 << ": " << mModem->ims.state();
    if (mIndication) mIndication->imsNetworkStateChanged(kUnsol);
}

std::string RadioNetwork::state() const {
    return "voice stat " + std::to_string(mVoiceReg.stat) + " act " + std::to_string(mVoiceReg.act) +
           ", data stat " + std::to_string(mDataReg.stat) + " act " + std::to_string(mDataReg.act) +
           ", operator " + mOpNumeric;
}

ScopedAStatus RadioNetwork::getSystemSelectionChannels(int32_t serial) {
    if (mResponse) mResponse->getSystemSelectionChannelsResponse(ok(serial), {});
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSystemSelectionChannels(
        int32_t serial, bool, const std::vector<network::RadioAccessSpecifier>&) {
    if (mResponse) mResponse->setSystemSelectionChannelsResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::getUsageSetting(int32_t serial) {
    if (mResponse) mResponse->getUsageSettingResponse(ok(serial), network::UsageSetting::VOICE_CENTRIC);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setUsageSetting(int32_t serial, network::UsageSetting) {
    if (mResponse) mResponse->setUsageSettingResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setCellInfoListRate(int32_t serial, int32_t) {
    if (mResponse) mResponse->setCellInfoListRateResponse(ok(serial));
    return ScopedAStatus::ok();
}

// The framework drops SIGNAL_STRENGTH from the filter while nothing shows the
// bars (screen off, not charging): the MD's +ECSQ reports off, as MIUI's RIL
// does at screen off (AT+ECSQ=0; back on: AT+ECSQ=1 and a read). They come
// every second or two and each one woke the system from suspend: a wake-up
// every 5 s all night.
ScopedAStatus RadioNetwork::setIndicationFilter(int32_t serial, int32_t filter) {
    const bool reports = filter & 1;  // network::IndicationFilter::SIGNAL_STRENGTH
    mModem->post([this, serial, reports] {
        if (reports != mSignalReports) {
            AtResponse r = mModem->at.send(reports ? "AT+ECSQ=1" : "AT+ECSQ=0");
            if (r.ok) mSignalReports = reports;
            LOG(INFO) << "slot " << mModem->slot + 1 << ": signal reports "
                      << (reports ? "on" : "off") << (r.ok ? "" : " failed");
            if (reports && r.ok) {
                AtResponse q = mModem->at.send("AT+ECSQ", "+ECSQ:");
                for (const auto& l : q.lines) parseEcsq(l.substr(6));
                if (mIndication) mIndication->currentSignalStrength(kUnsol, signal());
            }
        }
        if (mResponse) mResponse->setIndicationFilterResponse(ok(serial));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setLinkCapacityReportingCriteria(int32_t serial, int32_t, int32_t,
                                                             int32_t, const std::vector<int32_t>&,
                                                             const std::vector<int32_t>&,
                                                             aidlr::AccessNetwork) {
    if (mResponse) mResponse->setLinkCapacityReportingCriteriaResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setLocationUpdates(int32_t serial, bool) {
    if (mResponse) mResponse->setLocationUpdatesResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSignalStrengthReportingCriteria(
        int32_t serial, const std::vector<network::SignalThresholdInfo>&) {
    if (mResponse) mResponse->setSignalStrengthReportingCriteriaResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioNetwork::setSuppServiceNotifications(int32_t serial, bool) {
    if (mResponse) mResponse->setSuppServiceNotificationsResponse(ok(serial));
    return ScopedAStatus::ok();
}

}  // namespace cezanne::radio
