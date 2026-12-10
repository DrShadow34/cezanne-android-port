// SPDX-License-Identifier: Apache-2.0
/*
 * mctest: the Codec2 HAL through MediaCodec (NDK), as apps use it.
 *   mctest dec FILE [-n FRAMES] [-q] [-c CODEC]
 *       decodes the video track to ByteBuffers, prints the codec and per
 *       frame the Adler-32 of the visible picture as planar 4:2:0 (as
 *       ffmpeg's "-f framehash -hash adler32 -pix_fmt yuv420p")
 *   mctest enc RAW.yuv WxH OUT [-b BITRATE] [-r FPS] [-c CODEC] [-m MIME] [-s]
 *       encodes raw I420 frames with an H.264 (or MIME: video/hevc)
 *       encoder (Annex B out, the codec config first); -s: through the
 *       codec's input surface as RGBA (BT.709 limited range converted to
 *       full range RGB), as screen recording or a GPU would hand frames over,
 *       paced at FPS (the component takes the frame rate from timestamps)
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <android/native_window.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define COLOR_FormatYUV420Planar 19
#define COLOR_FormatYUV420SemiPlanar 21
#define COLOR_FormatYUV420Flexible 0x7F420888
#define COLOR_FormatSurface 0x7F000789

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static uint32_t adler(uint32_t a, const uint8_t *p, size_t n)
{
	uint32_t s1 = a & 0xffff, s2 = a >> 16;
	while (n) {
		size_t k = n < 5552 ? n : 5552;
		n -= k;
		while (k--) {
			s1 += *p++;
			s2 += s1;
		}
		s1 %= 65521;
		s2 %= 65521;
	}
	return s2 << 16 | s1;
}

static int32_t get_i32(AMediaFormat *f, const char *key, int32_t def)
{
	int32_t v;
	return AMediaFormat_getInt32(f, key, &v) ? v : def;
}

struct layout {
	int width, height;		/* visible */
	int left, top;
	int stride, slice;
	int color;
	/* from image-data (MediaImage2), if there: Y, U, V */
	int planes;
	uint32_t offset[3];
	int32_t col[3], row[3];
};

/* MediaImage2 (media/hardware/VideoAPI.h) */
struct media_image2 {
	uint32_t type, num_planes, width, height, bit_depth, bit_depth_allocated;
	struct {
		uint32_t offset;
		int32_t col_inc, row_inc;
		uint32_t h_sub, v_sub;
	} plane[4];
};

static void read_layout(AMediaFormat *f, struct layout *l)
{
	int32_t w = get_i32(f, AMEDIAFORMAT_KEY_WIDTH, 0), h = get_i32(f, AMEDIAFORMAT_KEY_HEIGHT, 0);
	int32_t cl, ct, cr, cb;
	l->left = l->top = 0;
	if (AMediaFormat_getRect(f, AMEDIAFORMAT_KEY_DISPLAY_CROP, &cl, &ct, &cr, &cb)) {
		l->left = cl;
		l->top = ct;
		w = cr - cl + 1;
		h = cb - ct + 1;
	}
	l->width = w;
	l->height = h;
	l->stride = get_i32(f, AMEDIAFORMAT_KEY_STRIDE, w);
	l->slice = get_i32(f, AMEDIAFORMAT_KEY_SLICE_HEIGHT, get_i32(f, AMEDIAFORMAT_KEY_HEIGHT, h));
	l->color = get_i32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0);
	void *data;
	size_t size;
	l->planes = 0;
	if (AMediaFormat_getBuffer(f, "image-data", &data, &size) &&
	    size >= sizeof(struct media_image2)) {
		const struct media_image2 *m = data;
		if (m->type == 1 && m->num_planes == 3 && m->bit_depth_allocated == 8) {
			l->planes = 3;
			for (int i = 0; i < 3; i++) {
				l->offset[i] = m->plane[i].offset;
				l->col[i] = m->plane[i].col_inc;
				l->row[i] = m->plane[i].row_inc;
			}
		}
	}
}

