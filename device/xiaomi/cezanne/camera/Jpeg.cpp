#define LOG_TAG "cezanne.camera.jpeg"

#include "Jpeg.h"

#include <log/log.h>

#include <csetjmp>
#include <cstdio>
#include <vector>

#define JCS_EXTENSIONS 1
extern "C" {
#include <jpeglib.h>
}

namespace cezanne::camera {

namespace {

struct Dest {
    jpeg_destination_mgr mgr;
    uint8_t* buf;
    size_t cap;
    bool overflow;
};

void initDest(j_compress_ptr cinfo) {
    Dest* d = reinterpret_cast<Dest*>(cinfo->dest);
    d->mgr.next_output_byte = d->buf;
    d->mgr.free_in_buffer = d->cap;
}

boolean emptyDest(j_compress_ptr cinfo) {
    /* the whole buffer is full: the picture does not fit */
    Dest* d = reinterpret_cast<Dest*>(cinfo->dest);
    d->overflow = true;
    d->mgr.next_output_byte = d->buf;
    d->mgr.free_in_buffer = d->cap;
    return TRUE;
}

void termDest(j_compress_ptr) {}

struct Error {
    jpeg_error_mgr mgr;
    jmp_buf jump;
};

void onError(j_common_ptr cinfo) {
    char msg[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, msg);
    ALOGE("libjpeg: %s", msg);
    longjmp(reinterpret_cast<Error*>(cinfo->err)->jump, 1);
}

}  // namespace

ssize_t encodeJpeg(const uint8_t* rgba, size_t stride, int width, int height, int quality,
                   const uint8_t* app1, size_t app1Size, uint8_t* out, size_t cap) {
    jpeg_compress_struct cinfo;
    Error err;
    Dest dest = {};
    cinfo.err = jpeg_std_error(&err.mgr);
    err.mgr.error_exit = onError;
    if (setjmp(err.jump)) {
        jpeg_destroy_compress(&cinfo);
        return -1;
    }
    jpeg_create_compress(&cinfo);
    dest.mgr.init_destination = initDest;
    dest.mgr.empty_output_buffer = emptyDest;
    dest.mgr.term_destination = termDest;
    dest.buf = out;
    dest.cap = cap;
    cinfo.dest = &dest.mgr;

    cinfo.image_width = width;
    cinfo.image_height = height;
    cinfo.input_components = 4;
    cinfo.in_color_space = JCS_EXT_RGBX;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    cinfo.dct_method = JDCT_ISLOW;
    jpeg_start_compress(&cinfo, TRUE);
    if (app1 && app1Size) jpeg_write_marker(&cinfo, JPEG_APP0 + 1, app1, app1Size);

    std::vector<JSAMPROW> rows(16);
    while (cinfo.next_scanline < cinfo.image_height) {
        unsigned n = 0;
        for (; n < rows.size() && cinfo.next_scanline + n < cinfo.image_height; n++)
            rows[n] = const_cast<JSAMPROW>(rgba + (cinfo.next_scanline + n) * stride);
        jpeg_write_scanlines(&cinfo, rows.data(), n);
    }
    jpeg_finish_compress(&cinfo);
    size_t size = cap - dest.mgr.free_in_buffer;
    jpeg_destroy_compress(&cinfo);
    if (dest.overflow) {
        ALOGE("JPEG %dx%d larger than %zu bytes", width, height, cap);
        return -1;
    }
    return size;
}

}  // namespace cezanne::camera
