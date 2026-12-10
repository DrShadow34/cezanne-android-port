/*
 * camsv-test [name [frames [width height [sensor]]]]: raw frames straight
 * from a CAMSV channel's video node ("main" by default), without libcamera;
 * with a size, that sensor mode (set on the sensor's subdev, "imx682" by
 * default, and on the video node): format, frame rate
 * and statistics of the 16-bit samples (the whole frame and each cell of
 * the 4x4 colour pattern). For bringing up sensor modes.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static int find(const char *want, char *path, size_t len)
{
	for (int i = 0; i < 64; i++) {
		char p[96], name[64] = "";
		snprintf(p, sizeof(p), "/sys/class/video4linux/video%d/name", i);
		FILE *f = fopen(p, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f) && strstr(name, want)) {
			fclose(f);
			snprintf(path, len, "/dev/video%d", i);
			printf("%s: %s", path, name);
			return 0;
		}
		fclose(f);
	}
	return -1;
}

/*
 * CAMSV_EXP="frame:exposure[:gain[:wait ms]],..." in the environment: after that frame
 * the sensor's exposure (lines) and analogue gain (register code) controls
 * are set, to see which frame shows them and how long it takes.
 */
static void sensor_controls(const char *sensor, int frame)
{
	const char *e = getenv("CAMSV_EXP");
	static int fd = -1;

	while (e && *e) {
		int f = -1, exp = -1, gain = -1, wait = 0;
		sscanf(e, "%d:%d:%d:%d", &f, &exp, &gain, &wait);
		if (f == frame) {
			for (int i = 0; i < 32 && fd < 0; i++) {
				char p[96], name[64] = "";
				snprintf(p, sizeof(p), "/sys/class/video4linux/v4l-subdev%d/name", i);
				FILE *n = fopen(p, "r");
				if (!n)
					continue;
				char *got = fgets(name, sizeof(name), n);
				fclose(n);
				if (!got || !strstr(name, sensor))
					continue;
				snprintf(p, sizeof(p), "/dev/v4l-subdev%d", i);
				fd = open(p, O_RDWR);
			}
			struct v4l2_control c = { V4L2_CID_EXPOSURE, exp };
			usleep(wait * 1000);	/* ms into the next frame */
			if (gain >= 0) {
				struct v4l2_control g = { V4L2_CID_ANALOGUE_GAIN, gain };
				if (ioctl(fd, VIDIOC_S_CTRL, &g))
					perror("gain");
			}
			if (exp >= 0 && ioctl(fd, VIDIOC_S_CTRL, &c))
				perror("exposure");
			printf("  -> exposure %d gain %d\n", exp, gain);
		}
		e = strchr(e, ',');
		if (e)
			e++;
	}
}

/* the sensor's active format: its mode */
static int sensor_mode(const char *sensor, int width, int height)
{
	for (int i = 0; i < 32; i++) {
		char p[96], name[64] = "";
		snprintf(p, sizeof(p), "/sys/class/video4linux/v4l-subdev%d/name", i);
		FILE *f = fopen(p, "r");
		if (!f)
			continue;
		char *got = fgets(name, sizeof(name), f);
		fclose(f);
		if (!got || !strstr(name, sensor))
			continue;
		snprintf(p, sizeof(p), "/dev/v4l-subdev%d", i);
		int fd = open(p, O_RDWR);
		if (fd < 0) {
			perror(p);
			return -1;
		}
		struct v4l2_subdev_format fmt = { .which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = 0 };
		if (ioctl(fd, VIDIOC_SUBDEV_G_FMT, &fmt)) {
			perror("SUBDEV_G_FMT");
			close(fd);
			return -1;
		}
		fmt.format.width = width;
		fmt.format.height = height;
		int ret = ioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt);
		if (ret)
			perror("SUBDEV_S_FMT");
		else
			printf("%s: %ux%u code %#x\n", p, fmt.format.width, fmt.format.height,
			       fmt.format.code);
		close(fd);
		return ret;
	}
	fprintf(stderr, "no subdev named *%s*\n", sensor);
	return -1;
}