/* the visible picture as I420 rows into the checksum */
static uint32_t frame_hash(const uint8_t *buf, size_t size, const struct layout *l)
{
	uint32_t a = 1;
	const int w = l->width, h = l->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
	const size_t ysize = (size_t)l->stride * l->slice;
	uint8_t row[8192];
	if (l->planes == 3) {
		for (int p = 0; p < 3; p++) {
			const int pw = p ? cw : w, ph = p ? ch : h;
			const int x0 = p ? l->left / 2 : l->left, y0 = p ? l->top / 2 : l->top;
			for (int y = 0; y < ph; y++) {
				const uint8_t *s = buf + l->offset[p] + (size_t)(y0 + y) * l->row[p] +
						   (size_t)x0 * l->col[p];
				if (s + (size_t)(pw - 1) * l->col[p] >= buf + size)
					return 0;
				for (int x = 0; x < pw; x++)
					row[x] = s[(size_t)x * l->col[p]];
				a = adler(a, row, pw);
			}
		}
		return a;
	}
	for (int y = 0; y < h; y++)
		a = adler(a, buf + (size_t)(l->top + y) * l->stride + l->left, w);
	for (int p = 0; p < 2; p++) {
		for (int y = 0; y < ch; y++) {
			if (l->color == COLOR_FormatYUV420SemiPlanar) {
				const uint8_t *s = buf + ysize + (size_t)(l->top / 2 + y) * l->stride + l->left;
				for (int x = 0; x < cw; x++)
					row[x] = s[2 * x + p];
				a = adler(a, row, cw);
			} else {
				const size_t csize = (size_t)(l->stride / 2) * ((l->slice + 1) / 2);
				const uint8_t *s = buf + ysize + p * csize +
						   (size_t)(l->top / 2 + y) * (l->stride / 2) + l->left / 2;
				if (s + cw > buf + size)
					return 0;
				a = adler(a, s, cw);
			}
		}
	}
	return a;
}

static int decode(const char *file, long limit, int quiet, const char *codec_name)
{
	int fd = open(file, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st)) {
		perror(file);
		return 1;
	}
	AMediaExtractor *ex = AMediaExtractor_new();
	if (AMediaExtractor_setDataSourceFd(ex, fd, 0, st.st_size) != AMEDIA_OK) {
		fprintf(stderr, "%s: extractor failed\n", file);
		return 1;
	}
	int track = -1;
	AMediaFormat *fmt = NULL;
	const char *mime = NULL;
	for (size_t i = 0; i < AMediaExtractor_getTrackCount(ex); i++) {
		AMediaFormat *f = AMediaExtractor_getTrackFormat(ex, i);
		const char *m;
		if (AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &m) && !strncmp(m, "video/", 6)) {
			track = i;
			fmt = f;
			mime = m;
			break;
		}
		AMediaFormat_delete(f);
	}
	if (track < 0) {
		fprintf(stderr, "no video track\n");
		return 1;
	}
	AMediaExtractor_selectTrack(ex, track);
	AMediaCodec *mc = codec_name ? AMediaCodec_createCodecByName(codec_name)
				     : AMediaCodec_createDecoderByType(mime);
	if (!mc) {
		fprintf(stderr, "no decoder for %s\n", mime);
		return 1;
	}
	char *name = NULL;
	AMediaCodec_getName(mc, &name);
	printf("%s: %s, decoder %s\n", file, mime, name ? name : "?");
	AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, COLOR_FormatYUV420Flexible);
	if (AMediaCodec_configure(mc, fmt, NULL, NULL, 0) != AMEDIA_OK ||
	    AMediaCodec_start(mc) != AMEDIA_OK) {
		fprintf(stderr, "configure / start failed\n");
		return 1;
	}

	struct layout l = {0};
	AMediaFormat *of = AMediaCodec_getOutputFormat(mc);
	read_layout(of, &l);
	AMediaFormat_delete(of);
	long frames = 0;
	int in_eos = 0, out_eos = 0;
	double t0 = now();
	while (!out_eos) {
		if (!in_eos) {
			ssize_t i = AMediaCodec_dequeueInputBuffer(mc, 2000);
			if (i >= 0) {
				size_t cap;
				uint8_t *b = AMediaCodec_getInputBuffer(mc, i, &cap);
				ssize_t n = AMediaExtractor_readSampleData(ex, b, cap);
				if (n < 0) {
					AMediaCodec_queueInputBuffer(mc, i, 0, 0, 0,
						AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
					in_eos = 1;
				} else {
					AMediaCodec_queueInputBuffer(mc, i, 0, n,
						AMediaExtractor_getSampleTime(ex), 0);
					AMediaExtractor_advance(ex);
				}
			}
		}
		AMediaCodecBufferInfo info;
		ssize_t o = AMediaCodec_dequeueOutputBuffer(mc, &info, 10000);
		if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
			of = AMediaCodec_getOutputFormat(mc);
			read_layout(of, &l);
			if (!quiet)
				printf("format: %s\n", AMediaFormat_toString(of));
			AMediaFormat_delete(of);
		} else if (o >= 0) {
			if (info.size > 0) {
				size_t cap;
				uint8_t *b = AMediaCodec_getOutputBuffer(mc, o, &cap);
				if (!quiet)
					printf("%ld pts %lld %dx%d adler32 %08x\n", frames,
					       (long long)info.presentationTimeUs, l.width, l.height,
					       frame_hash(b + info.offset, info.size, &l));
				frames++;
			}
			if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
				out_eos = 1;
			AMediaCodec_releaseOutputBuffer(mc, o, false);
			if (limit >= 0 && frames >= limit)
				break;
		}
	}
	double s = now() - t0;
	printf("%ld frames in %.2f s: %.1f fps (%s)\n", frames, s, s > 0 ? frames / s : 0, name);
	AMediaCodec_stop(mc);
	AMediaCodec_delete(mc);
	AMediaExtractor_delete(ex);
	close(fd);
	return 0;
}

