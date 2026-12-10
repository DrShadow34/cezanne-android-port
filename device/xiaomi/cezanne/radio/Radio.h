/*
 * Radio HAL of the Redmi K30 Ultra (cezanne): IRadio* V5 over the MT6885
 * modem's AT port, in 27.010 mux mode: each SIM slot is a logical modem
 * with its own AT channels and a worker thread that runs its requests (in
 * order, so its AT commands never interleave) and its URCs; the binder calls
 * only queue work. Dual SIM (DSDS: one data / voice stack active at a time).
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <aidl/android/hardware/radio/AccessNetwork.h>
#include <aidl/android/hardware/radio/RadioAccessFamily.h>
#include <aidl/android/hardware/radio/RadioError.h>
#include <aidl/android/hardware/radio/RadioTechnology.h>
#include <aidl/android/hardware/radio/RadioTechnologyFamily.h>
#include <aidl/android/hardware/radio/RadioIndicationType.h>
#include <aidl/android/hardware/radio/RadioResponseInfo.h>
#include <aidl/android/hardware/radio/modem/RadioState.h>
#include <aidl/android/hardware/radio/network/SignalStrength.h>

#include "AtChannel.h"
#include "generated/RadioConfigBase.h"
#include "generated/RadioDataBase.h"
#include "generated/RadioMessagingBase.h"
#include "generated/RadioModemBase.h"
#include "generated/RadioNetworkBase.h"
#include "generated/RadioSimBase.h"
#include "generated/RadioVoiceBase.h"

namespace cezanne::radio {

namespace aidlr = ::aidl::android::hardware::radio;
using aidlr::RadioError;
using aidlr::RadioResponseInfo;

constexpr int32_t kUnavailable = 0x7fffffff;  // RadioConst VALUE_UNAVAILABLE

RadioResponseInfo ok(int32_t serial);
RadioResponseInfo fail(int32_t serial, RadioError e);
RadioError atError(const AtResponse& r);  // a failed AT response as a RadioError
constexpr aidlr::RadioIndicationType kUnsol = aidlr::RadioIndicationType::UNSOLICITED;

// "1,\"a,b\",3" -> {"1", "a,b", "3"} (quotes removed, spaces trimmed)
std::vector<std::string> atParams(const std::string& s);
int toInt(const std::string& s, int fallback = kUnavailable, int base = 10);
std::string quote(const std::string& s);

class RadioConfig;
class RadioModem;
class RadioSim;
class RadioNetwork;
class RadioData;
class RadioMessaging;
class RadioVoice;

// SIM state as the AT port reports it
enum class SimState { UNKNOWN, ABSENT, BUSY, PIN, PUK, NETWORK_LOCKED, READY, ERROR };

class Radio;
class Modem;

/*
 * IMS runs inside the MD (its own SIP stack and its own PDN, "IMS
 * SUBMARINE" in +EMDVER): the HAL only switches it on and follows its
 * registration. A call dialled with ATD then goes over LTE (VoLTE) when the
 * MD's domain selection takes IMS; the reports are the same +ECPI.
 */
class Ims {
  public:
    explicit Ims(Modem* m) : mModem(m) {}
    static bool isUrc(const std::string& line);
    // worker thread
    void init();
    bool wanted() const;  // persist.vendor.radio.volte
    void simReady();
    void simRemoved();
    void onUrc(const std::string& line);
    bool registered() const { return mRegistered; }
    std::string state() const;

  private:
    Modem* mModem;
    bool mRegistered = false;
    int mCapabilities = 0;
    int mVoicePs = -1;      // the network's "IMS voice over PS sessions" bit, -1 unknown
    int mConfigured = -1;   // voice as last sent with AT+EIMSCFG, -1: nothing sent
};

