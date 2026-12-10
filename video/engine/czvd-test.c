// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * czvd-test: decode a file through czvd as the Codec2 HAL does (H.264 /
 * HEVC in Annex B), print each frame's MD5 over planar 4:2:0 (as ffmpeg's
 * "-f framemd5 -pix_fmt yuv420p" / "yuv420p10le" computes it) and the speed.
 *   czvd-test FILE [-n FRAMES] [-q]
 */
#include "czvd.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/md5.h>

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void md5_frame(const struct czvd_frame *f, char out[33])
{
	struct AVMD5 *m = av_md5_alloc();
	av_md5_init(m);
	const int w = f->width, h = f->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
	const int wide = f->format == CZVD_P010 || f->format == CZVD_I420P10;
	uint8_t *row = malloc((size_t)w * 2 + 16);
	for (int y = 0; y < h; y++) {
		const uint8_t *s = f->data[0] + (size_t)y * f->stride[0];
		if (f->format == CZVD_P010) {
			for (int x = 0; x < w; x++) {
				uint16_t v = ((const uint16_t *)s)[x] >> 6;
				row[2 * x] = v & 0xff;
				row[2 * x + 1] = v >> 8;
			}
			av_md5_update(m, row, w * 2);
		} else {
			av_md5_update(m, s, wide ? w * 2 : w);
		}
	}
	for (int p = 0; p < 2; p++) {
		for (int y = 0; y < ch; y++) {
			if (f->format == CZVD_NV12 || f->format == CZVD_P010) {
				const uint8_t *s = f->data[1] + (size_t)y * f->stride[1];
				for (int x = 0; x < cw; x++) {
					if (f->format == CZVD_NV12) {
						row[x] = s[2 * x + p];
					} else {
						uint16_t v = ((const uint16_t *)s)[2 * x + p] >> 6;
						row[2 * x] = v & 0xff;
						row[2 * x + 1] = v >> 8;
					}
				}
				av_md5_update(m, row, wide ? cw * 2 : cw);
			} else {
				av_md5_update(m, f->data[1 + p] + (size_t)y * f->stride[1 + p],
					      wide ? cw * 2 : cw);
			}
		}
	}
	uint8_t digest[16];
	av_md5_final(m, digest);
	av_free(m);
	free(row);
	for (int i = 0; i < 16; i++)
		sprintf(out + 2 * i, "%02x", digest[i]);
}

static struct czvd *d;
static long frames, hw, limit = -1;
static int quiet;

/* takes the frames that are ready; -ENODATA at the very end or the limit */
static int drain(void)
{
	struct czvd_frame f;
	int r;
	while ((r = czvd_receive(d, &f)) == 0) {
		if (!quiet) {
			char md5[33];
			md5_frame(&f, md5);
			printf("%ld pts %lld %dx%d fmt %d %s\n", frames, (long long)f.pts, f.width,
			       f.height, f.format, md5);
		}
		hw += f.hw;
		frames++;
		czvd_release(d, &f);
		if (limit >= 0 && frames >= limit)
			return -ENODATA;
	}
	return r;
}

int main(int argc, char **argv)
{
	const char *file = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc)
			limit = strtol(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "-q"))
			quiet = 1;
		else
			file = argv[i];
	}
	if (!file) {
		fprintf(stderr, "usage: czvd-test FILE [-n FRAMES] [-q]\n");
		return 2;
	}

	AVFormatContext *fmt = NULL;
	if (avformat_open_input(&fmt, file, NULL, NULL) < 0 ||
	    avformat_find_stream_info(fmt, NULL) < 0) {
		fprintf(stderr, "%s: cannot open\n", file);
		return 1;
	}
	int si = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (si < 0) {
		fprintf(stderr, "no video stream\n");
		return 1;
	}
	AVStream *st = fmt->streams[si];
	int codec;
	const char *bsf_name = NULL;
	switch (st->codecpar->codec_id) {
	case AV_CODEC_ID_H264: codec = CZVD_H264; bsf_name = "h264_mp4toannexb"; break;
	case AV_CODEC_ID_HEVC: codec = CZVD_HEVC; bsf_name = "hevc_mp4toannexb"; break;
	case AV_CODEC_ID_VP8: codec = CZVD_VP8; break;
	case AV_CODEC_ID_VP9: codec = CZVD_VP9; break;
	case AV_CODEC_ID_AV1: codec = CZVD_AV1; break;
	default:
		fprintf(stderr, "codec %s not handled\n", avcodec_get_name(st->codecpar->codec_id));
		return 1;
	}
	AVBSFContext *bsf = NULL;
	if (bsf_name) {
		av_bsf_alloc(av_bsf_get_by_name(bsf_name), &bsf);
		avcodec_parameters_copy(bsf->par_in, st->codecpar);
		bsf->time_base_in = st->time_base;
		av_bsf_init(bsf);
	}

	d = czvd_open(codec);
	if (!d) {
		fprintf(stderr, "czvd_open failed\n");
		return 1;
	}
	printf("%s: %s %dx%d, hardware decoder %s\n", file,
	       avcodec_get_name(st->codecpar->codec_id), st->codecpar->width,
	       st->codecpar->height, czvd_hardware() ? "present" : "absent");

	AVPacket *pkt = av_packet_alloc();
	long packets = 0;
	int eof = 0, err = 0;
	double t0 = now();

	while (!eof) {
		int r = av_read_frame(fmt, pkt);
		if (r < 0) {
			eof = 1;
			break;
		}
		if (pkt->stream_index != si) {
			av_packet_unref(pkt);
			continue;
		}
		if (bsf) {
			av_bsf_send_packet(bsf, pkt);
			while (av_bsf_receive_packet(bsf, pkt) == 0) {
				packets++;
				while ((r = czvd_send(d, pkt->data, pkt->size, packets)) == -EAGAIN)
					if ((r = drain()) == -ENODATA)
						goto done;
				if (r < 0 && r != -EAGAIN)
					fprintf(stderr, "packet %ld: send %d\n", packets, r);
				av_packet_unref(pkt);
				if ((r = drain()) == -ENODATA)
					goto done;
				if (r != -EAGAIN && r < 0 && ++err < 5)
					fprintf(stderr, "packet %ld: receive %d\n", packets, r);
			}
		} else {
			packets++;
			while ((r = czvd_send(d, pkt->data, pkt->size, packets)) == -EAGAIN)
				if ((r = drain()) == -ENODATA)
					goto done;
			av_packet_unref(pkt);
			if ((r = drain()) == -ENODATA)
				goto done;
			if (r != -EAGAIN && r < 0 && ++err < 5)
				fprintf(stderr, "packet %ld: receive %d\n", packets, r);
		}
	}
	czvd_send_eos(d);
	drain();
done:;
	double s = now() - t0;
	printf("%ld frames (%ld by the hardware) from %ld packets in %.2f s: %.1f fps\n", frames,
	       hw, packets, s, s > 0 ? frames / s : 0);
	czvd_close(d);
	av_packet_free(&pkt);
	av_bsf_free(&bsf);
	avformat_close_input(&fmt);
	return 0;
}
