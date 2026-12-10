/*
 * czvd: video decoding on the Redmi K30 Ultra for the Codec2 HAL. The
 * hardware (cezanne-vdec, V4L2 stateless: H.264, HEVC, VP8, VP9, AV1)
 * through FFmpeg's VA-API hwaccel and cezanne-linux-port's VA driver;
 * FFmpeg's own decoders take over where the hardware cannot (H.264, HEVC,
 * VP8, VP9 profiles it lacks; AV1 is hardware only). C API, so FFmpeg and
 * libva stay inside libczvd.so.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CZVD_API __attribute__((visibility("default")))

enum czvd_codec { CZVD_H264, CZVD_HEVC, CZVD_VP8, CZVD_VP9, CZVD_AV1 };

enum czvd_format {
	CZVD_NV12,		/* planes 0 (Y), 1 (UV interleaved) */
	CZVD_P010,		/* NV12 with 16-bit samples, the value in the top 10 bits */
	CZVD_I420,		/* planes 0, 1, 2 (Y, U, V) */
	CZVD_I420P10,		/* I420 with 16-bit samples, the value in the low 10 bits */
};

struct czvd_frame {
	int width, height;		/* visible */
	int format;			/* enum czvd_format */
	int64_t pts;			/* as sent with the packet */
	const uint8_t *data[3];
	int stride[3];			/* bytes */
	int hw;				/* decoded by the hardware */
	/* colour: ISO/IEC 23091-4 code points (2: unspecified); range 0
	 * unspecified, 1 limited, 2 full */
	int range, primaries, transfer, matrix;
	void *priv;
};

struct czvd;

/* 1 if the hardware decoder is there (cezanne-vdec loaded) */
CZVD_API int czvd_hardware(void);

/* NULL on failure (AV1 without the hardware, out of memory) */
CZVD_API struct czvd *czvd_open(int codec);

/*
 * One access unit (H.264 / HEVC: Annex B; out-of-band parameter sets may
 * come as packets of their own). 0; -EAGAIN: receive frames first; -errno.
 */
CZVD_API int czvd_send(struct czvd *d, const uint8_t *data, int size, int64_t pts);

/* no more input: the frames held back come out, then -ENODATA */
CZVD_API int czvd_send_eos(struct czvd *d);

/*
 * 0: *f holds a frame until czvd_release(); -EAGAIN: needs input;
 * -ENODATA: end of stream; -errno: a decoding error
 */
CZVD_API int czvd_receive(struct czvd *d, struct czvd_frame *f);
CZVD_API void czvd_release(struct czvd *d, struct czvd_frame *f);

/* drops what is in flight (seek, a new stream after the end) */
CZVD_API void czvd_flush(struct czvd *d);
CZVD_API void czvd_close(struct czvd *d);

/* frames the decoder may hold back for reordering (0 until known) */
CZVD_API int czvd_delay(struct czvd *d);

#ifdef __cplusplus
}
#endif