// One logical modem: a SIM slot's protocol stack, with its own AT channels
// (MIUI's pttycmd* / ptty2cmd*) and its own worker thread
class Modem {
  public:
    Modem(Radio* r, int s) : radio(r), slot(s), ims(this) {}
    Radio* radio;
    const int slot;  // 0, 1
    AtChannel at;    // the slot's command channel (MIUI's pttycmd1 / ptty2cmd1)
    std::vector<std::unique_ptr<AtChannel>> listeners;  // its URC channel (pttynoti / ptty2noti)
    RadioConfig* config = nullptr;
    RadioModem* modem = nullptr;
    RadioSim* sim = nullptr;
    RadioNetwork* network = nullptr;
    RadioData* data = nullptr;
    RadioMessaging* messaging = nullptr;
    RadioVoice* voice = nullptr;
    Ims ims;

    // runs fn on the worker thread, after everything queued before
    void post(std::function<void()> fn);
    void init();  // worker thread, once the mux is up
    void onUrc(const std::string& line, const std::string& pdu);  // any reader thread

    std::atomic<bool> available{false};
    // worker thread state (simState / iccid also read by RadioConfig: stateLock)
    aidlr::modem::RadioState radioState = aidlr::modem::RadioState::UNAVAILABLE;
    std::mutex stateLock;
    SimState simState = SimState::UNKNOWN;
    std::string iccid, aid, appLabel;

    // the last reports of the MD, for dumpsys (any thread)
    void remember(const std::string& line);
    std::vector<std::string> remembered();

  private:
    void worker();
    std::mutex mLogLock;
    std::deque<std::string> mLog;

    std::mutex mLock;
    std::condition_variable mCond;
    std::deque<std::function<void()>> mJobs;
    std::thread mWorker;
};

// The modem as a whole: both slots, what they share
class Radio {
  public:
    static constexpr int kSlots = 2;
    Radio();
    std::unique_ptr<Modem> slots[kSlots];

    // waits for cezanne-modemd's mux, opens the slots' channels, sets them up
    void start();
    // a slot's stack on / off: the bitmask of all stacks (AT+EFUN, on slot 0's channel)
    AtResponse setPower(int slot, bool on);
    // a card came or went: the stacks on the air follow (only those with a card)
    void cardsChanged();
    // the state a stack was found in at start
    void powerSeen(int slot, bool on);
    // which protocol stack (channel set, EFUN bit) serves a physical slot: the main one
    // (4G / 5G, set 0) belongs to the SIM +ES3G names
    int stackOf[kSlots] = {0, 1};
    Modem* onStack(int stack) { return slots[stackOf[0] == stack ? 0 : 1].get(); }
    // the framework's preferred data modem, and the slot whose PDN wwan0 carries (-1: none)
    std::atomic<int> dataSlot{0};
    std::mutex linkLock;
    int linkSlot = -1;
    /*
     * The part of MIUI's netagent: the MD is told when the network interface
     * of a context is up or down, on a channel of its own (pttynwcmd):
     * AT+EIF=<interface id>, "ifst", "up", 1 / "down", 0. Until the "up"
     * the MD holds the answer to the AT+EPDN=<cid>,"ifst" that asked for
     * the interface (and with it the SIM's command channel).
     */
    void interfaceState(int id, bool up);
    AtChannel agent;

  private:
    AtResponse applyPower();  // mPowerLock held
    std::mutex mPowerLock;
    unsigned mWanted = 0;      // the framework's radio power per slot
    int mApplied = -1;         // the EFUN mask the MD has, -1: unknown
    std::thread mStarter;
};

namespace config = aidlr::config;
namespace modemns = aidlr::modem;
namespace sim = aidlr::sim;
namespace network = aidlr::network;
namespace data = aidlr::data;
namespace messaging = aidlr::messaging;
namespace voice = aidlr::voice;