/* I420 (BT.709 limited range) to full-range RGBA rows of |stride| pixels */
static uint8_t clip8(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void i420_to_rgba(uint8_t *dst, int stride, const uint8_t *src, int w, int h)
{
	const uint8_t *u = src + (size_t)w * h, *v = u + (size_t)w * h / 4;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			int c = 298 * (src[(size_t)y * w + x] - 16);
			int d = u[(y / 2) * (w / 2) + x / 2] - 128, e = v[(y / 2) * (w / 2) + x / 2] - 128;
			uint8_t *p = dst + ((size_t)y * stride + x) * 4;
			p[0] = clip8((c + 459 * e + 128) >> 8);
			p[1] = clip8((c - 55 * d - 136 * e + 128) >> 8);
			p[2] = clip8((c + 541 * d + 128) >> 8);
			p[3] = 255;
		}
}

/* surface input: frames posted from their own thread (posting blocks while
 * the encoder holds every buffer; the main thread drains the output) */
struct producer {
	AMediaCodec *mc;
	ANativeWindow *win;
	FILE *in;
	int w, h, fps;
	long frames;
};

static void *produce(void *arg)
{
	struct producer *p = arg;
	const size_t fsize = (size_t)p->w * p->h * 3 / 2;
	uint8_t *frame = malloc(fsize);
	const double t0 = now();
	while (frame && fread(frame, 1, fsize, p->in) == fsize) {
		const double wait = t0 + (double)p->frames / p->fps - now();
		if (wait > 0)
			usleep((useconds_t)(wait * 1e6));
		ANativeWindow_Buffer b;
		if (ANativeWindow_lock(p->win, &b, NULL)) {
			fprintf(stderr, "ANativeWindow_lock failed\n");
			break;
		}
		i420_to_rgba(b.bits, b.stride, frame, p->w, p->h);
		ANativeWindow_unlockAndPost(p->win);
		p->frames++;
	}
	free(frame);
	AMediaCodec_signalEndOfInputStream(p->mc);
	return NULL;
}

