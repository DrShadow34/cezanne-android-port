// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * czvd: FFmpeg's decoders with the VA-API hwaccel on cezanne's VA driver
 * (see czvd.h). The VA display is the GPU's render node with the driver
 * named explicitly (libva would pick it by the DRM driver: panfrost); the
 * driver finds cezanne-vdec itself. Decoded VA surfaces are linear NV12 /
 * P010 (the driver detiles the hardware's MM21) and are mapped for the
 * caller, no copy here.
 */
#include "czvd.h"

#include <android/log.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>

#define TAG "czvd"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define RENDER_NODE "/dev/dri/renderD128"

struct czvd {
	AVCodecContext *ctx;
	AVBufferRef *hw;		/* VA-API device, NULL: software only */
	AVPacket *pkt;
	AVFrame *frame;			/* as decoded */
	AVFrame *next, *held;		/* see take_frame() */
	int have_held, eos;
	AVFrame *mapped;		/* a hardware frame mapped for the CPU */
	int codec;
	int logged;			/* hardware / software said once */
};

static const enum AVCodecID kCodecs[] = {
	[CZVD_H264] = AV_CODEC_ID_H264,
	[CZVD_HEVC] = AV_CODEC_ID_HEVC,
	[CZVD_VP8] = AV_CODEC_ID_VP8,
	[CZVD_VP9] = AV_CODEC_ID_VP9,
	[CZVD_AV1] = AV_CODEC_ID_AV1,
};

static void log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
	if (level > AV_LOG_INFO)
		return;
	char line[1024];
	int prefix = 1;
	av_log_format_line(avcl, level, fmt, vl, line, sizeof(line), &prefix);
	size_t n = strlen(line);
	while (n && line[n - 1] == '\n')
		line[--n] = 0;
	if (!n)
		return;
	int prio = level <= AV_LOG_ERROR ? ANDROID_LOG_ERROR :
		   level <= AV_LOG_WARNING ? ANDROID_LOG_WARN : ANDROID_LOG_INFO;
	__android_log_print(prio, TAG, "%s", line);
}

int czvd_hardware(void)
{
	DIR *dir = opendir("/sys/class/video4linux");
	if (!dir)
		return 0;
	int found = 0;
	struct dirent *e;
	while (!found && (e = readdir(dir))) {
		if (strncmp(e->d_name, "video", 5))
			continue;
		char path[300], name[64] = "";
		snprintf(path, sizeof(path), "/sys/class/video4linux/%s/name", e->d_name);
		FILE *f = fopen(path, "re");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f))
			found = !strncmp(name, "cezanne-vdec", 12);
		fclose(f);
	}
	closedir(dir);
	return found;
}

static enum AVPixelFormat get_format(AVCodecContext *ctx, const enum AVPixelFormat *fmts)
{
	struct czvd *d = ctx->opaque;
	const enum AVPixelFormat *p;

	if (d->hw)
		for (p = fmts; *p != AV_PIX_FMT_NONE; p++)
			if (*p == AV_PIX_FMT_VAAPI)
				return *p;
	/* the hwaccel refused the stream (or there is none): software */
	for (p = fmts; *p != AV_PIX_FMT_NONE; p++) {
		const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(*p);
		if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
			return *p;
	}
	return AV_PIX_FMT_NONE;
}

struct czvd *czvd_open(int codec)
{
	if (codec < 0 || codec > CZVD_AV1)
		return NULL;
	av_log_set_callback(log_cb);

	struct czvd *d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->codec = codec;

	if (czvd_hardware()) {
		AVDictionary *opts = NULL;
		av_dict_set(&opts, "driver", "cezanne", 0);
		int r = av_hwdevice_ctx_create(&d->hw, AV_HWDEVICE_TYPE_VAAPI, RENDER_NODE, opts, 0);
		av_dict_free(&opts);
		if (r < 0) {
			LOGE("VA-API device: %s", av_err2str(r));
			d->hw = NULL;
		}
	}
	if (!d->hw && codec == CZVD_AV1) {
		LOGE("AV1 needs the hardware decoder");
		goto fail;
	}

	const AVCodec *c = avcodec_find_decoder(kCodecs[codec]);
	if (!c)
		goto fail;
	d->ctx = avcodec_alloc_context3(c);
	d->pkt = av_packet_alloc();
	d->frame = av_frame_alloc();
	d->next = av_frame_alloc();
	d->held = av_frame_alloc();
	d->mapped = av_frame_alloc();
	if (!d->ctx || !d->pkt || !d->frame || !d->mapped)
		goto fail;
	d->ctx->opaque = d;
	d->ctx->get_format = get_format;
	if (d->hw) {
		d->ctx->hw_device_ctx = av_buffer_ref(d->hw);
		/* one request at a time in the driver; frames we hold: a few */
		d->ctx->thread_count = 1;
		d->ctx->extra_hw_frames = 5;
	} else {
		d->ctx->thread_count = 0;	/* software: all cores */
	}
	int r = avcodec_open2(d->ctx, c, NULL);
	if (r < 0) {
		LOGE("open %s: %s", c->name, av_err2str(r));
		goto fail;
	}
	LOGI("%s decoder open (%s)", c->name, d->hw ? "VA-API" : "software");
	return d;
fail:
	czvd_close(d);
	return NULL;
}

static int errno_of(int r)
{
	if (r == AVERROR(EAGAIN))
		return -EAGAIN;
	if (r == AVERROR_EOF)
		return -ENODATA;
	if (r == AVERROR(ENOMEM))
		return -ENOMEM;
	return r < 0 && r > -4096 ? r : -EIO;
}

