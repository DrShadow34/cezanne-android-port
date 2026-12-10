/*
 * vendor.cezanne.media.c2-service: the hardware video codecs as Codec2
 * component stores: "default1" with the cezanne-vdec decoders
 * (DecodeComponent), "default" with external/v4l2_codec2's store, of which
 * only the H.264 encoder is enabled (ro.vendor.v4l2_codec2.*: cezanne-venc
 * is a V4L2 stateful encoder). One process: it has the camera group the
 * video nodes need.
 */
#define LOG_TAG "cezanne.c2.service"

#include "DecodeComponent.h"

#include <C2Component.h>
#include <C2Config.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <codec2/aidl/ComponentStore.h>
#include <log/log.h>
#include <util/C2InterfaceHelper.h>
#include <v4l2_codec2/v4l2/V4L2ComponentStore.h>

#include <atomic>
#include <csignal>
#include <cstring>

namespace cezanne::codec2 {
namespace {

constexpr char kInstance[] = "default1";
/* below the software codecs' rank: chosen first */
constexpr uint32_t kRank = 0x80;

class Store : public C2ComponentStore {
  public:
    Store() : mReflector(std::make_shared<C2ReflectorHelper>()), mInterface(mReflector) {
        for (const CodecInfo& info : decoders()) {
            auto t = std::make_shared<C2Component::Traits>();
            t->name = info.name;
            t->domain = C2Component::DOMAIN_VIDEO;
            t->kind = C2Component::KIND_DECODER;
            t->rank = kRank;
            t->mediaType = info.mediaType;
            mTraits.push_back(t);
        }
    }

    C2String getName() const override { return kInstance; }

    c2_status_t createComponent(C2String name,
                                std::shared_ptr<C2Component>* const component) override {
        const CodecInfo* info = find(name);
        if (!info) return C2_NOT_FOUND;
        *component = std::make_shared<DecodeComponent>(
                *info, mNextId++, DecodeComponent::makeIntf(*info, mReflector));
        return C2_OK;
    }

    c2_status_t createInterface(
            C2String name, std::shared_ptr<C2ComponentInterface>* const interface) override {
        const CodecInfo* info = find(name);
        if (!info) return C2_NOT_FOUND;
        *interface = DecodeComponent::makeInterface(*info, mNextId++, mReflector);
        return C2_OK;
    }

    std::vector<std::shared_ptr<const C2Component::Traits>> listComponents() override {
        return {mTraits.begin(), mTraits.end()};
    }

    c2_status_t copyBuffer(std::shared_ptr<C2GraphicBuffer>,
                           std::shared_ptr<C2GraphicBuffer>) override {
        return C2_OMITTED;
    }

    c2_status_t query_sm(const std::vector<C2Param*>& stackParams,
                         const std::vector<C2Param::Index>& heapParamIndices,
                         std::vector<std::unique_ptr<C2Param>>* const heapParams) const override {
        return mInterface.query(stackParams, heapParamIndices, C2_MAY_BLOCK, heapParams);
    }

    c2_status_t config_sm(const std::vector<C2Param*>& params,
                          std::vector<std::unique_ptr<C2SettingResult>>* const failures) override {
        return mInterface.config(params, C2_MAY_BLOCK, failures);
    }

    std::shared_ptr<C2ParamReflector> getParamReflector() const override { return mReflector; }