class RadioConfig : public config::RadioConfigBase {
  public:
    explicit RadioConfig(Radio* r) : mRadio(r) {}
    ndk::ScopedAStatus getHalDeviceCapabilities(int32_t serial) override;
    ndk::ScopedAStatus getNumOfLiveModems(int32_t serial) override;
    ndk::ScopedAStatus getPhoneCapability(int32_t serial) override;
    ndk::ScopedAStatus getSimSlotsStatus(int32_t serial) override;
    ndk::ScopedAStatus setNumOfLiveModems(int32_t serial, int8_t numOfLiveModems) override;
    ndk::ScopedAStatus setPreferredDataModem(int32_t serial, int8_t modemId) override;
    ndk::ScopedAStatus setSimSlotsMapping(
            int32_t serial, const std::vector<config::SlotPortMapping>& slotMap) override;
    void simSlotsChanged();  // a slot's worker thread

  private:
    std::vector<config::SimSlotStatus> slots();
    Radio* mRadio;
};

class RadioModem : public modemns::RadioModemBase {
  public:
    explicit RadioModem(Modem* m) : mModem(m) {}
    ndk::ScopedAStatus setResponseFunctions(
            const std::shared_ptr<modemns::IRadioModemResponse>& response,
            const std::shared_ptr<modemns::IRadioModemIndication>& indication) override;
    ndk::ScopedAStatus enableModem(int32_t serial, bool on) override;
    ndk::ScopedAStatus getBasebandVersion(int32_t serial) override;
    ndk::ScopedAStatus getImei(int32_t serial) override;
    ndk::ScopedAStatus getModemStackStatus(int32_t serial) override;
    ndk::ScopedAStatus getRadioCapability(int32_t serial) override;
    ndk::ScopedAStatus requestShutdown(int32_t serial) override;
    ndk::ScopedAStatus sendDeviceState(int32_t serial, modemns::DeviceStateType deviceStateType,
                                       bool state) override;
    ndk::ScopedAStatus setRadioPower(int32_t serial, bool powerOn, bool forEmergencyCall,
                                     bool preferredForEmergencyCall) override;
    // dumpsys android.hardware.radio.modem.IRadioModem/slotN [at <command> [<prefix> [<ms>]]]:
    // the state and the MD's last reports; on debuggable builds an AT command for root
    binder_status_t dump(int fd, const char** args, uint32_t numArgs) override;
    void connected();                            // worker thread: rilConnected + state
    void setRadioState(modemns::RadioState s);   // worker thread

  private:
    Modem* mModem;
};