int main(int argc, char **argv)
{
	const char *want = argc > 1 ? argv[1] : "main";
	int frames = argc > 2 ? atoi(argv[2]) : 3;
	char path[32];

	if (find(want, path, sizeof(path))) {
		fprintf(stderr, "no video node named *%s*\n", want);
		return 1;
	}
	int fd = open(path, O_RDWR);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
	if (ioctl(fd, VIDIOC_G_FMT, &fmt)) {
		perror("G_FMT");
		return 1;
	}
	if (argc > 4) {
		if (sensor_mode(argc > 5 ? argv[5] : "imx682", atoi(argv[3]), atoi(argv[4])))
			return 1;
		fmt.fmt.pix.width = atoi(argv[3]);
		fmt.fmt.pix.height = atoi(argv[4]);
	}
	if (ioctl(fd, VIDIOC_S_FMT, &fmt)) {
		perror("S_FMT");
		return 1;
	}
	const int w = fmt.fmt.pix.width, h = fmt.fmt.pix.height, stride = fmt.fmt.pix.bytesperline;
	printf("%dx%d %.4s stride %d size %u\n", w, h, (char *)&fmt.fmt.pix.pixelformat, stride,
	       fmt.fmt.pix.sizeimage);
	const int wide = stride >= 2 * w;

	struct v4l2_requestbuffers req = { .count = 2, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
					   .memory = V4L2_MEMORY_MMAP };
	if (ioctl(fd, VIDIOC_REQBUFS, &req)) {
		perror("REQBUFS");
		return 1;
	}
	void *map[4] = { 0 };
	for (unsigned i = 0; i < req.count && i < 4; i++) {
		struct v4l2_buffer b = { .type = req.type, .memory = req.memory, .index = i };
		if (ioctl(fd, VIDIOC_QUERYBUF, &b)) {
			perror("QUERYBUF");
			return 1;
		}
		map[i] = mmap(NULL, b.length, PROT_READ, MAP_SHARED, fd, b.m.offset);
		if (map[i] == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		if (ioctl(fd, VIDIOC_QBUF, &b)) {
			perror("QBUF");
			return 1;
		}
	}
	int type = req.type;
	if (ioctl(fd, VIDIOC_STREAMON, &type)) {
		perror("STREAMON");
		return 1;
	}
	double last = 0;
	for (int n = 0; n < frames; n++) {
		struct pollfd p = { fd, POLLIN, 0 };
		if (poll(&p, 1, 40000) <= 0) {
			printf("frame %d: none in 40 s\n", n);
			break;
		}
		struct v4l2_buffer b = { .type = req.type, .memory = req.memory };
		if (ioctl(fd, VIDIOC_DQBUF, &b)) {
			perror("DQBUF");
			break;
		}
		double t = b.timestamp.tv_sec + b.timestamp.tv_usec * 1e-6;
		/* the whole frame on a coarse grid, the 4x4 pattern in a centre window */
		uint64_t sum = 0, count = 0, cell[16] = { 0 };
		unsigned lo = 65535, hi = 0;
		const uint8_t *base = map[b.index];
#define PIX(x, y) (wide ? (unsigned)(base[(size_t)(y) * stride + 2 * (x)] | \
				     base[(size_t)(y) * stride + 2 * (x) + 1] << 8) \
			: (unsigned)base[(size_t)(y) * stride + (x)])
		for (int y = 0; y < h; y += 7) {
			for (int x = 0; x < w; x += 5) {
				unsigned v = PIX(x, y);
				sum += v;
				count++;
				if (v < lo) lo = v;
				if (v > hi) hi = v;
			}
		}
		const int cx = (w / 2) & ~3, cy = (h / 2) & ~3;
		for (int y = cy - 256; y < cy + 256; y++)
			for (int x = cx - 256; x < cx + 256; x++)
				cell[(y & 3) * 4 + (x & 3)] += PIX(x, y);
		printf("frame %d: seq %u used %u flags %#x dt %.3f s  min %u max %u mean %.1f\n", n,
		       b.sequence, b.bytesused, b.flags, last ? t - last : 0.0, lo, hi,
		       count ? (double)sum / count : 0.0);
		if (!getenv("CAMSV_EXP")) {
			printf("  centre 4x4 cell means:");
			for (int i = 0; i < 16; i++)
				printf("%s%5.0f", i % 4 ? " " : "  |", cell[i] / (512.0 * 512 / 16));
			printf("\n");
		}
		/* CAMSV_SAVE=<file>: the last frame as it came (stride x height bytes) */
		if (n == frames - 1 && getenv("CAMSV_SAVE")) {
			FILE *o = fopen(getenv("CAMSV_SAVE"), "w");
			if (o) {
				fwrite(base, 1, (size_t)stride * h, o);
				fclose(o);
				printf("saved %zu bytes, stride %d\n", (size_t)stride * h, stride);
			}
		}
		last = t;
		sensor_controls(argc > 5 ? argv[5] : "imx682", n);
		if (ioctl(fd, VIDIOC_QBUF, &b)) {
			perror("QBUF");
			break;
		}
	}
	ioctl(fd, VIDIOC_STREAMOFF, &type);
	return 0;
}
