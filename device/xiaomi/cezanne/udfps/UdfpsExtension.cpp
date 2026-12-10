/*
 * SurfaceFlinger's UDFPS extension (LineageOS): SystemUI's dim layer around
 * the fingerprint spot gets a flag in the z order it has for the composer.
 * drm_hwcomposer (HwcLayer::kFodDimZFlag) puts the panel in its fingerprint
 * brightness for exactly the frames that have the layer.
 */
#include <compositionengine/UdfpsExtension.h>

uint32_t getUdfpsDimZOrder(uint32_t z) {
    return z | 0x40000000U;
}

uint32_t getUdfpsZOrder(uint32_t z, bool) {
    return z;
}

uint64_t getUdfpsUsageBits(uint64_t usageBits, bool) {
    return usageBits;
}