class RadioSim : public sim::RadioSimBase {
  public:
    explicit RadioSim(Modem* m) : mModem(m) {}
    ndk::ScopedAStatus areUiccApplicationsEnabled(int32_t serial) override;
    ndk::ScopedAStatus changeIccPinForApp(int32_t serial, const std::string& oldPin,
                                          const std::string& newPin,
                                          const std::string& aid) override;
    ndk::ScopedAStatus enableUiccApplications(int32_t serial, bool enable) override;
    ndk::ScopedAStatus getFacilityLockForApp(int32_t serial, const std::string& facility,
                                             const std::string& password, int32_t serviceClass,
                                             const std::string& appId) override;
    ndk::ScopedAStatus getIccCardStatus(int32_t serial) override;
    ndk::ScopedAStatus getImsiForApp(int32_t serial, const std::string& aid) override;
    ndk::ScopedAStatus iccIoForApp(int32_t serial, const sim::IccIo& iccIo) override;
    ndk::ScopedAStatus reportStkServiceIsRunning(int32_t serial) override;
    ndk::ScopedAStatus supplyIccPin2ForApp(int32_t serial, const std::string& pin2,
                                           const std::string& aid) override;
    ndk::ScopedAStatus supplyIccPuk2ForApp(int32_t serial, const std::string& puk2,
                                           const std::string& pin2,
                                           const std::string& aid) override;
    ndk::ScopedAStatus changeIccPin2ForApp(int32_t serial, const std::string& oldPin2,
                                           const std::string& newPin2,
                                           const std::string& aid) override;
    ndk::ScopedAStatus iccOpenLogicalChannel(int32_t serial, const std::string& aid,
                                             int32_t p2) override;
    ndk::ScopedAStatus iccCloseLogicalChannel(int32_t serial, int32_t channelId) override;
    ndk::ScopedAStatus iccCloseLogicalChannelWithSessionInfo(
            int32_t serial, const sim::SessionInfo& sessionInfo) override;
    ndk::ScopedAStatus iccTransmitApduBasicChannel(int32_t serial,
                                                   const sim::SimApdu& message) override;
    ndk::ScopedAStatus iccTransmitApduLogicalChannel(int32_t serial,
                                                     const sim::SimApdu& message) override;
    ndk::ScopedAStatus getSimPhonebookCapacity(int32_t serial) override;
    ndk::ScopedAStatus getSimPhonebookRecords(int32_t serial) override;
    ndk::ScopedAStatus updateSimPhonebookRecords(int32_t serial,
                                                 const sim::PhonebookRecordInfo& info) override;
    ndk::ScopedAStatus sendEnvelope(int32_t serial, const std::string& contents) override;
    ndk::ScopedAStatus sendEnvelopeWithStatus(int32_t serial,
                                              const std::string& contents) override;
    ndk::ScopedAStatus sendTerminalResponseToSim(int32_t serial,
                                                 const std::string& contents) override;
    ndk::ScopedAStatus setFacilityLockForApp(int32_t serial, const std::string& facility,
                                             bool lockState, const std::string& password,
                                             int32_t serviceClass,
                                             const std::string& appId) override;
    ndk::ScopedAStatus supplyIccPinForApp(int32_t serial, const std::string& pin,
                                          const std::string& aid) override;
    ndk::ScopedAStatus supplyIccPukForApp(int32_t serial, const std::string& puk,
                                          const std::string& pin,
                                          const std::string& aid) override;
    // worker thread
    SimState poll();          // CPIN?, and the card's ICCID / USIM AID once ready
    void stateChanged();      // re-poll + simStatusChanged
    void onUrc(const std::string& line);
    void onStk(const std::string& line);  // +STKPCI

  private:
    sim::CardStatus cardStatus();
    // tries left: 0 PIN, 1 PIN2, 2 PUK, 3 PUK2 (AT+EPINC), -1 unknown
    int retries(int which);
    sim::IccIoResult transmit(int channel, const sim::SimApdu& apdu, AtResponse* r);
    AtResponse envelope(const std::string& contents, sim::IccIoResult* res);
    // the SIM's contacts: selects the storage, fills range / lengths / used
    bool phonebook(sim::PhonebookCapacity* cap);
    int mPbFirst = 1, mPbLast = 0;
    Modem* mModem;
};