static int encode(const char *raw, int w, int h, const char *out, int bitrate, int fps,
		  const char *codec_name, int color, const char *mime, int surface)
{
	FILE *in = fopen(raw, "rb"), *o = fopen(out, "wb");
	if (!in || !o) {
		perror("open");
		return 1;
	}
	AMediaCodec *mc = codec_name ? AMediaCodec_createCodecByName(codec_name)
				     : AMediaCodec_createEncoderByType(mime);
	if (!mc) {
		fprintf(stderr, "no %s encoder\n", mime);
		return 1;
	}
	char *name = NULL;
	AMediaCodec_getName(mc, &name);
	AMediaFormat *f = AMediaFormat_new();
	AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, w);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, h);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, surface ? COLOR_FormatSurface : color);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE, bitrate);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
	ANativeWindow *win = NULL;
	if (AMediaCodec_configure(mc, f, NULL, NULL, AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != AMEDIA_OK ||
	    (surface && (AMediaCodec_createInputSurface(mc, &win) != AMEDIA_OK ||
			 ANativeWindow_setBuffersGeometry(win, w, h, WINDOW_FORMAT_RGBA_8888))) ||
	    AMediaCodec_start(mc) != AMEDIA_OK) {
		fprintf(stderr, "configure / start failed (%s)\n", name);
		return 1;
	}
	AMediaFormat *inf = AMediaCodec_getInputFormat(mc);
	struct layout l;
	read_layout(inf, &l);
	printf("encoder %s, input %s\n", name, AMediaFormat_toString(inf));
	if (l.planes == 3)
		printf("input planes: Y +%u (%d, %d), U +%u (%d, %d), V +%u (%d, %d)\n", l.offset[0],
		       l.col[0], l.row[0], l.offset[1], l.col[1], l.row[1], l.offset[2], l.col[2], l.row[2]);
	AMediaFormat_delete(inf);

	const size_t fsize = (size_t)w * h * 3 / 2;
	uint8_t *frame = malloc(fsize);
	long in_frames = 0, out_frames = 0, bytes = 0, keys = 0;
	int in_eos = 0, out_eos = 0;
	double t0 = now();
	struct producer prod = { mc, win, in, w, h, fps, 0 };
	pthread_t thread;
	if (surface) {
		in_eos = 1;
		pthread_create(&thread, NULL, produce, &prod);
	}
	while (!out_eos) {
		if (!in_eos) {
			ssize_t i = AMediaCodec_dequeueInputBuffer(mc, 2000);
			if (i >= 0) {
				size_t cap;
				uint8_t *b = AMediaCodec_getInputBuffer(mc, i, &cap);
				if (fread(frame, 1, fsize, in) != fsize) {
					AMediaCodec_queueInputBuffer(mc, i, 0, 0, 0,
						AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
					in_eos = 1;
				} else {
					/* I420 into the buffer's layout (image-data if given) */
					if (l.planes == 3) {
						const uint8_t *src[3] = {frame, frame + (size_t)w * h,
									 frame + (size_t)w * h * 5 / 4};
						for (int p = 0; p < 3; p++) {
							const int pw = p ? w / 2 : w, ph = p ? h / 2 : h;
							for (int y = 0; y < ph; y++) {
								uint8_t *d = b + l.offset[p] + (size_t)y * l.row[p];
								for (int x = 0; x < pw; x++)
									d[(size_t)x * l.col[p]] = src[p][(size_t)y * pw + x];
							}
						}
						AMediaCodec_queueInputBuffer(mc, i, 0, cap,
							in_frames * 1000000LL / fps, 0);
						in_frames++;
						goto queued;
					}
					const size_t ys = (size_t)l.stride * l.slice;
					for (int y = 0; y < h; y++)
						memcpy(b + (size_t)y * l.stride, frame + (size_t)y * w, w);
					const uint8_t *u = frame + (size_t)w * h, *v = u + (size_t)w * h / 4;
					for (int y = 0; y < h / 2; y++) {
						if (l.color == COLOR_FormatYUV420SemiPlanar) {
							uint8_t *d = b + ys + (size_t)y * l.stride;
							for (int x = 0; x < w / 2; x++) {
								d[2 * x] = u[y * w / 2 + x];
								d[2 * x + 1] = v[y * w / 2 + x];
							}
						} else {
							const size_t cs = (size_t)(l.stride / 2) * (l.slice / 2);
							memcpy(b + ys + (size_t)y * (l.stride / 2), u + y * w / 2, w / 2);
							memcpy(b + ys + cs + (size_t)y * (l.stride / 2), v + y * w / 2, w / 2);
						}
					}
					AMediaCodec_queueInputBuffer(mc, i, 0, cap,
						in_frames * 1000000LL / fps, 0);
					in_frames++;
				}
			}
		}
queued:;
		AMediaCodecBufferInfo info;
		ssize_t oi = AMediaCodec_dequeueOutputBuffer(mc, &info, 10000);
		if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
			AMediaFormat *of = AMediaCodec_getOutputFormat(mc);
			printf("output %s\n", AMediaFormat_toString(of));
			AMediaFormat_delete(of);
		}
		if (oi >= 0) {
			size_t cap;
			uint8_t *b = AMediaCodec_getOutputBuffer(mc, oi, &cap);
			if (info.size > 0) {
				fwrite(b + info.offset, 1, info.size, o);
				bytes += info.size;
				if (!(info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG))
					out_frames++;
				if (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME)
					keys++;
			}
			if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
				out_eos = 1;
			AMediaCodec_releaseOutputBuffer(mc, oi, false);
		}
	}
	if (surface) {
		pthread_join(thread, NULL);
		in_frames = prod.frames;
		ANativeWindow_release(win);
	}
	double s = now() - t0;
	printf("%ld frames in, %ld out (%ld key), %ld bytes (%.0f kbit/s at %d fps) in %.2f s: %.1f fps (%s)\n",
	       in_frames, out_frames, keys, bytes,
	       out_frames ? bytes * 8.0 * fps / out_frames / 1000 : 0, fps, s, s > 0 ? out_frames / s : 0,
	       name);
	AMediaCodec_stop(mc);
	AMediaCodec_delete(mc);
	fclose(in);
	fclose(o);
	free(frame);
	return 0;
}

