#define LOG_TAG "cezanne-radio"

#include "Radio.h"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <memory>

namespace cezanne::radio {

using ::android::base::StartsWith;

// set by cezanne-modemd once the MD is up, its AT init done and its mux running
constexpr const char* kAtReady = "vendor.cezanne.modem.at_ready";

RadioResponseInfo ok(int32_t serial) {
    return {aidlr::RadioResponseType::SOLICITED, serial, RadioError::NONE};
}

RadioResponseInfo fail(int32_t serial, RadioError e) {
    return {aidlr::RadioResponseType::SOLICITED, serial, e};
}

RadioError atError(const AtResponse& r) {
    if (r.ok) return RadioError::NONE;
    if (r.timeout) return RadioError::MODEM_ERR;
    switch (r.cmeError) {
        case 3: return RadioError::OPERATION_NOT_ALLOWED;
        case 4: return RadioError::REQUEST_NOT_SUPPORTED;
        case 10: return RadioError::SIM_ABSENT;
        case 11: case 12: return RadioError::INVALID_SIM_STATE;
        case 13: return RadioError::SIM_ERR;
        case 14: return RadioError::SIM_BUSY;
        case 16: return RadioError::PASSWORD_INCORRECT;
        case 17: return RadioError::SIM_PIN2;
        case 18: return RadioError::SIM_PUK2;
        case 30: return RadioError::NO_NETWORK_FOUND;
        default: return RadioError::GENERIC_FAILURE;
    }
}

std::vector<std::string> atParams(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    bool inQuote = false, quoted = false;
    for (char c : s) {
        if (c == '"') {
            inQuote = !inQuote;
            quoted = true;
        } else if (c == ',' && !inQuote) {
            out.push_back(quoted ? cur : ::android::base::Trim(cur));
            cur.clear();
            quoted = false;
        } else {
            cur += c;
        }
    }
    out.push_back(quoted ? cur : ::android::base::Trim(cur));
    return out;
}

int toInt(const std::string& s, int fallback, int base) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    long v = strtol(s.c_str(), &end, base);
    return end && *end == '\0' ? static_cast<int>(v) : fallback;
}

std::string quote(const std::string& s) {
    return "\"" + s + "\"";
}

void Modem::post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lock(mLock);
        mJobs.push_back(std::move(fn));
        if (!mWorker.joinable()) mWorker = std::thread(&Modem::worker, this);
    }
    mCond.notify_one();
}

void Modem::remember(const std::string& line) {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    tm t;
    localtime_r(&ts.tv_sec, &t);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d.%03ld ", t.tm_hour, t.tm_min, t.tm_sec, ts.tv_nsec / 1000000);
    std::lock_guard<std::mutex> lock(mLogLock);
    mLog.push_back(stamp + line);
    if (mLog.size() > 300) mLog.pop_front();
}

std::vector<std::string> Modem::remembered() {
    std::lock_guard<std::mutex> lock(mLogLock);
    return {mLog.begin(), mLog.end()};
}

void Modem::worker() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lock(mLock);
            mCond.wait(lock, [this] { return !mJobs.empty(); });
            job = std::move(mJobs.front());
            mJobs.pop_front();
        }
        job();
    }
}

// cezanne-modemd's mux channels (MIUI's gsm0710muxd names): per SIM a
// command channel and the one the MD sends its URCs on
namespace {
constexpr const char* kChannelDir = "/dev/radio/";
const char* const kCmd[Radio::kSlots] = {"pttycmd1", "ptty2cmd1"};
const char* const kNoti[Radio::kSlots] = {"pttynoti", "ptty2noti"};
}  // namespace

Radio::Radio() {
    for (int i = 0; i < kSlots; i++) slots[i] = std::make_unique<Modem>(this, i);
}