class RadioNetwork : public network::RadioNetworkBase {
  public:
    explicit RadioNetwork(Modem* m) : mModem(m) {}
    ndk::ScopedAStatus getAllowedNetworkTypesBitmap(int32_t serial) override;
    ndk::ScopedAStatus getBarringInfo(int32_t serial) override;
    ndk::ScopedAStatus getCellInfoList(int32_t serial) override;
    ndk::ScopedAStatus getDataRegistrationState(int32_t serial) override;
    ndk::ScopedAStatus getImsRegistrationState(int32_t serial) override;
    ndk::ScopedAStatus getNetworkSelectionMode(int32_t serial) override;
    ndk::ScopedAStatus getOperator(int32_t serial) override;
    ndk::ScopedAStatus getSignalStrength(int32_t serial) override;
    ndk::ScopedAStatus getSystemSelectionChannels(int32_t serial) override;
    ndk::ScopedAStatus getUsageSetting(int32_t serial) override;
    ndk::ScopedAStatus getVoiceRegistrationState(int32_t serial) override;
    ndk::ScopedAStatus setAllowedNetworkTypesBitmap(int32_t serial,
                                                    int32_t networkTypeBitmap) override;
    ndk::ScopedAStatus setCellInfoListRate(int32_t serial, int32_t rate) override;
    ndk::ScopedAStatus setIndicationFilter(int32_t serial, int32_t indicationFilter) override;
    ndk::ScopedAStatus setLinkCapacityReportingCriteria(
            int32_t serial, int32_t hysteresisMs, int32_t hysteresisDlKbps,
            int32_t hysteresisUlKbps, const std::vector<int32_t>& thresholdsDownlinkKbps,
            const std::vector<int32_t>& thresholdsUplinkKbps,
            aidlr::AccessNetwork accessNetwork) override;
    ndk::ScopedAStatus setLocationUpdates(int32_t serial, bool enable) override;
    ndk::ScopedAStatus setNetworkSelectionModeAutomatic(int32_t serial) override;
    ndk::ScopedAStatus setSignalStrengthReportingCriteria(
            int32_t serial,
            const std::vector<network::SignalThresholdInfo>& signalThresholdInfos) override;
    ndk::ScopedAStatus setSuppServiceNotifications(int32_t serial, bool enable) override;
    ndk::ScopedAStatus setSystemSelectionChannels(
            int32_t serial, bool specifyChannels,
            const std::vector<network::RadioAccessSpecifier>& specifiers) override;
    ndk::ScopedAStatus setUsageSetting(int32_t serial, network::UsageSetting usageSetting) override;
    // worker thread
    void onUrc(const std::string& line);
    // registration as +CREG / +CEREG / +CGREG report it, for the other parts
    bool dataRegistered() const { return mDataReg.registered(); }
    bool onLte() const { return mDataReg.act >= 7; }
    void imsChanged();  // the MD's IMS registration came or went
    std::string state() const;

  private:
    struct Reg {
        int stat = 0, act = -1, lac = -1, ci = -1, cause = -1;
        bool registered() const { return stat == 1 || stat == 5; }
    };
    static Reg parseReg(const std::string& payload);  // after "+CxREG: "
    Reg query(const char* cmd, const char* prefix);
    network::RegStateResult regState(const Reg& r, bool data);
    network::CellIdentity cellIdentity(const Reg& r);
    void refreshOperator();
    network::SignalStrength signal();
    void parseEcsq(const std::string& payload);

    Modem* mModem;
    Reg mVoiceReg, mDataReg;
    std::string mOpLong, mOpShort, mOpNumeric;
    int mSelectionMode = 0;
    int mAllowedTypes = 0;
    network::SignalStrength mSignal;
    bool mHaveSignal = false;
    bool mSignalReports = true;   // +ECSQ on (Modem::init), setIndicationFilter
};

/*
 * Packet data: PDNs on the links of cezanne_ccci's DPMAIF (wwan0, and
 * further ones made as needed: an MMS context next to the internet one).
 * Data is allowed with MIUI's AT+EDALLOW=2,1 at radio on (without it
 * activations fail, CME 5873; with it the MD brings the internet context up
 * by itself). A context goes up with AT+CGACT and is served on one of the
 * MD's interfaces, which it tells as MIUI's RIL asks: AT+EPDN=<cid>,"ifst",
 * <16 + address family> -> "+EAPNINFO: EPDN, ..., <id>, ..." (the id is
 * acknowledged as up on the agent channel, see Radio::interfaceState) ->
 * "+EPDN: <cid>, "new", <rat>, <id = t * 100 + n>, ...": interface n.
 * wwan0 is pointed there (md_interface) or a link is made on it; address /
 * DNS from +CGPADDR / +CGCONTRDP. The HAL brings the link up and addresses
 * it, the framework routes.
 */
