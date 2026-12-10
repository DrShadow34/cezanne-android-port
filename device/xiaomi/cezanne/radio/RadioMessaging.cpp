#define LOG_TAG "cezanne-radio"

#include "Radio.h"

#include <android-base/logging.h>
#include <android-base/strings.h>

namespace cezanne::radio {

using ::android::base::StartsWith;
using ndk::ScopedAStatus;

namespace {

std::vector<uint8_t> fromHex(const std::string& h) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < h.size(); i += 2) {
        int b = toInt(h.substr(i, 2), -1, 16);
        if (b < 0) break;
        out.push_back(static_cast<uint8_t>(b));
    }
    return out;
}

}  // namespace

void RadioMessaging::simReady() {
    if (mSetUp) return;
    // new messages stored and announced (+CMTI), as ModemManager ran this MD on Arch; not
    // MIUI's routed mode (CSMS=1, CNMI=1,2,2,1,1): its +CMT wants an acknowledge, and the MD
    // never answered our AT+CNMA=1 (it probably waits for an acknowledge PDU), which left
    // the SIM's command channel dead until the MD restarted
    AtResponse a = mModem->at.send("AT+CMGF=0");
    AtResponse c = mModem->at.send("AT+CNMI=2,1,0,0,0");
    mModem->at.send("AT+CPMS=\"SM\", \"SM\", \"SM\"", "+CPMS:");
    mSetUp = a.ok && c.ok;
    LOG(INFO) << "slot " << mModem->slot + 1 << " SMS set up: "
              << (mSetUp ? "ok" : "failed (CMGF " + a.final + ", CNMI " + c.final + ")");
}

void RadioMessaging::onUrc(const std::string& line, const std::string& pdu) {
    if (StartsWith(line, "+CMT:")) {
        LOG(INFO) << "SMS received (routed)";
        if (mIndication) mIndication->newSms(aidlr::RadioIndicationType::UNSOLICITED_ACK_EXP, fromHex(pdu));
    } else if (StartsWith(line, "+CDS:")) {
        LOG(INFO) << "SMS status report";
        if (mIndication)
            mIndication->newSmsStatusReport(aidlr::RadioIndicationType::UNSOLICITED_ACK_EXP, fromHex(pdu));
    } else if (StartsWith(line, "+CBM:")) {
        if (mIndication) mIndication->newBroadcastSms(kUnsol, fromHex(pdu));
    } else if (StartsWith(line, "+CMTI:")) {
        // stored (class 2): read, hand over, delete; no +CNMA for these
        auto p = atParams(line.substr(6));
        std::string index = p.size() > 1 ? p[1] : "";
        if (index.empty()) return;
        AtResponse r = mModem->at.send("AT+CMGR=" + index, "+CMGR:");
        if (r.ok && r.lines.size() >= 2) {
            LOG(INFO) << "SMS received (stored " << index << ")";
            if (mIndication) mIndication->newSms(kUnsol, fromHex(r.lines[1]));
            mModem->at.send("AT+CMGD=" + index);
        }
    }
}

ScopedAStatus RadioMessaging::acknowledgeLastIncomingGsmSms(int32_t serial, bool,
                                                            messaging::SmsAcknowledgeFailCause) {
    mModem->post([this, serial] {
        // nothing to send: messages are read from the SIM's store and deleted there
        AtResponse r;
        r.ok = true;
        mAckPending = 0;
        if (mResponse)
            mResponse->acknowledgeLastIncomingGsmSmsResponse(r.ok ? ok(serial)
                                                                  : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

// AT+CMGS=<TPDU octets>, then SMSC + TPDU ("00": the SIM's SMSC)
void RadioMessaging::send(int32_t serial, const messaging::GsmSmsMessage& m, bool more) {
    mModem->post([this, serial, m, more] {
        if (more) mModem->at.send("AT+CMMS=1");
        std::string smsc = m.smscPdu.empty() ? "00" : m.smscPdu;
        AtResponse r = mModem->at.sendPdu("AT+CMGS=" + std::to_string(m.pdu.size() / 2), smsc + m.pdu,
                                          "+CMGS:");
        messaging::SendSmsResult res;
        res.messageRef = toInt(r.first("+CMGS:"), 0);
        res.errorCode = r.ok ? -1 : r.cmeError;
        RadioError e = r.ok ? RadioError::NONE
                       : r.timeout ? RadioError::SMS_SEND_FAIL_RETRY
                       : r.cmeError == 330 || r.cmeError == 331 ? RadioError::NETWORK_NOT_READY
                                                                : RadioError::GENERIC_FAILURE;
        LOG(INFO) << "SMS sent: " << (r.ok ? "ok" : r.final);
        if (!mResponse) return;
        if (more) mResponse->sendSmsExpectMoreResponse(r.ok ? ok(serial) : fail(serial, e), res);
        else mResponse->sendSmsResponse(r.ok ? ok(serial) : fail(serial, e), res);
    });
}

ScopedAStatus RadioMessaging::sendSms(int32_t serial, const messaging::GsmSmsMessage& m) {
    send(serial, m, false);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioMessaging::sendSmsExpectMore(int32_t serial, const messaging::GsmSmsMessage& m) {
    send(serial, m, true);
    return ScopedAStatus::ok();
}

ScopedAStatus RadioMessaging::getSmscAddress(int32_t serial) {
    mModem->post([this, serial] {
        AtResponse r = mModem->at.send("AT+CSCA?", "+CSCA:");
        auto p = atParams(r.first("+CSCA:"));
        if (mResponse)
            mResponse->getSmscAddressResponse(r.ok ? ok(serial) : fail(serial, atError(r)),
                                              p.empty() ? "" : p[0]);
    });
    return ScopedAStatus::ok();
}

ScopedAStatus RadioMessaging::setSmscAddress(int32_t serial, const std::string& smsc) {
    mModem->post([this, serial, smsc] {
        AtResponse r = mModem->at.send("AT+CSCA=" + quote(smsc));
        if (mResponse)
            mResponse->setSmscAddressResponse(r.ok ? ok(serial) : fail(serial, atError(r)));
    });
    return ScopedAStatus::ok();
}

// accepted, not passed on: the MD keeps its own memory state
ScopedAStatus RadioMessaging::reportSmsMemoryStatus(int32_t serial, bool) {
    if (mResponse) mResponse->reportSmsMemoryStatusResponse(ok(serial));
    return ScopedAStatus::ok();
}

// cell broadcasts: the MD routes them all (CNMI bm 2); channel selection later
ScopedAStatus RadioMessaging::getGsmBroadcastConfig(int32_t serial) {
    if (mResponse) mResponse->getGsmBroadcastConfigResponse(ok(serial), {});
    return ScopedAStatus::ok();
}

ScopedAStatus RadioMessaging::setGsmBroadcastConfig(
        int32_t serial, const std::vector<messaging::GsmBroadcastSmsConfigInfo>&) {
    if (mResponse) mResponse->setGsmBroadcastConfigResponse(ok(serial));
    return ScopedAStatus::ok();
}

ScopedAStatus RadioMessaging::setGsmBroadcastActivation(int32_t serial, bool) {
    if (mResponse) mResponse->setGsmBroadcastActivationResponse(ok(serial));
    return ScopedAStatus::ok();
}

}  // namespace cezanne::radio