/*
 * Codec2 hands output buffers over through a buffer pool that calls back
 * into this process: a binder thread pool must serve it (apps have one)
 */
static void binder_threads(void)
{
	void *lib = dlopen("libbinder_ndk.so", RTLD_NOW);
	void (*max)(uint32_t) = lib ? dlsym(lib, "ABinderProcess_setThreadPoolMaxThreadCount") : NULL;
	void (*start)(void) = lib ? dlsym(lib, "ABinderProcess_startThreadPool") : NULL;
	if (max)
		max(4);
	if (start)
		start();
	else
		fprintf(stderr, "no binder thread pool: outputs may hang\n");
}

int main(int argc, char **argv)
{
	binder_threads();
	if (argc >= 3 && !strcmp(argv[1], "dec")) {
		long limit = -1;
		int quiet = 0;
		const char *codec = NULL;
		for (int i = 3; i < argc; i++) {
			if (!strcmp(argv[i], "-n") && i + 1 < argc)
				limit = strtol(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "-q"))
				quiet = 1;
			else if (!strcmp(argv[i], "-c") && i + 1 < argc)
				codec = argv[++i];
		}
		return decode(argv[2], limit, quiet, codec);
	}
	if (argc >= 5 && !strcmp(argv[1], "enc")) {
		int w, h, bitrate = 8000000, fps = 30, color = COLOR_FormatYUV420Flexible;
		const char *codec = NULL, *mime = "video/avc";
		int surface = 0;
		if (sscanf(argv[3], "%dx%d", &w, &h) != 2)
			return 2;
		for (int i = 5; i < argc; i++) {
			if (!strcmp(argv[i], "-b") && i + 1 < argc)
				bitrate = atoi(argv[++i]);
			else if (!strcmp(argv[i], "-r") && i + 1 < argc)
				fps = atoi(argv[++i]);
			else if (!strcmp(argv[i], "-c") && i + 1 < argc)
				codec = argv[++i];
			else if (!strcmp(argv[i], "-f") && i + 1 < argc)
				color = strtol(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "-m") && i + 1 < argc)
				mime = argv[++i];
			else if (!strcmp(argv[i], "-s"))
				surface = 1;
		}
		return encode(argv[2], w, h, argv[4], bitrate, fps, codec, color, mime, surface);
	}
	fprintf(stderr, "usage: mctest dec FILE [-n FRAMES] [-q] [-c CODEC]\n"
			"       mctest enc RAW.yuv WxH OUT [-b BITRATE] [-r FPS] [-c CODEC] [-f COLOR_FORMAT]\n"
			"                  [-m MIME] [-s]\n");
	return 2;
}