class RadioData : public data::RadioDataBase {
  public:
    explicit RadioData(Modem* m) : mModem(m) {}
    ndk::ScopedAStatus deactivateDataCall(int32_t serial, int32_t cid,
                                          data::DataRequestReason reason) override;
    ndk::ScopedAStatus getDataCallList(int32_t serial) override;
    ndk::ScopedAStatus setDataAllowed(int32_t serial, bool allow) override;
    ndk::ScopedAStatus setDataProfile(int32_t serial,
                                      const std::vector<data::DataProfileInfo>& profiles) override;
    ndk::ScopedAStatus setInitialAttachApn(
            int32_t serial, const std::optional<data::DataProfileInfo>& dataProfileInfo) override;
    ndk::ScopedAStatus setupDataCall(int32_t serial, aidlr::AccessNetwork accessNetwork,
                                     const data::DataProfileInfo& dataProfileInfo,
                                     bool roamingAllowed, data::DataRequestReason reason,
                                     const std::vector<data::LinkAddress>& addresses,
                                     const std::vector<std::string>& dnses, int32_t pduSessionId,
                                     const std::optional<data::SliceInfo>& sliceInfo,
                                     bool matchAllRuleAllowed) override;
    void onApnInfo(const std::string& line);  // reader thread: the interface id to acknowledge
    void syncApns();  // worker thread: the framework's profiles into the MD's APN table
    void onUrc(const std::string& line);  // worker thread: PDN gone (+EIF ifdown, +CGEV)
    void radioOff();                      // worker thread
    std::string state();                  // worker thread
    std::string linkTest();               // worker thread

  private:
    struct Call {
        int cid = -1, iface = 0;  // the MD's context and its interface there
        std::string ifname;       // our link on that interface
        std::string apn;
        data::PdpProtocolType type = data::PdpProtocolType::IP;
        std::vector<data::LinkAddress> addresses;
        std::vector<std::string> dnses, pcscf;
        int mtu = 0;
    };
    data::SetupDataCallResult result(const Call& c);
    data::SetupDataCallResult failure(data::DataCallFailCause cause);
    std::vector<data::SetupDataCallResult> list();
    void readCall(Call& c);
    std::string linkFor(int iface);
    void drop(int cid, bool tell);

    Modem* mModem;
    std::map<int, Call> mCalls;  // by cid
    int interfaceOf(int cid, const std::string& pdpType);
    std::vector<data::DataProfileInfo> mProfiles;  // the framework's, for the MD's APN table
    std::vector<data::DataProfileInfo> mSynced;   // what the MD's table holds
};

/*
 * SMS in PDU mode: new messages stored on the SIM and announced (+CMTI),
 * then read, handed to the framework and deleted (CNMI=2,1,0,0,0; no +CNMA).
 */
class RadioMessaging : public messaging::RadioMessagingBase {
  public:
    explicit RadioMessaging(Modem* m) : mModem(m) {}
    ndk::ScopedAStatus acknowledgeLastIncomingGsmSms(
            int32_t serial, bool success, messaging::SmsAcknowledgeFailCause cause) override;
    ndk::ScopedAStatus getGsmBroadcastConfig(int32_t serial) override;
    ndk::ScopedAStatus getSmscAddress(int32_t serial) override;
    ndk::ScopedAStatus reportSmsMemoryStatus(int32_t serial, bool available) override;
    ndk::ScopedAStatus sendSms(int32_t serial, const messaging::GsmSmsMessage& message) override;
    ndk::ScopedAStatus sendSmsExpectMore(int32_t serial,
                                         const messaging::GsmSmsMessage& message) override;
    ndk::ScopedAStatus setGsmBroadcastActivation(int32_t serial, bool activate) override;
    ndk::ScopedAStatus setGsmBroadcastConfig(
            int32_t serial, const std::vector<messaging::GsmBroadcastSmsConfigInfo>& configInfo) override;
    ndk::ScopedAStatus setSmscAddress(int32_t serial, const std::string& smsc) override;
    // worker thread
    bool wanted() const;  // persist.vendor.radio.volte
    void simReady();
    void simRemoved() { mSetUp = false; mAckPending = 0; }  // hot swap: a new card is set up again
    void onUrc(const std::string& line, const std::string& pdu);

