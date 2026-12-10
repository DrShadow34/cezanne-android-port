#define LOG_TAG "cezanne-radio"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "Radio.h"

#include <signal.h>

using namespace cezanne::radio;

template <typename T>
static void publish(const std::shared_ptr<T>& hal, const char* instance) {
    std::string name = std::string(T::descriptor) + "/" + instance;
    binder_status_t s = AServiceManager_addService(hal->asBinder().get(), name.c_str());
    CHECK_EQ(s, STATUS_OK) << name;
}

int main(int, char** argv) {
    // the framework's telephony logs are in the radio buffer too
    ::android::base::InitLogging(argv, ::android::base::LogdLogger(::android::base::RADIO));
    // a dumpsys that gave up has closed its pipe
    signal(SIGPIPE, SIG_IGN);
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    auto* radio = new Radio;
    auto cfg = ndk::SharedRefBase::make<RadioConfig>(radio);
    // the HAL objects live as long as the process (the modems point at them)
    static std::vector<std::shared_ptr<ndk::ICInterface>> keep;
    for (int i = 0; i < Radio::kSlots; i++) {
        Modem* m = radio->slots[i].get();
        auto mdm = ndk::SharedRefBase::make<RadioModem>(m);
        auto sim = ndk::SharedRefBase::make<RadioSim>(m);
        auto net = ndk::SharedRefBase::make<RadioNetwork>(m);
        auto dat = ndk::SharedRefBase::make<RadioData>(m);
        auto msg = ndk::SharedRefBase::make<RadioMessaging>(m);
        auto voc = ndk::SharedRefBase::make<RadioVoice>(m);
        m->config = cfg.get();
        m->modem = mdm.get();
        m->sim = sim.get();
        m->network = net.get();
        m->data = dat.get();
        m->messaging = msg.get();
        m->voice = voc.get();
        std::string slot = "slot" + std::to_string(i + 1);
        publish(mdm, slot.c_str());
        publish(sim, slot.c_str());
        publish(net, slot.c_str());
        publish(dat, slot.c_str());
        publish(msg, slot.c_str());
        publish(voc, slot.c_str());
        keep.insert(keep.end(), {mdm, sim, net, dat, msg, voc});
    }
    keep.push_back(cfg);
    publish(cfg, "default");
    radio->start();
    LOG(INFO) << "radio HAL up";
    ABinderProcess_joinThreadPool();
    return 1;
}
