#define LOG_TAG "cezanne-ai"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>
#include <signal.h>

#include "Ai.h"

int main() {
    /* exited workers are reaped by the kernel */
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();
    auto ai = ndk::SharedRefBase::make<cezanne::ai::Ai>();
    const std::string instance = std::string(cezanne::ai::Ai::descriptor) + "/default";
    if (AServiceManager_addService(ai->asBinder().get(), instance.c_str()) != STATUS_OK) {
        ALOGE("cannot register %s", instance.c_str());
        return 1;
    }
    ALOGI("%s ready", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