  private:
    void send(int32_t serial, const messaging::GsmSmsMessage& message, bool more);
    Modem* mModem;
    bool mSetUp = false;
    int mAckPending = 0;  // routed messages (+CMT / +CDS) waiting for +CNMA
};

/*
 * Circuit switched calls (CSFB from LTE; no IMS yet): ATD / ATA / +CHLD,
 * the call list from +CLCC, every call progress report (+ECPI, RING,
 * +CLIP, NO CARRIER, ...) as callStateChanged; USSD over +CUSD. The speech
 * path is the audio HAL's.
 */
class RadioVoice : public voice::RadioVoiceBase {
  public:
    explicit RadioVoice(Modem* m) : mModem(m) {}
    ndk::ScopedAStatus handleStkCallSetupRequestFromSim(int32_t serial, bool accept) override;
    ndk::ScopedAStatus acceptCall(int32_t serial) override;
    ndk::ScopedAStatus cancelPendingUssd(int32_t serial) override;
    ndk::ScopedAStatus conference(int32_t serial) override;
    ndk::ScopedAStatus dial(int32_t serial, const voice::Dial& dialInfo) override;
    ndk::ScopedAStatus emergencyDial(int32_t serial, const voice::Dial& dialInfo,
                                     int32_t categories, const std::vector<std::string>& urns,
                                     voice::EmergencyCallRouting routing,
                                     bool hasKnownUserIntentEmergency, bool isTesting) override;
    ndk::ScopedAStatus exitEmergencyCallbackMode(int32_t serial) override;
    ndk::ScopedAStatus explicitCallTransfer(int32_t serial) override;
    ndk::ScopedAStatus getCallWaiting(int32_t serial, int32_t serviceClass) override;
    ndk::ScopedAStatus getClip(int32_t serial) override;
    ndk::ScopedAStatus getClir(int32_t serial) override;
    ndk::ScopedAStatus getCurrentCalls(int32_t serial) override;
    ndk::ScopedAStatus getLastCallFailCause(int32_t serial) override;
    ndk::ScopedAStatus getMute(int32_t serial) override;
    ndk::ScopedAStatus getTtyMode(int32_t serial) override;
    ndk::ScopedAStatus hangup(int32_t serial, int32_t gsmIndex) override;
    ndk::ScopedAStatus hangupForegroundResumeBackground(int32_t serial) override;
    ndk::ScopedAStatus hangupWaitingOrBackground(int32_t serial) override;
    ndk::ScopedAStatus rejectCall(int32_t serial) override;
    ndk::ScopedAStatus sendDtmf(int32_t serial, const std::string& s) override;
    ndk::ScopedAStatus sendUssd(int32_t serial, const std::string& ussd) override;
    ndk::ScopedAStatus separateConnection(int32_t serial, int32_t gsmIndex) override;
    ndk::ScopedAStatus setCallWaiting(int32_t serial, bool enable, int32_t serviceClass) override;
    ndk::ScopedAStatus setClir(int32_t serial, int32_t status) override;
    ndk::ScopedAStatus setMute(int32_t serial, bool enable) override;
    ndk::ScopedAStatus setTtyMode(int32_t serial, voice::TtyMode mode) override;
    ndk::ScopedAStatus startDtmf(int32_t serial, const std::string& s) override;
    ndk::ScopedAStatus stopDtmf(int32_t serial) override;
    ndk::ScopedAStatus switchWaitingOrHoldingAndActive(int32_t serial) override;
    // worker thread
    void init();
    void onUrc(const std::string& line);
    static bool isUrc(const std::string& line);

  private:
    // an AT command whose only answer is OK / an error, answered with respond(info)
    void simple(int32_t serial, const std::string& cmd,
                std::function<void(const RadioResponseInfo&)> respond, int timeoutMs = 30000);
    Modem* mModem;
    bool mMuted = false;
};

}  // namespace cezanne::radio
