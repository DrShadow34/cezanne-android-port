/*
 * czcam-test: list the cameras, stream one, save the last frame as PPM.
 * usage: czcam-test [index width height frames out.ppm]
 * SWEEP=<dioptres step>: manual focus from 0 up in such steps, 12 frames
 * each, and the sharpness (mean horizontal difference of green) of the
 * whole frame and of its middle fifth at every stop
 * TRIG="<frame>:<what> ...": autofocus requests at those frames, c: auto mode
 * and a cancel, t: a trigger, w: a window on the lower middle and a trigger,
 * m: a window on the middle and a trigger, k: continuous mode, no window;
 * prints every change of the AF state with the lens and the sharpness of
 * the middle and of the lower middle
 * REOPEN="<seconds> ...": after the frames the stream stops and, after each
 * pause, starts again for as many frames (the camera stays open, as in the
 * HAL between two sessions)
 */
#include <errno.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "czcam.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int done_buffer = -2, done_status;
static struct czcam_result done_result;

static void complete(void *user, uint64_t cookie, int status, int buffer,
		     const struct czcam_result *r)
{
	(void)user; (void)cookie;
	pthread_mutex_lock(&lock);
	done_buffer = buffer;
	done_status = status;
	if (r)
		done_result = *r;
	pthread_cond_signal(&cond);
	pthread_mutex_unlock(&lock);
}

