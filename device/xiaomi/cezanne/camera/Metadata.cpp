#define LOG_TAG "cezanne.camera"

#include <system/camera_metadata.h>

#include "Common.h"

namespace cezanne::camera {

void toAidl(const camera_metadata_t* m, AidlMetadata* out) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(m);
    out->metadata.assign(p, p + get_camera_metadata_size(m));
}

bool fromAidl(const AidlMetadata& in, HalMetadata* out) {
    if (in.metadata.empty()) {
        out->clear();
        return true;
    }
    const camera_metadata_t* m = reinterpret_cast<const camera_metadata_t*>(in.metadata.data());
    size_t expected = in.metadata.size();
    if (validate_camera_metadata_structure(m, &expected) != ::android::OK) return false;
    *out = HalMetadata(clone_camera_metadata(m));
    return true;
}

}  // namespace cezanne::camera
