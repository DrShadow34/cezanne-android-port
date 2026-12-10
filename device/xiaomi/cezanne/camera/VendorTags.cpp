#define LOG_TAG "cezanne.camera"

#include "VendorTags.h"

#include <system/camera_metadata.h>
#include <system/camera_vendor_tags.h>

namespace cezanne::camera {

namespace {

const struct {
    const char* name;
    int type;
} kTags[] = {
        {"mode", TYPE_INT32},
        {"state", TYPE_INT32},
        {"frames", TYPE_INT32},
        {"capacityMs", TYPE_INT32},
};
const char* const kIspTags[] = {"style", "tone", "denoise", "sharpen", "zoom2"};

bool burst(uint32_t tag) {
    return tag >= kTagBurstMode && tag < kTagBurstEnd;
}
bool isp(uint32_t tag) {
    return tag >= kTagIspStyle && tag < kTagIspEnd;
}

int tagCount(const vendor_tag_ops_t*) {
    return (kTagBurstEnd - kTagBurstMode) + (kTagIspEnd - kTagIspStyle);
}
void allTags(const vendor_tag_ops_t*, uint32_t* out) {
    for (uint32_t t = kTagBurstMode; t < kTagBurstEnd; t++) *out++ = t;
    for (uint32_t t = kTagIspStyle; t < kTagIspEnd; t++) *out++ = t;
}
const char* sectionName(const vendor_tag_ops_t*, uint32_t tag) {
    return burst(tag) ? kBurstSection : isp(tag) ? kIspSection : nullptr;
}
const char* tagName(const vendor_tag_ops_t*, uint32_t tag) {
    return burst(tag) ? kTags[tag - kTagBurstMode].name
                      : isp(tag) ? kIspTags[tag - kTagIspStyle] : nullptr;
}
int tagType(const vendor_tag_ops_t*, uint32_t tag) {
    return burst(tag) ? kTags[tag - kTagBurstMode].type : isp(tag) ? TYPE_INT32 : -1;
}

vendor_tag_ops_t gOps = {tagCount, allTags, sectionName, tagName, tagType, {}};

}  // namespace

void registerVendorTags() {
    set_camera_metadata_vendor_ops(&gOps);
}

}  // namespace cezanne::camera