int czvd_send(struct czvd *d, const uint8_t *data, int size, int64_t pts)
{
	if (!size)
		return 0;
	/* not reference counted: FFmpeg copies it (with its padding) */
	av_packet_unref(d->pkt);
	d->pkt->data = (uint8_t *)data;
	d->pkt->size = size;
	d->pkt->pts = pts;
	d->pkt->dts = AV_NOPTS_VALUE;
	int r = avcodec_send_packet(d->ctx, d->pkt);
	d->pkt->data = NULL;
	d->pkt->size = 0;
	return r < 0 ? errno_of(r) : 0;
}

int czvd_send_eos(struct czvd *d)
{
	d->eos = 1;
	int r = avcodec_send_packet(d->ctx, NULL);
	return r < 0 && r != AVERROR_EOF ? errno_of(r) : 0;
}

static int format_of(enum AVPixelFormat f)
{
	switch (f) {
	case AV_PIX_FMT_NV12: return CZVD_NV12;
	case AV_PIX_FMT_P010: return CZVD_P010;
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P: return CZVD_I420;
	case AV_PIX_FMT_YUV420P10: return CZVD_I420P10;
	default: return -1;
	}
}

/*
 * The next picture into d->frame. FFmpeg hands a hardware picture out when
 * it has given it to the hardware, and mapping it waits for the decode and
 * then detiles it: with one picture after the other the hardware idles
 * while the CPU works and the other way round (3840x2160: 8 ms + 8 ms, 45
 * pictures a second from a stream of 60). So above 1080p a hardware
 * picture is held back until the following one is with the hardware (or
 * the stream ends), and the two run side by side.
 */
static int take_frame(struct czvd *d)
{
	int r = avcodec_receive_frame(d->ctx, d->next);

	if (!r) {
		if (d->have_held) {
			av_frame_move_ref(d->frame, d->held);
			av_frame_move_ref(d->held, d->next);
		} else if (d->next->format == AV_PIX_FMT_VAAPI && !d->eos &&
			   d->next->width * d->next->height > 1920 * 1088) {
			av_frame_move_ref(d->held, d->next);
			d->have_held = 1;
			return AVERROR(EAGAIN);
		} else {
			av_frame_move_ref(d->frame, d->next);
		}
		return 0;
	}
	if (d->have_held && (d->eos || r != AVERROR(EAGAIN))) {
		av_frame_move_ref(d->frame, d->held);
		d->have_held = 0;
		return 0;
	}
	return r;
}

int czvd_receive(struct czvd *d, struct czvd_frame *f)
{
	memset(f, 0, sizeof(*f));
	int r = take_frame(d);
	if (r < 0)
		return errno_of(r);

	AVFrame *src = d->frame;
	if (d->frame->format == AV_PIX_FMT_VAAPI) {
		const AVHWFramesContext *fc = (const AVHWFramesContext *)d->frame->hw_frames_ctx->data;
		d->mapped->format = fc->sw_format;
		/*
		 * DIRECT: the surface's own memory (vaDeriveImage). Without
		 * it FFmpeg takes a new image buffer and vaGetImage for every
		 * frame: 3 MB of fresh pages and a copy, half of the decoder
		 * thread's time on a 1080p stream at 120 fps.
		 */
		r = av_hwframe_map(d->mapped, d->frame, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT);
		if (r < 0) {
			av_frame_unref(d->mapped);
			d->mapped->format = fc->sw_format;
			r = av_hwframe_map(d->mapped, d->frame, AV_HWFRAME_MAP_READ);
		}
		if (r < 0) {
			av_frame_unref(d->mapped);
			d->mapped->format = fc->sw_format;
			r = av_hwframe_transfer_data(d->mapped, d->frame, 0);
		}
		if (r < 0) {
			LOGE("mapping a decoded surface: %s", av_err2str(r));
			av_frame_unref(d->mapped);
			av_frame_unref(d->frame);
			return -EIO;
		}
		src = d->mapped;
		f->hw = 1;
	}
	f->format = format_of(src->format);
	if (f->format < 0) {
		LOGE("unsupported output format %s", av_get_pix_fmt_name(src->format));
		czvd_release(d, f);
		return -ENOTSUP;
	}
	if (!d->logged) {
		LOGI("%dx%d %s, %s", d->frame->width, d->frame->height,
		     av_get_pix_fmt_name(src->format), f->hw ? "hardware" : "software");
		d->logged = 1;
	}
	f->width = d->frame->width;
	f->height = d->frame->height;
	f->pts = d->frame->pts != AV_NOPTS_VALUE ? d->frame->pts : d->frame->best_effort_timestamp;
	for (int i = 0; i < 3; i++) {
		f->data[i] = src->data[i];
		f->stride[i] = src->linesize[i];
	}
	f->range = d->frame->color_range;
	f->primaries = d->frame->color_primaries;
	f->transfer = d->frame->color_trc;
	f->matrix = d->frame->colorspace;
	f->priv = d;
	return 0;
}

void czvd_release(struct czvd *d, struct czvd_frame *f)
{
	av_frame_unref(d->mapped);
	av_frame_unref(d->frame);
	if (f)
		f->priv = NULL;
}

void czvd_flush(struct czvd *d)
{
	av_frame_unref(d->mapped);
	av_frame_unref(d->frame);
	av_frame_unref(d->held);
	d->have_held = d->eos = 0;
	avcodec_flush_buffers(d->ctx);
}

int czvd_delay(struct czvd *d)
{
	/* and the picture held back */
	return d->ctx ? d->ctx->has_b_frames + 1 : 0;
}

void czvd_close(struct czvd *d)
{
	if (!d)
		return;
	av_frame_free(&d->mapped);
	av_frame_free(&d->frame);
	av_frame_free(&d->next);
	av_frame_free(&d->held);
	av_packet_free(&d->pkt);
	avcodec_free_context(&d->ctx);
	av_buffer_unref(&d->hw);
	free(d);
}
