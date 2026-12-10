/*
 * czburst-test: a raw burst through the engine alone. Streams, captures a
 * burst into the store, replays it through the ISP and reports what came
 * back (count, timestamps, rate); saves one replayed frame as PPM.
 * usage: czburst-test <index|model> <width> <height> <fast level 0..3> <seconds>
 *                     <store file> [preview every n = 8] [out.ppm]
 */
#include <linux/dma-buf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>

#include "czcam.h"

namespace {

struct Done {
	int status, buffer;
	czcam_result result;
};
std::mutex gLock;
std::condition_variable gCv;
std::deque<Done> gDone;

void complete(void *, uint64_t, int status, int buffer, const czcam_result *r)
{
	std::lock_guard<std::mutex> l(gLock);
	gDone.push_back({ status, buffer, r ? *r : czcam_result{} });
	gCv.notify_one();
}

double now()
{
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

void savePpm(const czcam_stream &s, int buffer, const char *path)
{
	const czcam_buffer &b = s.buffers[buffer];
	uint8_t *p = static_cast<uint8_t *>(
		mmap(nullptr, b.size + b.offset, PROT_READ, MAP_SHARED, b.fd, 0));
	if (p == MAP_FAILED)
		return;
	dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
	ioctl(b.fd, DMA_BUF_IOCTL_SYNC, &sync);
	FILE *o = fopen(path, "wb");
	if (o) {
		fprintf(o, "P6\n%d %d\n255\n", s.width, s.height);
		for (int y = 0; y < s.height; y++)
			for (int x = 0; x < s.width; x++)
				fwrite(p + b.offset + size_t(y) * b.stride + x * 4, 1, 3, o);
		fclose(o);
		printf("wrote %s\n", path);
	}
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	ioctl(b.fd, DMA_BUF_IOCTL_SYNC, &sync);
	munmap(p, b.size + b.offset);
}

} /* namespace */

int main(int argc, char **argv)
{
	setvbuf(stdout, nullptr, _IOLBF, 0);
	if (argc < 7) {
		fprintf(stderr, "usage: see the source\n");
		return 1;
	}
	const int n = czcam_init();
	int idx = atoi(argv[1]);
	for (int i = 0; i < n; i++) {
		czcam_info in;
		if (!czcam_get_info(i, &in) && !strcmp(in.model, argv[1]))
			idx = i;
	}
	const int w = atoi(argv[2]), h = atoi(argv[3]), level = atoi(argv[4]);
	const double seconds = atof(argv[5]);
	const char *path = argv[6];
	const int every = argc > 7 ? atoi(argv[7]) : 8;
	const char *ppm = argc > 8 ? argv[8] : nullptr;

	czcam_callbacks cb = { complete };
	czcam *c = czcam_open(idx, &cb, nullptr);
	if (!c)
		return 1;
	czcam_want_fast(c, level);
	czcam_stream s;
	int ret = czcam_configure(c, w, h, 8, &s);
	printf("configure %d: %dx%d, %d buffers\n", ret, s.width, s.height, s.buffer_count);
	if (ret || czcam_start(c))
		return 1;
	uint64_t cookie = 0;
	for (int i = 0; i < s.buffer_count - 1; i++)
		czcam_queue(c, cookie++, nullptr);

	/* phases: 0 before, 1 capture, 2 stored, 3 replay, 4 after */
	int phase = 0, held = -1;
	double phaseStart = now();
	int count = 0;
	int64_t firstTs = 0, lastTs = 0, replayFirst = 0, replayLast = 0;
	int replayed = 0, backwards = 0;
	std::map<int, int> intervals;	/* of replayed frames, in 0.5 ms */
	czcam_burst_status st = {};
	bool saved = false;

	auto report = [&](const char *name) {
		const double t = now() - phaseStart;
		printf("%s: %d frames in %.2f s = %.1f a second; by their timestamps %.1f\n", name,
		       count, t, count / t,
		       count > 1 && lastTs > firstTs ? (count - 1) * 1e9 / (lastTs - firstTs) : 0.0);
		phaseStart = now();
		count = 0;
		firstTs = lastTs = 0;
	};

	while (phase < 5) {
		Done d;
		{
			std::unique_lock<std::mutex> l(gLock);
			gCv.wait_for(l, std::chrono::milliseconds(200), [] { return !gDone.empty(); });
			if (gDone.empty()) {
				d.buffer = -2;
			} else {
				d = gDone.front();
				gDone.pop_front();
			}
		}
		if (d.buffer >= 0 && !d.status) {
			count++;
			if (!firstTs)
				firstTs = d.result.timestamp_ns;
			if (phase == 3 && st.first_ns && d.result.timestamp_ns >= st.first_ns &&
			    d.result.timestamp_ns <= st.last_ns) {
				if (replayed) {
					if (d.result.timestamp_ns <= replayLast)
						backwards++;
					intervals[int((d.result.timestamp_ns - replayLast) / 500000)]++;
				} else {
					replayFirst = d.result.timestamp_ns;
				}
				replayLast = d.result.timestamp_ns;
				replayed++;
				if (ppm && !saved && replayed == 100) {
					savePpm(s, d.buffer, ppm);
					saved = true;
				}
			}
			lastTs = d.result.timestamp_ns;
			if (held >= 0)
				czcam_release(c, held);
			held = d.buffer;
			czcam_queue(c, cookie++, nullptr);
		} else if (d.buffer != -2) {
			printf("completion status %d\n", d.status);
			break;
		}

		const double t = now() - phaseStart;
		if (phase == 0 && t >= 1.5) {
			report("before");
			ret = czcam_burst_start(c, path, 2500ll << 20, 8ll << 30, every);
			printf("burst start: %d\n", ret);
			if (ret)
				break;
			phase = 1;
		} else if (phase == 1 && t >= seconds) {
			report("capture (viewfinder frames)");
			const double t0 = now();
			ret = czcam_burst_stop(c);
			czcam_burst_get(c, &st);
			printf("burst stop: %d after %.2f s; %lld frames stored, %lld dropped%s, "
			       "%.2f GB = %.2f MB a frame; sensor rate %.1f a second\n",
			       ret, now() - t0, (long long)st.stored, (long long)st.dropped,
			       st.full ? " (FULL)" : "", st.file_bytes / 1073741824.0,
			       st.stored ? st.file_bytes / 1048576.0 / st.stored : 0.0,
			       st.stored > 1 ? (st.stored - 1) * 1e9 / (st.last_ns - st.first_ns) : 0.0);
			phaseStart = now();
			count = 0;
			firstTs = 0;
			phase = 2;
		} else if (phase == 2 && t >= 0.5) {
			report("between");
			ret = czcam_burst_replay(c);
			printf("burst replay: %d\n", ret);
			if (ret)
				break;
			phase = 3;
		} else if (phase == 3) {
			czcam_burst_status now_;
			czcam_burst_get(c, &now_);
			if (now_.state == CZCAM_BURST_IDLE && replayed >= now_.replayed - 8 &&
			    t > 0.3) {
				report("replay");
				printf("replayed frames seen: %d of %lld stored, %d out of order, by "
				       "their timestamps %.1f a second\n",
				       replayed, (long long)st.stored, backwards,
				       replayed > 1 ? (replayed - 1) * 1e9 / (replayLast - replayFirst)
						    : 0.0);
				printf("intervals (ms: frames):");
				for (auto [k, v] : intervals)
					printf(" %.1f: %d", k * 0.5, v);
				printf("\n");
				phase = 4;
			}
		} else if (phase == 4 && t >= 1.0) {
			report("after");
			phase = 5;
		}
	}
	czcam_stop(c);
	czcam_close(c);
	return 0;
}
