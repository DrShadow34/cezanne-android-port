#define LOG_TAG "cezanne-radio"

#include "Radio.h"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <android/binder_ibinder.h>

#include <future>

namespace cezanne::radio {

using ndk::ScopedAStatus;

// ---- IRadioConfig: two slots (DSDS), one logical modem each

std::vector<config::SimSlotStatus> RadioConfig::slots() {
    std::vector<config::SimSlotStatus> out;
    for (int i = 0; i < Radio::kSlots; i++) {
        Modem* m = mRadio->slots[i].get();
        std::lock_guard<std::mutex> lock(m->stateLock);
        config::SimSlotStatus s;
        s.cardState = m->simState == SimState::ABSENT ? sim::CardStatus::STATE_ABSENT
                      : m->simState == SimState::ERROR ? sim::CardStatus::STATE_ERROR
                      : m->simState == SimState::UNKNOWN ? sim::CardStatus::STATE_ABSENT
                                                         : sim::CardStatus::STATE_PRESENT;
        config::SimPortInfo p;
        p.iccId = m->iccid;
        p.logicalSlotId = i;
        p.portActive = true;
        s.portInfo.push_back(p);
        out.push_back(s);
    }
    return out;
}

ScopedAStatus RadioConfig::getHalDeviceCapabilities(int32_t serial) {
    // no secondary link capacity, NR DC control, throttling, slicing or
    // physical channel configs
    if (mResponse) mResponse->getHalDeviceCapabilitiesResponse(ok(serial), true);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::getNumOfLiveModems(int32_t serial) {
    if (mResponse) mResponse->getNumOfLiveModemsResponse(ok(serial), Radio::kSlots);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::getPhoneCapability(int32_t serial) {
    config::PhoneCapability c;
    c.maxActiveData = 1;
    c.maxActiveInternetData = 1;
    c.isInternetLingeringSupported = false;
    c.logicalModemIds = {0, 1};
    c.maxActiveVoice = 1;
    if (mResponse) mResponse->getPhoneCapabilityResponse(ok(serial), c);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::getSimSlotsStatus(int32_t serial) {
    if (mResponse) mResponse->getSimSlotsStatusResponse(ok(serial), slots());
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::setNumOfLiveModems(int32_t serial, int8_t) {
    if (mResponse) mResponse->setNumOfLiveModemsResponse(ok(serial));
    return ScopedAStatus::ok();
}

// the slot the framework puts internet data on (its data allowed comes with setDataAllowed)
ScopedAStatus RadioConfig::setPreferredDataModem(int32_t serial, int8_t modemId) {
    if (modemId >= 0 && modemId < Radio::kSlots) mRadio->dataSlot = modemId;
    LOG(INFO) << "data on slot " << modemId + 1;
    if (mResponse) mResponse->setPreferredDataModemResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioConfig::setSimSlotsMapping(int32_t serial,
                                              const std::vector<config::SlotPortMapping>&) {
    if (mResponse) mResponse->setSimSlotsMappingResponse(ok(serial));
    return ScopedAStatus::ok();
}

void RadioConfig::simSlotsChanged() {
    if (mIndication) mIndication->simSlotsStatusChanged(kUnsol, slots());
}

// ---- IRadioModem

ScopedAStatus RadioModem::setResponseFunctions(
        const std::shared_ptr<modemns::IRadioModemResponse>& response,
        const std::shared_ptr<modemns::IRadioModemIndication>& indication) {
    RadioModemBase::setResponseFunctions(response, indication);
    mModem->post([this] {
        if (mModem->available) connected();
    });
    return ScopedAStatus::ok();
}

void RadioModem::connected() {
    if (!mIndication) return;
    mIndication->rilConnected(kUnsol);
    mIndication->radioStateChanged(kUnsol, mModem->radioState);
}

void RadioModem::setRadioState(modemns::RadioState s) {
    mModem->radioState = s;
    if (mIndication) mIndication->radioStateChanged(kUnsol, s);
}

ScopedAStatus RadioModem::enableModem(int32_t serial, bool) {
    if (mResponse) mResponse->enableModemResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getModemStackStatus(int32_t serial) {
    if (mResponse) mResponse->getModemStackStatusResponse(ok(serial), true);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getBasebandVersion(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+CGMR", "*");
        std::string v;
        for (const auto& l : r.lines)
            if (v.empty() && !l.empty() && l[0] != '+') v = l;
        if (v.empty()) v = r.first("+CGMR:");
        // the version without its build date: the framework joins both slots' into one
        // system property (91 bytes at most; the full answer twice crashed com.android.phone)
        v = ::android::base::Trim(v.substr(0, v.find(',')));
        if (mResponse)
            mResponse->getBasebandVersionResponse(r.ok ? ok(serial) : fail(serial, atError(r)), v);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getImei(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+CGSN", "", 15000, true);
        modemns::ImeiInfo info;
        info.type = modemns::ImeiInfo::ImeiType::PRIMARY;
        info.imei = r.lines.empty() ? "" : r.lines[0];
        info.svn = "";
        if (mResponse)
            mResponse->getImeiResponse(r.ok ? ok(serial) : fail(serial, atError(r)), info);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::getRadioCapability(int32_t serial) {
    using F = aidlr::RadioAccessFamily;
    modemns::RadioCapability c;
    c.session = 0;
    c.phase = modemns::RadioCapability::PHASE_CONFIGURED;
    c.raf = static_cast<int>(F::GSM) | static_cast<int>(F::GPRS) | static_cast<int>(F::EDGE) |
            static_cast<int>(F::UMTS) | static_cast<int>(F::HSDPA) | static_cast<int>(F::HSUPA) |
            static_cast<int>(F::HSPA) | static_cast<int>(F::HSPAP) | static_cast<int>(F::LTE) |
            static_cast<int>(F::NR);
    c.logicalModemUuid = "modem0";
    c.status = modemns::RadioCapability::STATUS_NONE;
    if (mResponse) mResponse->getRadioCapabilityResponse(ok(serial), c);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::requestShutdown(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->radio->setPower(mModem->slot, false);
        if (r.ok) setRadioState(modemns::RadioState::OFF);
        if (mResponse)
            mResponse->requestShutdownResponse(r.ok ? ok(serial) : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioModem::sendDeviceState(int32_t serial, modemns::DeviceStateType, bool) {
    if (mResponse) mResponse->sendDeviceStateResponse(ok(serial));
    return ScopedAStatus::ok();
}

// radio on / off as MIUI's RIL does it (EFUN: a bitmask of the SIMs' stacks, Radio)
ScopedAStatus RadioModem::setRadioPower(int32_t serial, bool powerOn, bool, bool) {
    mModem->post([this, serial, powerOn] {
        if (!mModem->available) {
            if (mResponse)
                mResponse->setRadioPowerResponse(fail(serial, RadioError::RADIO_NOT_AVAILABLE));
            return;
        }
        AtResponse r = mModem->radio->setPower(mModem->slot, powerOn);
        if (r.ok) setRadioState(powerOn ? modemns::RadioState::ON : modemns::RadioState::OFF);
        if (r.ok && !powerOn) mModem->data->radioOff();

        if (mResponse)
            mResponse->setRadioPowerResponse(r.ok ? ok(serial) : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

binder_status_t RadioModem::dump(int fd, const char** args, uint32_t numArgs) {
    uid_t uid = AIBinder_getCallingUid();
    std::string cmd = numArgs > 0 ? args[0] : "";
    if (cmd == "at" || cmd == "volte" || cmd == "links") {
        if ((uid != 0 && uid != 2000) || !::android::base::GetBoolProperty("ro.debuggable", false)) {
            dprintf(fd, "not allowed\n");
            return STATUS_OK;
        }
    }
    // everything on the worker thread, as the requests: its state is not locked
    auto done = std::make_shared<std::promise<std::string>>();
    std::future<std::string> result = done->get_future();
    if (cmd == "at" && numArgs > 1) {
        std::string at = args[1], prefix = numArgs > 2 ? args[2] : "*";
        int ms = numArgs > 3 ? atoi(args[3]) : 30000;
        mModem->post([this, done, at, prefix, ms] {
            AtResponse r = mModem->at.send(at, prefix, ms);
            std::string out;
            for (const auto& l : r.lines) out += l + "\n";
            done->set_value(out + (r.timeout ? "(no answer)" : r.final) + "\n");
        });
    } else if (cmd == "links") {
        mModem->post([this, done] { done->set_value(mModem->data->linkTest()); });
    } else if (cmd == "volte") {
        mModem->post([this, done] {
            mModem->ims.simReady();
            done->set_value(mModem->ims.state() + "\n");
        });
    } else {
        mModem->post([this, done] {
            std::string out = "slot " + std::to_string(mModem->slot + 1) + ": radio " +
                              (mModem->radioState == modemns::RadioState::ON ? "on" : "off") + "\n  " +
                              mModem->network->state() + "\n  " + mModem->ims.state() + "\n" +
                              mModem->data->state();
            done->set_value(out);
        });
    }
    if (result.wait_for(std::chrono::seconds(90)) != std::future_status::ready) {
        dprintf(fd, "the slot's worker is busy\n");
        return STATUS_OK;
    }
    dprintf(fd, "%s", result.get().c_str());
    if (cmd.empty() || cmd == "urc") {
        // the reports may name the subscriber: only for root / shell
        if (uid == 0 || uid == 2000)
            for (const auto& l : mModem->remembered()) dprintf(fd, "  %s\n", l.c_str());
    }
    return STATUS_OK;
}

}  // namespace cezanne::radio