void Radio::start() {
    mStarter = std::thread([this] {
        while (!::android::base::WaitForProperty(kAtReady, "1", std::chrono::minutes(10)))
            LOG(INFO) << "waiting for the modem (" << kAtReady << ")";
        // Which SIM has the main (4G / 5G) stack: its channels are the first set. MIUI's RIL
        // (libmtk-ril.so, RmcCapabilitySwitchRequestHandler::requestSetRadioCapability)
        // moves it with "AT+ES3G = <1 << slot>,3"; the MD takes it at its next start (a
        // reboot here). persist.vendor.radio.main_slot = 1 / 2 asks for it.
        {
            std::string spare = std::string(kChannelDir) + "pttycmd2";
            while (access(spare.c_str(), F_OK)) usleep(200000);
            static AtChannel probe;
            if (probe.open(spare, [](const std::string& l, const std::string&) {
                    LOG(INFO) << "pttycmd2: " << l.substr(0, l.find(':') + 1);
                })) {
                AtResponse q = probe.send("AT+ES3G?", "+ES3G:");
                int cur = toInt(q.first("+ES3G:"), 1);
                int want = ::android::base::GetIntProperty("persist.vendor.radio.main_slot", 0, 0, kSlots);
                if (q.ok && cur == 2) stackOf[0] = 1, stackOf[1] = 0;
                LOG(INFO) << "main stack: slot " << (cur == 2 ? 2 : 1) << (q.ok ? "" : " (query failed)");
                if (q.ok && want > 0 && cur != 1 << (want - 1)) {
                    AtResponse r = probe.send("AT+ES3G = " + std::to_string(1 << (want - 1)) + ",3", "", 60000);
                    LOG(INFO) << "main stack to slot " << want << " at the next boot: "
                              << (r.ok ? "ok" : r.timeout ? "no answer" : r.final);
                }
            }
        }
        // before the slots' channels: a data call's setup needs it (interfaceState)
        {
            std::string path = std::string(kChannelDir) + "pttynwcmd";
            while (access(path.c_str(), F_OK)) usleep(200000);
            agent.open(path, [](const std::string& l, const std::string&) {
                LOG(INFO) << "pttynwcmd: " << l.substr(0, l.find(':') + 1);
            });
        }
        for (int i = 0; i < kSlots; i++) {
            Modem* m = slots[i].get();
            auto urc = [m](const std::string& l, const std::string& p) { m->onUrc(l, p); };
            std::string cmd = std::string(kChannelDir) + kCmd[stackOf[i]];
            while (access(cmd.c_str(), F_OK)) usleep(200000);
            if (!m->at.open(cmd, urc)) {
                LOG(ERROR) << "slot " << i + 1 << ": no AT channel";
                continue;
            }
            m->listeners.push_back(std::make_unique<AtChannel>());
            m->listeners.back()->open(std::string(kChannelDir) + kNoti[stackOf[i]], urc);
            // the stack's other channels: nothing is sent there, but a report the MD routes to
            // one of them (as +EIF to pttynwurc) is not lost
            for (const char* n : {"cmd2", "cmd3", "cmd4", "cmd7", "cmd8", "cmd9", "cmd10", "cmd11"}) {
                std::string name = std::string(stackOf[i] ? "ptty2" : "ptty") + n;
                if (name == "pttycmd2") continue;  // the probe's, above
                m->listeners.push_back(std::make_unique<AtChannel>());
                m->listeners.back()->open(std::string(kChannelDir) + name,
                                          [m, name](const std::string& l, const std::string& p) {
                                              LOG(INFO) << name << ": " << l.substr(0, l.find(':') + 1);
                                              m->onUrc(l, p);
                                          });
            }
            m->post([m] { m->init(); });
        }
        // the network interface events (+EIF: which interface a context got) come on a
        // channel of their own, for both stacks
        static AtChannel nwurc;
        nwurc.open(std::string(kChannelDir) + "pttynwurc", [this](const std::string& l, const std::string& p) {
            LOG(INFO) << "interface event: " << l.substr(0, l.find(',', l.find(',') + 1));
            if (StartsWith(l, "+EIF:")) {
                auto f = atParams(l.substr(5));
                if (f.size() > 1 && f[1] == "ifdown") interfaceState(toInt(f[0], -1), false);
            }
            for (auto& m : slots) m->onUrc(l, p);
        });
    });
}

void Radio::interfaceState(int id, bool up) {
    if (id < 0) return;
    AtResponse r = agent.send("AT+EIF=" + std::to_string(id) + ", \"ifst\", " + (up ? "\"up\", 1" : "\"down\", 0"),
                              "", 5000);
    LOG(INFO) << "interface " << id << (up ? " up: " : " down: ") << (r.ok ? "ok" : r.timeout ? "no answer" : r.final);
}

/*
 * The stacks on the air (AT+EFUN, a bitmask of stacks, on the first channel set):
 * those the framework wants on and whose slot holds a card, as MIUI's RIL
 * keeps a slot without SIM off. With both on and one card, the card's stack
 * only got HSPA (the other one searches for emergency service on the shared
 * RF). No card at all: the first wanted stack, for emergency calls.
 */
AtResponse Radio::applyPower() {
    unsigned present = 0;
    AtResponse r;
    r.ok = true;
    // not before both slots know their card (a start): else a stack goes off and on again
    for (int i = 0; i < kSlots; i++)
        if (!slots[i]->available) return r;
    for (int i = 0; i < kSlots; i++) {
        std::lock_guard<std::mutex> lock(slots[i]->stateLock);
        SimState s = slots[i]->simState;
        if (s != SimState::ABSENT && s != SimState::UNKNOWN && s != SimState::ERROR)
            present |= 1u << stackOf[i];
    }
    unsigned mask = mWanted & present;
    if (!present && mWanted) mask = mWanted & (~mWanted + 1);
    if (static_cast<int>(mask) == mApplied) return r;
    r = onStack(0)->at.send("AT+EFUN=" + std::to_string(mask), "", 30000);
    if (r.ok) mApplied = mask;
    // data allowed (MIUI's RIL after radio on, on this channel): without it no PDN comes up
    // and the card's stack does not attach on LTE (it stays on HSPA)
    if (r.ok && mask) onStack(0)->at.send("AT+EDALLOW=2,1");
    LOG(INFO) << "radio stacks " << mask << " (wanted " << mWanted << ", cards " << present
              << "): " << (r.ok ? "ok" : r.final);
    return r;
}

