#define LOG_TAG "cezanne.camera"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <dirent.h>
#include <log/log.h>
#include <unistd.h>

#include <string>

#include "Provider.h"
#include "VendorTags.h"

using cezanne::camera::Provider;

/*
 * Raw bursts leave gigabytes in their directory when the process (or the
 * phone) goes down in the middle of one: nothing of an earlier life of
 * this service is of use, so the directory is emptied at every start.
 */
static void cleanBurstDirectory() {
    const char* dir = "/data/vendor/cezanne-camera";
    DIR* d = opendir(dir);
    if (!d) return;
    int removed = 0;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        const std::string path = std::string(dir) + "/" + e->d_name;
        if (!unlink(path.c_str())) removed++;
    }
    closedir(d);
    if (removed) ALOGI("%d leftover burst file(s) removed", removed);
}

int main() {
    cleanBurstDirectory();
    cezanne::camera::registerVendorTags();
    ABinderProcess_setThreadPoolMaxThreadCount(6);
    ABinderProcess_startThreadPool();

    auto provider = ndk::SharedRefBase::make<Provider>();
    if (!provider->initialize()) {
        ALOGE("no cameras");
        return 1;
    }
    const std::string instance = std::string(Provider::descriptor) + "/internal/0";
    binder_status_t st = AServiceManager_addService(provider->asBinder().get(), instance.c_str());
    if (st != STATUS_OK) {
        ALOGE("addService %s: %d", instance.c_str(), st);
        return 1;
    }
    ALOGI("%s ready", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
