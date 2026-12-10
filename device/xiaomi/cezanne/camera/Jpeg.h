#pragma once

#include <sys/types.h>

#include <cstddef>
#include <cstdint>

namespace cezanne::camera {

/*
 * RGBA (R, G, B, x bytes) -> baseline JPEG in out[0..cap), with app1 (the
 * EXIF segment, may be null) right after SOI. Returns the JPEG's size, or
 * -1 if it did not fit / failed.
 */
ssize_t encodeJpeg(const uint8_t* rgba, size_t stride, int width, int height, int quality,
                   const uint8_t* app1, size_t app1Size, uint8_t* out, size_t cap);

}  // namespace cezanne::camera
