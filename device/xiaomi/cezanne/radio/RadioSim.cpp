#define LOG_TAG "cezanne-radio"

#include "Radio.h"

#include <android-base/logging.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>

namespace cezanne::radio {

using ::android::base::StartsWith;
using ::android::base::StringPrintf;
using ndk::ScopedAStatus;

namespace {

int hexByte(const std::string& h, size_t i) {
    return i + 2 <= h.size() ? toInt(h.substr(i, 2), -1, 16) : -1;
}

/*
 * A USIM's GET RESPONSE is an FCP template (62 ...); the framework's
 * IccFileHandler reads the 2G layout: size at 2-3, file id at 4-5, type at 6
 * (4 = EF), structure at 13 (0 transparent, 1 linear fixed, 3 cyclic),
 * record length at 14
 */
std::string usimToSim(const std::string& fcp) {
    if (hexByte(fcp, 0) != 0x62) return fcp;
    int desc = -1, recLen = 0, nRec = 0, fid = 0, size = 0;
    size_t end = 4 + 2 * hexByte(fcp, 2);
    for (size_t i = 4; i + 4 <= std::min(end, fcp.size());) {
        int tag = hexByte(fcp, i), len = hexByte(fcp, i + 2);
        size_t v = i + 4;
        if (len < 0) break;
        if (tag == 0x82 && len >= 2) {
            desc = hexByte(fcp, v);
            if (len >= 5) {
                recLen = hexByte(fcp, v + 4) << 8 | hexByte(fcp, v + 6);
                nRec = hexByte(fcp, v + 8);
            }
        } else if (tag == 0x83 && len == 2) {
            fid = hexByte(fcp, v) << 8 | hexByte(fcp, v + 2);
        } else if (tag == 0x80 && len >= 2) {
            size = hexByte(fcp, v) << 8 | hexByte(fcp, v + 2);
        }
        i = v + 2 * len;
    }
    if (desc < 0) return fcp;
    int structure = (desc & 0x07) == 0x01 ? 0 : (desc & 0x07) == 0x02 ? 1 : (desc & 0x07) == 0x06 ? 3 : 0;
    bool df = (desc & 0x38) == 0x38;
    if (structure != 0 && recLen) size = recLen * nRec;
    // RFU, size, file id, type, RFU, access conditions x3, status, 2 more bytes:
    // structure, record length
    return StringPrintf("0000%04X%04X%02X0000000001020%01X%02X", size & 0xffff, fid & 0xffff,
                        df ? 0x02 : 0x04, structure, recLen & 0xff);
}

// EF_ICCID: BCD, digits swapped in each byte, F padding
std::string iccidFromBcd(const std::string& h) {
    std::string out;
    for (size_t i = 0; i + 1 < h.size(); i += 2) {
        for (char c : {h[i + 1], h[i]}) {
            if (c == 'F' || c == 'f') return out;
            out += c;
        }
    }
    return out;
}

std::string crsmPayload(const AtResponse& r, int* sw1, int* sw2) {
    auto p = atParams(r.first("+CRSM:"));
    *sw1 = p.size() > 0 ? toInt(p[0], 0) : 0;
    *sw2 = p.size() > 1 ? toInt(p[1], 0) : 0;
    return p.size() > 2 ? ::android::base::Trim(p[2]) : "";
}

}  // namespace

SimState RadioSim::poll() {
    AtResponse r = mModem->at.send("AT+CPIN?", "+CPIN:");
    SimState s;
    std::string v = r.first("+CPIN:");
    if (r.ok) {
        s = v == "READY" ? SimState::READY
            : v == "SIM PIN" ? SimState::PIN
            : v == "SIM PUK" ? SimState::PUK
            : StartsWith(v, "PH-") ? SimState::NETWORK_LOCKED
                                   : SimState::UNKNOWN;
    } else if (r.cmeError == 10) {
        s = SimState::ABSENT;
    } else if (r.cmeError == 13) {
        s = SimState::ERROR;
    } else {
        s = SimState::BUSY;  // 14, or plain ERROR while the radio is off
    }
    if (s == SimState::READY && mModem->aid.empty()) {
        int sw1, sw2;
        std::string id = crsmPayload(mModem->at.send("AT+CRSM=176,12258,0,0,10,,\"3F00\"", "+CRSM:"),
                                     &sw1, &sw2);
        if (sw1 == 0x90) {
            std::lock_guard<std::mutex> lock(mModem->stateLock);
            mModem->iccid = iccidFromBcd(id);
        }
        // EF_DIR, first record: 61 L 4F l <AID> [50 l <label>]
        std::string info = usimToSim(
                crsmPayload(mModem->at.send("AT+CRSM=192,12032,0,0,0,,\"3F00\"", "+CRSM:"), &sw1, &sw2));
        int recLen = sw1 == 0x90 ? hexByte(info, 28) : -1;
        std::string rec;
        if (recLen > 0)
            rec = crsmPayload(mModem->at.send(StringPrintf("AT+CRSM=178,12032,1,4,%d,,\"3F00\"", recLen),
                                              "+CRSM:"),
                              &sw1, &sw2);
        if (sw1 == 0x90 && hexByte(rec, 0) == 0x61) {
            for (size_t i = 4; i + 4 <= rec.size();) {
                int tag = hexByte(rec, i), len = hexByte(rec, i + 2);
                if (len <= 0) break;
                std::string val = rec.substr(i + 4, 2 * len);
                if (tag == 0x4f) mModem->aid = val;
                if (tag == 0x50) {
                    std::string label;
                    for (size_t k = 0; k + 1 < val.size(); k += 2) {
                        int c = hexByte(val, k);
                        if (c >= 0x20 && c < 0x7f) label += static_cast<char>(c);
                    }
                    mModem->appLabel = label;
                }
                i += 4 + 2 * len;
            }
        }
        LOG(INFO) << "slot " << mModem->slot + 1 << ": SIM ready, app " << (mModem->aid.empty() ? "?" : mModem->aid.substr(0, 14))
                  << " " << mModem->appLabel;
    }
    std::lock_guard<std::mutex> lock(mModem->stateLock);
    if (s == SimState::ABSENT) {
        mModem->iccid.clear();
        mModem->aid.clear();
        mModem->appLabel.clear();
    }
    mModem->simState = s;
    return s;
}

void RadioSim::stateChanged() {
    SimState before = mModem->simState;
    poll();
    if (mModem->simState == SimState::READY) {
        mModem->messaging->simReady();
        mModem->ims.simReady();
    }
    if (mModem->simState == SimState::ABSENT) {
        mModem->messaging->simRemoved();
        mModem->ims.simRemoved();
    }
    if (mIndication) mIndication->simStatusChanged(kUnsol);
    if (before != mModem->simState) mModem->radio->cardsChanged();
    if (before != mModem->simState && mModem->config) mModem->config->simSlotsChanged();
}

// the MD watches the card itself (hot swap: +ESIMS 0,11 out, 1,12 in, 1,29 ready)
void RadioSim::onUrc(const std::string& line) {
    LOG(INFO) << "slot " << mModem->slot + 1 << " SIM: " << line.substr(0, line.find(':') + 6);
    stateChanged();
}

sim::CardStatus RadioSim::cardStatus() {
    sim::CardStatus c;
    SimState s = mModem->simState;
    c.cardState = s == SimState::ABSENT ? sim::CardStatus::STATE_ABSENT
                  : s == SimState::ERROR ? sim::CardStatus::STATE_ERROR
                                         : sim::CardStatus::STATE_PRESENT;
    c.universalPinState = sim::PinState::UNKNOWN;
    c.gsmUmtsSubscriptionAppIndex = -1;
    c.cdmaSubscriptionAppIndex = -1;
    c.imsSubscriptionAppIndex = -1;
    c.iccid = mModem->iccid;
    c.slotMap.physicalSlotId = mModem->slot;
    c.slotMap.portId = 0;
    if (c.cardState == sim::CardStatus::STATE_PRESENT) {
        sim::AppStatus a;
        a.appType = StartsWith(mModem->aid, "A0000000871002") || mModem->aid.empty()
                            ? sim::AppStatus::APP_TYPE_USIM
                            : sim::AppStatus::APP_TYPE_SIM;
        a.appState = s == SimState::READY ? sim::AppStatus::APP_STATE_READY
                     : s == SimState::PIN ? sim::AppStatus::APP_STATE_PIN
                     : s == SimState::PUK ? sim::AppStatus::APP_STATE_PUK
                     : s == SimState::NETWORK_LOCKED ? sim::AppStatus::APP_STATE_SUBSCRIPTION_PERSO
                                                     : sim::AppStatus::APP_STATE_DETECTED;
        a.persoSubstate = s == SimState::READY ? sim::PersoSubstate::READY
                          : s == SimState::NETWORK_LOCKED ? sim::PersoSubstate::SIM_NETWORK
                                                          : sim::PersoSubstate::UNKNOWN;
        a.aidPtr = mModem->aid;
        a.appLabelPtr = mModem->appLabel;
        a.pin1 = s == SimState::PIN ? sim::PinState::ENABLED_NOT_VERIFIED
                 : s == SimState::PUK ? sim::PinState::ENABLED_BLOCKED
                                      : sim::PinState::UNKNOWN;
        a.pin2 = sim::PinState::UNKNOWN;
        c.applications.push_back(a);
        c.gsmUmtsSubscriptionAppIndex = 0;
    }
    return c;
}

ScopedAStatus RadioSim::getIccCardStatus(int32_t serial) {
    mModem->post([this, serial] {
        if (!mModem->available) {
            if (mResponse)
                mResponse->getIccCardStatusResponse(fail(serial, RadioError::RADIO_NOT_AVAILABLE), {});
            return;
        }
        if (mModem->simState != SimState::READY) poll();
        if (mResponse) mResponse->getIccCardStatusResponse(ok(serial), cardStatus());
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::getImsiForApp(int32_t serial, const std::string&) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+CIMI", "", 15000, true);
        std::string imsi = r.lines.empty() ? "" : r.lines[0];
        if (mResponse)
            mResponse->getImsiForAppResponse(r.ok && !imsi.empty() ? ok(serial)
                                                                   : fail(serial, atError(r)),
                                             imsi);
    });
    return ScopedAStatus::ok();
}

// SIM files through AT+CRSM on the card's default (USIM) application
ScopedAStatus RadioSim::iccIoForApp(int32_t serial, const sim::IccIo& io) {
    mModem->post([this, serial, io] {
        std::string cmd = StringPrintf("AT+CRSM=%d,%d,%d,%d,%d", io.command, io.fileId, io.p1,
                                       io.p2, io.p3);
        if (!io.data.empty() || !io.path.empty()) cmd += "," + (io.data.empty() ? "" : quote(io.data));
        if (!io.path.empty()) cmd += "," + quote(io.path);
        // a write that needs PIN2 (fixed dialling numbers): MIUI's verify first
        if (!io.pin2.empty()) {
            AtResponse v = mModem->at.send("AT+EPIN2=" + quote(io.pin2));
            if (!v.ok) {
                if (mResponse) mResponse->iccIoForAppResponse(fail(serial, atError(v)), {});
                return;
            }
        }
        AtResponse r = mModem->at.send(cmd, "+CRSM:");
        sim::IccIoResult res;
        res.simResponse = crsmPayload(r, &res.sw1, &res.sw2);
        if (io.command == 192 && res.sw1 == 0x90) res.simResponse = usimToSim(res.simResponse);
        if (mResponse)
            mResponse->iccIoForAppResponse(r.ok ? ok(serial) : fail(serial, atError(r)), res);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::supplyIccPinForApp(int32_t serial, const std::string& pin,
                                           const std::string&) {
    mModem->post([this, serial, pin] {
        AtResponse r = mModem->at.send("AT+CPIN=" + quote(pin));
        if (mResponse)
            mResponse->supplyIccPinForAppResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                                 retries(0));
        if (r.ok) stateChanged();
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::supplyIccPukForApp(int32_t serial, const std::string& puk,
                                           const std::string& pin, const std::string&) {
    mModem->post([this, serial, puk, pin] {
        AtResponse r = mModem->at.send("AT+CPIN=" + quote(puk) + "," + quote(pin));
        if (mResponse)
            mResponse->supplyIccPukForAppResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                                 retries(2));
        if (r.ok) stateChanged();
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::changeIccPinForApp(int32_t serial, const std::string& oldPin,
                                           const std::string& newPin, const std::string&) {
    mModem->post([this, serial, oldPin, newPin] {
        AtResponse r = mModem->at.send("AT+CPWD=\"SC\"," + quote(oldPin) + "," + quote(newPin));
        if (mResponse)
            mResponse->changeIccPinForAppResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                                 retries(0));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::getFacilityLockForApp(int32_t serial, const std::string& facility,
                                              const std::string& password, int32_t serviceClass,
                                              const std::string&) {
    mModem->post([this, serial, facility, password, serviceClass] {
        bool simLock = facility == "SC" || facility == "FD";
        std::string cmd = "AT+CLCK=" + quote(facility) + ",2";
        if (!simLock) cmd += "," + quote(password) + "," + std::to_string(serviceClass);
        AtResponse r = mModem->at.send(cmd, "+CLCK:");
        int value = 0;
        for (const auto& l : r.lines) {
            auto p = atParams(l.substr(6));
            int status = p.size() > 0 ? toInt(p[0], 0) : 0;
            if (simLock) value = status;
            else if (status) value |= p.size() > 1 ? toInt(p[1], 0) : serviceClass;
        }
        if (mResponse)
            mResponse->getFacilityLockForAppResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                                     value);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::setFacilityLockForApp(int32_t serial, const std::string& facility,
                                              bool lockState, const std::string& password,
                                              int32_t serviceClass, const std::string&) {
    mModem->post([this, serial, facility, lockState, password, serviceClass] {
        std::string cmd = "AT+CLCK=" + quote(facility) + "," + (lockState ? "1" : "0") + "," +
                          quote(password);
        if (facility != "SC" && facility != "FD" && serviceClass)
            cmd += "," + std::to_string(serviceClass);
        AtResponse r = mModem->at.send(cmd);
        if (mResponse)
            mResponse->setFacilityLockForAppResponse(
                    r.ok ? ok(serial) : fail(serial, atError(r)),
                    facility == "SC" ? retries(0) : facility == "FD" ? retries(1) : -1);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::areUiccApplicationsEnabled(int32_t serial) {
    if (mResponse) mResponse->areUiccApplicationsEnabledResponse(ok(serial), true);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::enableUiccApplications(int32_t serial, bool) {
    if (mResponse) mResponse->enableUiccApplicationsResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::reportStkServiceIsRunning(int32_t serial) {
    if (mResponse) mResponse->reportStkServiceIsRunningResponse(ok(serial));
    return ScopedAStatus::ok();
}

// ---- PIN2 / PUK2, as MIUI's RIL: AT+EPIN2="<pin2>" / AT+EPIN2="<puk2>","<new pin2>",
// AT+CPWD="P2"; the tries left from AT+EPINC ("+EPINC: <pin>,<pin2>,<puk>,<puk2>")

int RadioSim::retries(int which) {
    AtResponse r = mModem->at.send("AT+EPINC", "+EPINC:");
    auto p = atParams(r.first("+EPINC:"));
    return r.ok && static_cast<int>(p.size()) > which ? toInt(p[which], -1) : -1;
}

ScopedAStatus RadioSim::supplyIccPin2ForApp(int32_t serial, const std::string& pin2,
                                            const std::string&) {
    mModem->post([this, serial, pin2] {
        AtResponse r = mModem->at.send("AT+EPIN2=" + quote(pin2));
        if (mResponse)
            mResponse->supplyIccPin2ForAppResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                                  retries(1));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::supplyIccPuk2ForApp(int32_t serial, const std::string& puk2,
                                            const std::string& pin2, const std::string&) {
    mModem->post([this, serial, puk2, pin2] {
        AtResponse r = mModem->at.send("AT+EPIN2=" + quote(puk2) + "," + quote(pin2));
        if (mResponse)
            mResponse->supplyIccPuk2ForAppResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                                  retries(3));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::changeIccPin2ForApp(int32_t serial, const std::string& oldPin2,
                                            const std::string& newPin2, const std::string&) {
    mModem->post([this, serial, oldPin2, newPin2] {
        AtResponse r = mModem->at.send("AT+CPWD=\"P2\"," + quote(oldPin2) + "," + quote(newPin2));
        if (mResponse)
            mResponse->changeIccPin2ForAppResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                                  retries(1));
    });
    return ScopedAStatus::ok();
}

// ---- logical channels (carrier privilege rules, OMAPI): 27.007's AT+CCHO / AT+CCHC /
// AT+CGLA, the basic channel as session 0, all as MIUI's RIL sends them

ScopedAStatus RadioSim::iccOpenLogicalChannel(int32_t serial, const std::string& aid, int32_t) {
    mModem->post([this, serial, aid] {
        // the session id comes as a bare number (27.007), not as "+CCHO: <n>"
        AtResponse r = mModem->at.send("AT+CCHO=" + quote(aid), "+CCHO:", 15000, true);
        std::string id = r.lines.empty() ? "" : r.lines[0];
        if (StartsWith(id, "+CCHO:")) id = id.substr(6);
        int channel = toInt(id, -1);
        if (!r.ok || channel <= 0) {
            LOG(INFO) << "slot " << mModem->slot + 1 << ": no channel to " << aid << ": " << r.final;
            // no such application on the card (the usual answer for the access rule applet)
            RadioError e = r.timeout ? RadioError::MODEM_ERR
                           : r.cmeError == 14 ? RadioError::SIM_BUSY
                                              : RadioError::NO_SUCH_ELEMENT;
            if (mResponse) mResponse->iccOpenLogicalChannelResponse(fail(serial, e), 0, {});
            return;
        }
        // the MD selected the application; its answer to the select is not passed on
        if (mResponse)
            mResponse->iccOpenLogicalChannelResponse(ok(serial), channel,
                                                     {static_cast<uint8_t>(0x90), 0x00});
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::iccCloseLogicalChannel(int32_t serial, int32_t channelId) {
    mModem->post([this, serial, channelId] {
        AtResponse r = mModem->at.send("AT+CCHC=" + std::to_string(channelId));
        if (mResponse)
            mResponse->iccCloseLogicalChannelResponse(r.ok ? ok(serial) : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::iccCloseLogicalChannelWithSessionInfo(int32_t serial,
                                                              const sim::SessionInfo& info) {
    mModem->post([this, serial, channelId = info.sessionId] {
        AtResponse r = mModem->at.send("AT+CCHC=" + std::to_string(channelId));
        if (mResponse)
            mResponse->iccCloseLogicalChannelWithSessionInfoResponse(
                    r.ok ? ok(serial) : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

// "+CGLA: <length>,<response and status word in hex>"
sim::IccIoResult RadioSim::transmit(int channel, const sim::SimApdu& a, AtResponse* out) {
    std::string apdu = StringPrintf("%02x%02x%02x%02x", a.cla & 0xff, a.instruction & 0xff,
                                    a.p1 & 0xff, a.p2 & 0xff);
    if (a.p3 >= 0) apdu += StringPrintf("%02x", a.p3 & 0xff);
    apdu += a.data;
    AtResponse r = mModem->at.send(StringPrintf("AT+CGLA=%d,%zu,\"%s\"", channel, apdu.size(),
                                                apdu.c_str()),
                                   "+CGLA:", 30000);
    sim::IccIoResult res;
    auto p = atParams(r.first("+CGLA:"));
    if (r.ok && p.size() > 1 && p[1].size() >= 4) {
        const std::string& h = p[1];
        res.sw1 = toInt(h.substr(h.size() - 4, 2), 0, 16);
        res.sw2 = toInt(h.substr(h.size() - 2), 0, 16);
        res.simResponse = h.substr(0, h.size() - 4);
    } else {
        r.ok = false;
    }
    *out = r;
    return res;
}

ScopedAStatus RadioSim::iccTransmitApduBasicChannel(int32_t serial, const sim::SimApdu& message) {
    mModem->post([this, serial, message] {
        AtResponse r;
        sim::IccIoResult res = transmit(0, message, &r);
        if (mResponse)
            mResponse->iccTransmitApduBasicChannelResponse(
                    r.ok ? ok(serial) : fail(serial, atError(r)), res);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::iccTransmitApduLogicalChannel(int32_t serial,
                                                      const sim::SimApdu& message) {
    mModem->post([this, serial, message] {
        AtResponse r;
        sim::IccIoResult res = transmit(message.sessionId, message, &r);
        if (mResponse)
            mResponse->iccTransmitApduLogicalChannelResponse(
                    r.ok ? ok(serial) : fail(serial, atError(r)), res);
    });
    return ScopedAStatus::ok();
}

// ---- SIM toolkit, as MIUI's RIL: the card's commands come as "+STKPCI: <0 for the
// framework | 1 handled by the MD, to show | 2 session end>,<BER-TLV in hex>"; the
// answers go back with AT+STKTR, menu selections and events with AT+CUSATE
// ("+CUSATE: <response>" and "+CUSATE2: <sw1>,<sw2>"), a call the card asks for is
// confirmed with AT+STKCALL=<0 yes | 1 no>

void RadioSim::onStk(const std::string& line) {
    auto p = atParams(line.substr(line.find(':') + 1));
    if (p.empty() || !mIndication) return;
    int type = toInt(p[0], -1);
    LOG(INFO) << "slot " << mModem->slot + 1 << ": SIM toolkit command, type " << type << ", "
              << (p.size() > 1 ? p[1].size() / 2 : 0) << " bytes";
    if (type == 0 && p.size() > 1) mIndication->stkProactiveCommand(kUnsol, p[1]);
    else if (type == 1 && p.size() > 1) mIndication->stkEventNotify(kUnsol, p[1]);
    else if (type == 2) mIndication->stkSessionEnd(kUnsol);
}

AtResponse RadioSim::envelope(const std::string& contents, sim::IccIoResult* res) {
    AtResponse r = mModem->at.send("AT+CUSATE=" + quote(contents), "+CUSATE", 30000);
    for (const auto& l : r.lines) {
        auto p = atParams(l.substr(l.find(':') + 1));
        if (StartsWith(l, "+CUSATE2:") && p.size() > 1) {
            res->sw1 = toInt(p[0], 0);
            res->sw2 = toInt(p[1], 0);
        } else if (StartsWith(l, "+CUSATE:") && !p.empty()) {
            res->simResponse = p[0];
        }
    }
    return r;
}

ScopedAStatus RadioSim::sendEnvelope(int32_t serial, const std::string& contents) {
    mModem->post([this, serial, contents] {
        sim::IccIoResult res;
        AtResponse r = envelope(contents, &res);
        if (mResponse)
            mResponse->sendEnvelopeResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                            res.simResponse);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::sendEnvelopeWithStatus(int32_t serial, const std::string& contents) {
    mModem->post([this, serial, contents] {
        sim::IccIoResult res;
        AtResponse r = envelope(contents, &res);
        if (mResponse)
            mResponse->sendEnvelopeWithStatusResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                                      res);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::sendTerminalResponseToSim(int32_t serial, const std::string& contents) {
    mModem->post([this, serial, contents] {
        AtResponse r = mModem->at.send("AT+STKTR=" + quote(contents), "", 30000);
        if (mResponse)
            mResponse->sendTerminalResponseToSimResponse(r.ok ? ok(serial)
                                                              : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

// ---- the SIM's contacts (the framework's SimPhonebookRecordCache; without these
// requests a contacts query never returns). MIUI's RIL: AT+CPBS="SM", AT+CPBR=? for
// the range and lengths, AT+CSCS="UCS2" and AT+CPBR=<first>, <last> to read
// ("+CPBR: <index>,<number>,<type>,<name as UCS2 hex>"), AT+EPBW=<index> to clear and
// AT+EPBW=<index>, "<number>", <129 | 145>, "<name>", 0, <1: UCS2 hex> to write.
// Only names and numbers (ADN): no e-mail / second number fields.

namespace {

std::string ucs2ToUtf8(const std::string& s) {
    if (s.size() % 4 || s.find_first_not_of("0123456789ABCDEFabcdef") != std::string::npos) return s;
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

// the basic plane only: other characters become '?'
std::string utf8ToUcs2(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        unsigned char b = s[i];
        unsigned c = '?';
        size_t n = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 1;
        if (i + n > s.size()) break;
        if (n == 1 && b < 0x80) c = b;
        else if (n == 2) c = (b & 0x1f) << 6 | (s[i + 1] & 0x3f);
        else if (n == 3) c = (b & 0x0f) << 12 | (s[i + 1] & 0x3f) << 6 | (s[i + 2] & 0x3f);
        out += StringPrintf("%04X", c);
        i += n;
    }
    return out;
}

}  // namespace

bool RadioSim::phonebook(sim::PhonebookCapacity* cap) {
    if (!mModem->at.send("AT+CPBS=\"SM\"").ok) return false;
    // +CPBS: "SM",<used>,<total>
    auto u = atParams(mModem->at.send("AT+CPBS?", "+CPBS:").first("+CPBS:"));
    // +CPBR: (<first>-<last>),<number length>,<name length>
    AtResponse r = mModem->at.send("AT+CPBR=?", "+CPBR:");
    std::string range = r.first("+CPBR:");
    size_t open = range.find('('), dash = range.find('-'), close = range.find(')');
    if (!r.ok || open == std::string::npos || dash == std::string::npos || close == std::string::npos)
        return false;
    mPbFirst = toInt(range.substr(open + 1, dash - open - 1), 1);
    mPbLast = toInt(range.substr(dash + 1, close - dash - 1), 0);
    auto l = atParams(range.substr(close + 1));  // "", number length, name length
    *cap = {};
    cap->maxAdnRecords = mPbLast - mPbFirst + 1;
    cap->usedAdnRecords = u.size() > 1 ? toInt(u[1], 0) : 0;
    cap->maxNumberLen = l.size() > 1 ? toInt(l[1], 20) : 20;
    cap->maxNameLen = l.size() > 2 ? toInt(l[2], 14) : 14;
    return true;
}

ScopedAStatus RadioSim::getSimPhonebookCapacity(int32_t serial) {
    mModem->post([this, serial] {
        sim::PhonebookCapacity cap;
        bool done = phonebook(&cap);
        LOG(INFO) << "slot " << mModem->slot + 1 << ": SIM contacts "
                  << (done ? std::to_string(cap.usedAdnRecords) + " of " +
                                     std::to_string(cap.maxAdnRecords)
                           : "not readable");
        if (mResponse)
            mResponse->getSimPhonebookCapacityResponse(
                    done ? ok(serial) : fail(serial, RadioError::SIM_ERR), cap);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::getSimPhonebookRecords(int32_t serial) {
    mModem->post([this, serial] {
        sim::PhonebookCapacity cap;
        bool done = phonebook(&cap);
        if (mResponse)
            mResponse->getSimPhonebookRecordsResponse(done ? ok(serial)
                                                           : fail(serial, RadioError::SIM_ERR));
        if (!done) return;
        // names as UCS2 hex for the read only: the other answers on this channel stay text
        std::string charset = mModem->at.send("AT+CSCS?", "+CSCS:").first("+CSCS:");
        mModem->at.send("AT+CSCS=\"UCS2\"");
        std::vector<sim::PhonebookRecordInfo> records;
        bool failed = false;
        for (int first = mPbFirst; first <= mPbLast && !failed; first += 50) {
            int last = std::min(first + 49, mPbLast);
            AtResponse r = mModem->at.send(StringPrintf("AT+CPBR=%d, %d", first, last), "+CPBR:",
                                           60000);
            // an empty range answers with an error ("not found")
            if (r.timeout) failed = true;
            // all used ones read: the rest of the (1000) places is not walked through
            if (static_cast<int>(records.size() + r.lines.size()) >= cap.usedAdnRecords)
                first = mPbLast;
            for (const auto& line : r.lines) {
                auto p = atParams(line.substr(6));
                if (p.size() < 4) continue;
                // "+CPBR: 1, "<number>", 129, "<name>"": a space stays in front of the strings
                for (auto& f : p) f.erase(0, f.find_first_not_of(' '));
                sim::PhonebookRecordInfo rec;
                rec.recordId = toInt(p[0], 0);
                rec.number = p[1];
                if (toInt(p[2], 129) == 145 && !StartsWith(rec.number, "+"))
                    rec.number = "+" + rec.number;
                rec.name = ucs2ToUtf8(p[3]);
                records.push_back(rec);
            }
        }
        if (!charset.empty()) mModem->at.send("AT+CSCS=" + charset);
        if (mIndication)
            mIndication->simPhonebookRecordsReceived(
                    kUnsol,
                    failed ? sim::PbReceivedStatus::PB_RECEIVED_ERROR
                           : sim::PbReceivedStatus::PB_RECEIVED_FINAL,
                    records);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioSim::updateSimPhonebookRecords(int32_t serial,
                                                  const sim::PhonebookRecordInfo& info) {
    mModem->post([this, serial, info] {
        auto respond = [&](RadioError e, int index) {
            if (mResponse)
                mResponse->updateSimPhonebookRecordsResponse(
                        e == RadioError::NONE ? ok(serial) : fail(serial, e), index);
        };
        sim::PhonebookCapacity cap;
        if (!phonebook(&cap)) return respond(RadioError::SIM_ERR, 0);
        int index = info.recordId;
        if (index == 0) {  // a new contact: the first free place
            std::vector<bool> used(mPbLast + 2, false);
            for (int first = mPbFirst; first <= mPbLast; first += 50) {
                AtResponse r = mModem->at.send(
                        StringPrintf("AT+CPBR=%d, %d", first, std::min(first + 49, mPbLast)), "+CPBR:",
                        60000);
                for (const auto& line : r.lines) {
                    int i = toInt(atParams(line.substr(6))[0], -1);
                    if (i >= 0 && i <= mPbLast) used[i] = true;
                }
            }
            for (index = mPbFirst; index <= mPbLast && used[index]; index++) {}
            if (index > mPbLast) return respond(RadioError::SIM_FULL, 0);
        }
        if (index < mPbFirst || index > mPbLast) return respond(RadioError::INVALID_ARGUMENTS, 0);
        bool erase = info.name.empty() && info.number.empty();
        bool intl = StartsWith(info.number, "+");
        const char* number = info.number.c_str() + (intl ? 1 : 0);
        std::string name = utf8ToUcs2(info.name);
        // MIUI's commands first, then 27.007's AT+CPBW (names as UCS2 hex for it)
        AtResponse r = mModem->at.send(StringPrintf("AT+EPBW=%d", index), "", 30000);
        const char* how = "EPBW";
        if (!erase)
            r = mModem->at.send(StringPrintf("AT+EPBW=%d, \"%s\", %d, \"%s\", 0, 1", index, number,
                                             intl ? 145 : 129, name.c_str()),
                                "", 30000);
        if (!r.ok && !r.timeout) {
            how = "CPBW";
            std::string charset = mModem->at.send("AT+CSCS?", "+CSCS:").first("+CSCS:");
            mModem->at.send("AT+CSCS=\"UCS2\"");
            r = mModem->at.send(erase ? StringPrintf("AT+CPBW=%d", index)
                                      : StringPrintf("AT+CPBW=%d,\"%s\",%d,\"%s\"", index, number,
                                                     intl ? 145 : 129, name.c_str()),
                                "", 30000);
            if (!charset.empty()) mModem->at.send("AT+CSCS=" + charset);
        }
        LOG(INFO) << "slot " << mModem->slot + 1 << ": SIM contact " << index << ": "
                  << (r.ok ? erase ? "erased" : "written" : r.final) << " (" << how << ")";
        respond(r.ok ? RadioError::NONE : atError(r), index);
    });
    return ScopedAStatus::ok();
}

}  // namespace cezanne::radio