AtResponse Radio::setPower(int slot, bool on) {
    std::lock_guard<std::mutex> lock(mPowerLock);
    unsigned bit = 1u << stackOf[slot];
    mWanted = on ? mWanted | bit : mWanted & ~bit;
    return applyPower();
}

void Radio::powerSeen(int slot, bool on) {
    std::lock_guard<std::mutex> lock(mPowerLock);
    if (on) mWanted |= 1u << stackOf[slot];
}

void Radio::cardsChanged() {
    std::lock_guard<std::mutex> lock(mPowerLock);
    applyPower();
}

// the setup MIUI's RIL sends on each SIM's channel (same syntax), then the
// state for the framework
void Modem::init() {
    at.send("ATE0Q0V1");
    at.send("AT+CMEE=1");
    at.send("AT+ESIMS=1");
    // The MD keeps MIUI's RAT mode (+ERAT? = <act>,0,22,128,0 on both stacks). Setting it
    // again (AT+ERAT=22,128) stalls the main stack's channel for 15 s, and AT+ECAPABILITY=1
    // answers CME 100: neither is sent.
    LOG(INFO) << "slot " << slot + 1 << ": RAT mode " << at.send("AT+ERAT?", "+ERAT:").first("+ERAT:");
    // registration reports with location and cause (the MD answers with
    // level 3 whatever is asked)
    at.send("AT+CREG=3");
    at.send("AT+CGREG=3");
    at.send("AT+CEREG=3");
    at.send("AT+ECSQ=1");
    ims.init();
    voice->init();
    std::string fun = at.send("AT+CFUN?", "+CFUN:").first("+CFUN:");
    radioState = toInt(fun, 0) == 1 ? modemns::RadioState::ON : modemns::RadioState::OFF;
    // a stack found on stays wanted (a HAL restart): the other slot's first power request
    // must not take it off the air
    radio->powerSeen(slot, radioState == modemns::RadioState::ON);
    sim->poll();
    LOG(INFO) << "slot " << slot + 1 << " up, radio "
              << (radioState == modemns::RadioState::ON ? "on" : "off");
    available = true;
    radio->cardsChanged();
    modem->connected();
    sim->stateChanged();
    config->simSlotsChanged();
}

void Modem::onUrc(const std::string& line, const std::string& pdu) {
    remember(line);
    // a data call being set up on the worker waits for what this one sets off
    if (StartsWith(line, "+EAPNINFO:")) data->onApnInfo(line);
    // reader thread: handled in order on the worker
    post([this, line, pdu] {
        LOG(VERBOSE) << "slot " << slot + 1 << " URC " << line;
        // the MD's "SMS / phonebook ready" report: the SMS setup fails before it
        if (StartsWith(line, "+EIND:")) {
            LOG(INFO) << "slot " << slot + 1 << " " << line;
            std::lock_guard<std::mutex> lock(stateLock);
            if (simState == SimState::READY) messaging->simReady();
        }
        if (StartsWith(line, "+ESIMS:") || StartsWith(line, "+EUSIM:") ||
            StartsWith(line, "+CPIN:") || StartsWith(line, "+ECPIN:") ||
            StartsWith(line, "+ESIMIND:")) {
            sim->onUrc(line);
        } else if (StartsWith(line, "+STKPCI:")) {
            sim->onStk(line);
        } else if (StartsWith(line, "+CREG:") || StartsWith(line, "+CGREG:") ||
                   StartsWith(line, "+CEREG:") || StartsWith(line, "+ECSQ:") ||
                   StartsWith(line, "+EOPSU:")) {
            network->onUrc(line);
        } else if (StartsWith(line, "+EIF:") || StartsWith(line, "+CGEV:")) {
            data->onUrc(line);
        } else if (Ims::isUrc(line)) {
            ims.onUrc(line);
        } else if (RadioVoice::isUrc(line)) {
            voice->onUrc(line);
        } else if (StartsWith(line, "+CMT:") || StartsWith(line, "+CMTI:") ||
                   StartsWith(line, "+CDS:") || StartsWith(line, "+CBM:")) {
            messaging->onUrc(line, pdu);
        }
    });
}

}  // namespace cezanne::radio