    c2_status_t querySupportedParams_nb(
            std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const override {
        return mInterface.querySupportedParams(params);
    }

    c2_status_t querySupportedValues_sm(
            std::vector<C2FieldSupportedValuesQuery>& fields) const override {
        return mInterface.querySupportedValues(fields, C2_MAY_BLOCK);
    }

  private:
    /* the store's own parameters: the linear input buffers from the system heap */
    class Interface : public C2InterfaceHelper {
      public:
        explicit Interface(const std::shared_ptr<C2ReflectorHelper>& helper)
            : C2InterfaceHelper(helper) {
            setDerivedInstance(this);
            addParameter(DefineParam(mIonUsageInfo, "ion-usage")
                                 .withDefault(new C2StoreIonUsageInfo())
                                 .withFields({
                                         C2F(mIonUsageInfo, usage).flags(
                                                 {C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE}),
                                         C2F(mIonUsageInfo, capacity).inRange(0, UINT32_MAX, 1024),
                                         C2F(mIonUsageInfo, heapMask).any(),
                                         C2F(mIonUsageInfo, allocFlags).flags({}),
                                         C2F(mIonUsageInfo, minAlignment).equalTo(0),
                                 })
                                 .withSetter(SetIonUsage)
                                 .build());
            addParameter(DefineParam(mDmaBufUsageInfo, "dmabuf-usage")
                                 .withDefault(C2StoreDmaBufUsageInfo::AllocShared(128))
                                 .withFields({
                                         C2F(mDmaBufUsageInfo, m.usage).flags(
                                                 {C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE}),
                                         C2F(mDmaBufUsageInfo, m.capacity).inRange(0, UINT32_MAX, 1024),
                                         C2F(mDmaBufUsageInfo, m.allocFlags).flags({}),
                                         C2F(mDmaBufUsageInfo, m.heapName).any(),
                                 })
                                 .withSetter(SetDmaBufUsage)
                                 .build());
        }

      private:
        static C2R SetIonUsage(bool, C2P<C2StoreIonUsageInfo>& me) {
            me.set().heapMask = ~0;
            me.set().allocFlags = 0;
            me.set().minAlignment = 0;
            return C2R::Ok();
        }
        static C2R SetDmaBufUsage(bool, C2P<C2StoreDmaBufUsageInfo>& me) {
            strncpy(me.set().m.heapName, "system", me.v.flexCount());
            me.set().m.allocFlags = 0;
            return C2R::Ok();
        }
        std::shared_ptr<C2StoreIonUsageInfo> mIonUsageInfo;
        std::shared_ptr<C2StoreDmaBufUsageInfo> mDmaBufUsageInfo;
    };

    const CodecInfo* find(const C2String& name) const {
        for (const CodecInfo& info : decoders())
            if (name == info.name) return &info;
        return nullptr;
    }

    std::shared_ptr<C2ReflectorHelper> mReflector;
    Interface mInterface;
    std::vector<std::shared_ptr<C2Component::Traits>> mTraits;
    std::atomic<c2_node_id_t> mNextId{1};
};

}  // namespace
}  // namespace cezanne::codec2

int main() {
    signal(SIGPIPE, SIG_IGN);
    ABinderProcess_setThreadPoolMaxThreadCount(8);
    ABinderProcess_startThreadPool();

    using namespace ::aidl::android::hardware::media::c2;
    auto add = [](std::shared_ptr<C2ComponentStore> impl, const char* instance) {
        if (!impl) {
            ALOGE("no store for %s", instance);
            return false;
        }
        std::shared_ptr<IComponentStore> store =
                ::ndk::SharedRefBase::make<utils::ComponentStore>(impl);
        const std::string name = std::string(IComponentStore::descriptor) + "/" + instance;
        if (AServiceManager_addService(store->asBinder().get(), name.c_str()) != EX_NONE) {
            ALOGE("cannot register %s", name.c_str());
            return false;
        }
        ALOGI("%s registered", name.c_str());
        // the binder object lives as long as the process: the service manager holds it
        static std::vector<std::shared_ptr<IComponentStore>> keep;
        keep.push_back(store);
        return true;
    };
    bool ok = add(std::make_shared<cezanne::codec2::Store>(), cezanne::codec2::kInstance);
    ok = add(android::V4L2ComponentStore::Create(), "default") && ok;
    if (!ok) ALOGE("not all stores registered");
    ABinderProcess_joinThreadPool();
    return 0;
}
