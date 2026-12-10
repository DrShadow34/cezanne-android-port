#define LOG_TAG "android.hardware.gnss-service.cezanne"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "Gnss.h"

using aidl::android::hardware::gnss::Gnss;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    ABinderProcess_startThreadPool();
    auto gnss = ndk::SharedRefBase::make<Gnss>();
    const std::string instance = std::string(Gnss::descriptor) + "/default";
    binder_status_t status =
            AServiceManager_addService(gnss->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK) << "cannot register " << instance;
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
