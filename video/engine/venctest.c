// SPDX-License-Identifier: Apache-2.0
/*
 * venctest: cezanne-venc through V4L2 directly (stateful encoder, MMAP
 * buffers): raw I420 frames in, Annex B out.
 *   venctest RAW.yuv WxH OUT [-c h264|hevc] [-q QP | -b BITRATE] [-n FRAMES] [-g GOP] [-p 1]
 * -q: fixed QP (rate control off), I and P alike; -b: VBR at that bitrate.
 * -p 1: the hardware's own rate: the input buffers are filled once (the
 * first frames of the file) and queued again and again, up to -n frames.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define NBUF 4

static int fd;

static int xioctl(unsigned long req, void *arg, const char *what)
{
	int r;
	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	if (r < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return r;
}

static int find_device(char *path, size_t n)
{
	DIR *d = opendir("/sys/class/video4linux");
	struct dirent *e;
	int found = 0;
	while (d && !found && (e = readdir(d))) {
		char p[300], name[64] = "";
		snprintf(p, sizeof(p), "/sys/class/video4linux/%s/name", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f) && !strncmp(name, "cezanne-venc", 12)) {
			snprintf(path, n, "/dev/%s", e->d_name);
			found = 1;
		}
		fclose(f);
	}
	if (d)
		closedir(d);
	return found;
}

static int set_ctrl(uint32_t id, int32_t v, const char *what)
{
	struct v4l2_ext_control c = { .id = id, .value = v };
	struct v4l2_ext_controls cs = { .which = V4L2_CTRL_WHICH_CUR_VAL, .count = 1, .controls = &c };
	return xioctl(VIDIOC_S_EXT_CTRLS, &cs, what);
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* I420, BT.709 limited range, to full-range RGBA (what a GPU would hand over) */
static uint8_t clip(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void to_rgba(uint8_t *dst, uint32_t pitch, const uint8_t *src, int w, int h)
{
	const uint8_t *u = src + (size_t)w * h, *v = u + (size_t)w * h / 4;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			int c = 298 * (src[(size_t)y * w + x] - 16);
			int d = u[(y / 2) * (w / 2) + x / 2] - 128, e = v[(y / 2) * (w / 2) + x / 2] - 128;
			uint8_t *p = dst + (size_t)y * pitch + 4 * x;
			p[0] = clip((c + 459 * e + 128) >> 8);
			p[1] = clip((c - 55 * d - 136 * e + 128) >> 8);
			p[2] = clip((c + 541 * d + 128) >> 8);
			p[3] = 255;
		}
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: venctest RAW.yuv WxH OUT [-c h264|hevc] [-q QP | -b BITRATE] "
				"[-n FRAMES] [-g GOP] [-p 1] [-f nv12|rgba]\n");
		return 2;
	}
	int w, h, qp = -1, bitrate = 0, limit = -1, gop = 30, hevc = 0, rgba = 0, prefill = 0;
	if (sscanf(argv[2], "%dx%d", &w, &h) != 2)
		return 2;
	for (int i = 4; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "-c"))
			hevc = !strcmp(argv[i + 1], "hevc");
		else if (!strcmp(argv[i], "-q"))
			qp = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-b"))
			bitrate = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-n"))
			limit = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-g"))
			gop = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-p"))
			prefill = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-f"))
			rgba = !strcmp(argv[i + 1], "rgba");
	}
	FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[3], "wb");
	char path[64];
	if (!in || !out || !find_device(path, sizeof(path))) {
		fprintf(stderr, "input / output / device missing\n");
		return 1;
	}
	fd = open(path, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror(path);
		return 1;
	}

	/* coded format first (it decides the codec), then the raw one */
	struct v4l2_format cf = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
	cf.fmt.pix_mp.pixelformat = hevc ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264;
	cf.fmt.pix_mp.width = w;
	cf.fmt.pix_mp.height = h;
	cf.fmt.pix_mp.num_planes = 1;
	if (xioctl(VIDIOC_S_FMT, &cf, "S_FMT capture"))
		return 1;
	struct v4l2_format of = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
	of.fmt.pix_mp.pixelformat = rgba ? V4L2_PIX_FMT_RGBA32 : V4L2_PIX_FMT_NV12;
	of.fmt.pix_mp.width = w;
	of.fmt.pix_mp.height = h;
	of.fmt.pix_mp.num_planes = 1;
	of.fmt.pix_mp.colorspace = V4L2_COLORSPACE_REC709;
	if (xioctl(VIDIOC_S_FMT, &of, "S_FMT output"))
		return 1;
	xioctl(VIDIOC_G_FMT, &cf, "G_FMT capture");
	if (cf.fmt.pix_mp.pixelformat != (hevc ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264)) {
		fprintf(stderr, "coded format not taken\n");
		return 1;
	}
	const uint32_t pitch = of.fmt.pix_mp.plane_fmt[0].bytesperline;
	printf("%s %dx%d, NV12 pitch %u, coded buffer %u bytes\n", hevc ? "HEVC" : "H.264", w, h,
	       pitch, cf.fmt.pix_mp.plane_fmt[0].sizeimage);

	set_ctrl(V4L2_CID_MPEG_VIDEO_GOP_SIZE, gop, "GOP");
	if (qp >= 0) {
		set_ctrl(V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 0, "RC off");
		set_ctrl(hevc ? V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP : V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP,
			 qp, "I QP");
		set_ctrl(hevc ? V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP : V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP,
			 qp, "P QP");
	} else if (bitrate) {
		set_ctrl(V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 1, "RC on");
		set_ctrl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR, "VBR");
		set_ctrl(V4L2_CID_MPEG_VIDEO_BITRATE, bitrate, "bitrate");
	}

	/* buffers */
	struct v4l2_requestbuffers rb = { .count = NBUF, .memory = V4L2_MEMORY_MMAP };
	void *omap[NBUF], *cmap[NBUF];
	size_t olen[NBUF], clen[NBUF];
	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (xioctl(VIDIOC_REQBUFS, &rb, "REQBUFS output"))
		return 1;
	int nout = rb.count;
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	rb.count = NBUF;
	if (xioctl(VIDIOC_REQBUFS, &rb, "REQBUFS capture"))
		return 1;
	int ncap = rb.count;
	for (int q = 0; q < 2; q++) {
		int n = q ? ncap : nout;
		for (int i = 0; i < n; i++) {
			struct v4l2_plane pl[1] = {0};
			struct v4l2_buffer b = { .type = q ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
							   : V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
						 .memory = V4L2_MEMORY_MMAP, .index = i,
						 .m.planes = pl, .length = 1 };
			if (xioctl(VIDIOC_QUERYBUF, &b, "QUERYBUF"))
				return 1;
			void *m = mmap(NULL, pl[0].length, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
				       pl[0].m.mem_offset);
			if (m == MAP_FAILED) {
				perror("mmap");
				return 1;
			}
			if (q) {
				cmap[i] = m;
				clen[i] = pl[0].length;
				if (xioctl(VIDIOC_QBUF, &b, "QBUF capture"))
					return 1;
			} else {
				omap[i] = m;
				olen[i] = pl[0].length;
			}
		}
	}
	int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	xioctl(VIDIOC_STREAMON, &type, "STREAMON output");
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	xioctl(VIDIOC_STREAMON, &type, "STREAMON capture");

	const size_t fsize = (size_t)w * h * 3 / 2;
	uint8_t *frame = malloc(fsize);
	int frames_in = 0, frames_out = 0, keys = 0, eof = 0, stopped = 0;
	long bytes = 0;
	int free_out[NBUF], nfree = nout;
	for (int i = 0; i < nout; i++)
		free_out[i] = i;
	int filled[NBUF] = { 0 };
	double t0 = now();
	for (;;) {
		/* feed */
		while (!eof && nfree > 0) {
			int i = free_out[nfree - 1];
			uint8_t *dst = omap[i];
			if (prefill && filled[i]) {
				if (limit >= 0 && frames_in >= limit) {
					eof = 1;
					break;
				}
				nfree--;
				goto queue;
			}
			if ((limit >= 0 && frames_in >= limit) || fread(frame, 1, fsize, in) != fsize) {
				eof = 1;
				break;
			}
			nfree--;
			filled[i] = 1;
			if (rgba) {
				to_rgba(dst, pitch, frame, w, h);
				goto queue;
			}
			for (int y = 0; y < h; y++)
				memcpy(dst + (size_t)y * pitch, frame + (size_t)y * w, w);
			const uint8_t *u = frame + (size_t)w * h, *v = u + (size_t)w * h / 4;
			uint8_t *uv = dst + (size_t)pitch * h;
			for (int y = 0; y < h / 2; y++)
				for (int x = 0; x < w / 2; x++) {
					uv[(size_t)y * pitch + 2 * x] = u[y * w / 2 + x];
					uv[(size_t)y * pitch + 2 * x + 1] = v[y * w / 2 + x];
				}
queue:;
			struct v4l2_plane pl[1] = {{ .bytesused = (uint32_t)olen[i] }};
			struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
						 .memory = V4L2_MEMORY_MMAP, .index = i,
						 .m.planes = pl, .length = 1 };
			b.timestamp.tv_usec = frames_in;
			if (xioctl(VIDIOC_QBUF, &b, "QBUF output"))
				return 1;
			frames_in++;
		}
		if (eof && !stopped) {
			struct v4l2_encoder_cmd cmd = { .cmd = V4L2_ENC_CMD_STOP };
			xioctl(VIDIOC_ENCODER_CMD, &cmd, "ENCODER_CMD stop");
			stopped = 1;
		}
		struct pollfd p = { .fd = fd, .events = POLLIN | POLLOUT };
		if (poll(&p, 1, 3000) <= 0) {
			fprintf(stderr, "timeout (%d in, %d out)\n", frames_in, frames_out);
			break;
		}
		/* raw buffers back */
		for (;;) {
			struct v4l2_plane pl[1];
			struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
						 .memory = V4L2_MEMORY_MMAP, .m.planes = pl, .length = 1 };
			if (ioctl(fd, VIDIOC_DQBUF, &b))
				break;
			free_out[nfree++] = b.index;
		}
		/* coded buffers */
		int last = 0;
		for (;;) {
			struct v4l2_plane pl[1];
			struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
						 .memory = V4L2_MEMORY_MMAP, .m.planes = pl, .length = 1 };
			if (ioctl(fd, VIDIOC_DQBUF, &b))
				break;
			if (pl[0].bytesused) {
				fwrite((uint8_t *)cmap[b.index] + pl[0].data_offset, 1,
				       pl[0].bytesused - pl[0].data_offset, out);
				bytes += pl[0].bytesused - pl[0].data_offset;
				frames_out++;
				keys += !!(b.flags & V4L2_BUF_FLAG_KEYFRAME);
			}
			last = !!(b.flags & V4L2_BUF_FLAG_LAST);
			if (!last && xioctl(VIDIOC_QBUF, &b, "QBUF capture"))
				return 1;
			if (last)
				break;
		}
		if (last)
			break;
	}
	double s = now() - t0;
	printf("%d frames in, %d out (%d key), %ld bytes, %.2f s: %.1f fps\n", frames_in, frames_out,
	       keys, bytes, s, s > 0 ? frames_out / s : 0);
	fclose(out);
	close(fd);
	return 0;
}