/* mean |g(x + 2) - g(x)| over the frame's part [x0, x1) x [y0, y1) */
static double sharpness(const struct czcam_buffer *bf, int x0, int y0, int x1, int y1)
{
	uint8_t *p = mmap(NULL, bf->size + bf->offset, PROT_READ, MAP_SHARED, bf->fd, 0);
	if (p == MAP_FAILED)
		return -1;
	struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
	ioctl(bf->fd, DMA_BUF_IOCTL_SYNC, &sync);
	uint64_t sum = 0, n = 0;
	for (int y = y0; y < y1; y += 2) {
		const uint8_t *row = p + bf->offset + (size_t)y * bf->stride;
		for (int x = x0; x < x1 - 2; x++, n++)
			sum += abs(row[x * 4 + 1] - row[(x + 2) * 4 + 1]);
	}
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	ioctl(bf->fd, DMA_BUF_IOCTL_SYNC, &sync);
	munmap(p, bf->size + bf->offset);
	return n ? (double)sum / n : 0;
}

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int n = czcam_init();
	printf("%d cameras\n", n);
	for (int i = 0; i < n; i++) {
		struct czcam_info in;
		czcam_get_info(i, &in);
		if (in.mono) printf("%d: mono\n", i);
		printf("%d: %s model %s loc %d rot %d array %dx%d active %d,%d %dx%d cell %dx%d nm "
		       "out %dx%d..%dx%d fd %lld..%lld us af %d lens max %.1f\n",
		       i, in.id, in.model, in.location, in.rotation, in.pixel_array[0],
		       in.pixel_array[1], in.active_area[0], in.active_area[1], in.active_area[2],
		       in.active_area[3], in.unit_cell_nm[0], in.unit_cell_nm[1], in.min_size[0],
		       in.min_size[1], in.max_size[0], in.max_size[1],
		       (long long)in.frame_duration_us[0], (long long)in.frame_duration_us[1],
		       in.has_af, in.lens_max_dioptres);
	}
	if (argc < 6)
		return 0;
	/* index or sensor model */
	int idx = atoi(argv[1]);
	for (int i = 0; i < n; i++) {
		struct czcam_info in;
		if (!czcam_get_info(i, &in) && !strcmp(in.model, argv[1]))
			idx = i;
	}
	int w = atoi(argv[2]), h = atoi(argv[3]), frames = atoi(argv[4]);
	struct czcam_callbacks cb = { complete };
	struct czcam *c = czcam_open(idx, &cb, NULL);
	if (!c) {
		fprintf(stderr, "open failed\n");
		return 1;
	}
	char *gaps = getenv("REOPEN") ? strdup(getenv("REOPEN")) : NULL;
	char *gap = gaps ? strtok(gaps, " ") : NULL;
	for (;;) {
	struct czcam_stream s;
	int ret = czcam_configure(c, w, h, 4, &s);
	printf("configure %d: %dx%d fourcc %.4s %d buffers stride %u size %u\n", ret, s.width,
	       s.height, (char *)&s.fourcc, s.buffer_count, s.buffers[0].stride, s.buffers[0].size);
	if (ret || czcam_start(c))
		return 1;
	/* one buffer stays with us while we look at it */
	for (int i = 0; i < s.buffer_count - 1; i++)
		czcam_queue(c, i, NULL);
	double t0 = now(), tl = t0;
	int last = -1;
	const float sweep_step = getenv("SWEEP") ? atof(getenv("SWEEP")) : 0;
	struct czcam_controls ctl = { 0 };
	if (sweep_step < 0)
		ctl.lens_dioptres = 12;	/* downwards */
	const char *trig = getenv("TRIG");
	int af_seen = -9;
	for (int f = 0; f < frames; f++) {
		pthread_mutex_lock(&lock);
		while (done_buffer == -2)
			pthread_cond_wait(&cond, &lock);
		int b = done_buffer, st = done_status;
		struct czcam_result r = done_result;
		done_buffer = -2;
		pthread_mutex_unlock(&lock);
		double t = now();
		if (gaps && !st && (f % 6 == 0 || f == frames - 1))
			printf("  %d: af %d lens %.2f gain %.2f middle %.2f\n", f, r.af_state,
			       r.lens_dioptres, r.analogue_gain,
			       sharpness(&s.buffers[b], s.width * 2 / 5, s.height * 2 / 5,
					 s.width * 3 / 5, s.height * 3 / 5));
		else if (!gaps && !trig && (f % 10 == 0 || f == frames - 1))
			printf("frame %d status %d buf %d seq %u ts %lld exp %lld us gain %.2f ct %d af %d lens %.2f dt %.1f ms\n",
			       f, st, b, r.sequence, (long long)r.timestamp_ns, (long long)r.exposure_us,
			       r.analogue_gain, r.colour_temperature, r.af_state, r.lens_dioptres,
			       (t - tl) * 1000);
		tl = t;
		if (st)
			break;
		if (sweep_step != 0 && f >= 40 && (f - 40) % 12 == 11) {
			const struct czcam_buffer *bf = &s.buffers[b];
			printf("sweep %.2f (lens %.2f): frame %.2f middle %.2f\n", ctl.lens_dioptres,
			       r.lens_dioptres, sharpness(bf, 0, 0, s.width, s.height),
			       sharpness(bf, s.width * 2 / 5, s.height * 2 / 5, s.width * 3 / 5,
					 s.height * 3 / 5));
			ctl.lens_dioptres += sweep_step;
		}
		struct czcam_controls once = { 0 };
		if (trig && !st) {
			char key[16];
			snprintf(key, sizeof(key), "%d:", f);
			const char *e = strstr(trig, key);
			const double mid = sharpness(&s.buffers[b], s.width * 2 / 5, s.height * 2 / 5,
						     s.width * 3 / 5, s.height * 3 / 5);
			const double low = sharpness(&s.buffers[b], s.width * 2 / 5, s.height * 7 / 10,
						     s.width * 3 / 5, s.height * 9 / 10);
			if (e && (e == trig || e[-1] == ' ')) {
				const char what = e[strlen(key)];
				once.mask = CZCAM_CTL_AF_MODE;
				once.af_mode = what == 'k' ? CZCAM_AF_CONTINUOUS : CZCAM_AF_AUTO;
				if (what != 'k') {
					once.mask |= CZCAM_CTL_AF_TRIGGER;
					once.af_trigger = what == 'c' ? CZCAM_AF_CANCEL : CZCAM_AF_START;
				}
				if (what == 'w' || what == 'm' || what == 'k') {
					once.mask |= CZCAM_CTL_AF_WINDOW;
					once.af_window[0] = s.width * 2 / 5;
					once.af_window[1] = s.height * (what == 'w' ? 7 : 4) / 10;
					once.af_window[2] = what == 'k' ? 0 : s.width / 5;
					once.af_window[3] = s.height / 5;
				}
				printf("%d: request %c\n", f, what);
				af_seen = -9;
			}
			if (r.af_state != af_seen || f == frames - 1)
				printf("%d: af %d lens %.2f middle %.2f lower %.2f\n", f, r.af_state,
				       r.lens_dioptres, mid, low);
			af_seen = r.af_state;
		}
		if (sweep_step != 0 && f >= 28) {
			ctl.mask = CZCAM_CTL_AF_MODE | CZCAM_CTL_LENS_POSITION;
			ctl.af_mode = CZCAM_AF_MANUAL;
		}
		if (last >= 0)
			czcam_release(c, last);
		last = b;
		if (f < frames - (s.buffer_count - 1)) {
			ret = czcam_queue(c, f, once.mask ? &once : ctl.mask ? &ctl : NULL);
			if (ret)
				printf("queue: %d\n", ret);
		}
	}
	printf("%.2f fps\n", (frames - 1) / (tl - t0));
	if (last >= 0) {
		struct czcam_buffer *bf = &s.buffers[last];
		uint8_t *p = mmap(NULL, bf->size + bf->offset, PROT_READ, MAP_SHARED, bf->fd, 0);
		if (p != MAP_FAILED) {
			struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
			ioctl(bf->fd, DMA_BUF_IOCTL_SYNC, &sync);
			FILE *o = fopen(argv[5], "wb");
			fprintf(o, "P6\n%d %d\n255\n", s.width, s.height);
			for (int y = 0; y < s.height; y++)
				for (int x = 0; x < s.width; x++)
					fwrite(p + bf->offset + y * bf->stride + x * 4, 1, 3, o);
			fclose(o);
			sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
			ioctl(bf->fd, DMA_BUF_IOCTL_SYNC, &sync);
			printf("wrote %s\n", argv[5]);
		}
		czcam_release(c, last);
	}
	czcam_stop(c);
	pthread_mutex_lock(&lock);
	done_buffer = -2;
	pthread_mutex_unlock(&lock);
	if (!gap)
		break;
	printf("pause %s s\n", gap);
	usleep(atof(gap) * 1e6);
	gap = strtok(NULL, " ");
	}
	czcam_close(c);
	return 0;
}
