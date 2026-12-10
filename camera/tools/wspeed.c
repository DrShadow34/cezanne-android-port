#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
/* wspeed <file> <GB> <direct 0|1> [chunk MB]: incompressible data, MB/s per GB written */
int main(int argc, char **argv)
{
	int gb = atoi(argv[2]), direct = atoi(argv[3]);
	size_t chunk = (argc > 4 ? atoi(argv[4]) : 8) << 20, pool = 256u << 20;
	unsigned char *buf;
	if (posix_memalign((void **)&buf, 4096, pool)) return 1;
	unsigned long long x = 88172645463325252ull;
	for (size_t i = 0; i < pool; i += 8) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; memcpy(buf + i, &x, 8); }
	int fd = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC | (direct ? O_DIRECT : 0), 0600);
	if (fd < 0) { perror("open"); return 1; }
	double t0 = now(), tg = t0;
	size_t off = 0;
	for (long long done = 0; done < (long long)gb << 30;) {
		ssize_t w = write(fd, buf + off, chunk);
		if (w <= 0) { perror("write"); return 1; }
		off = (off + chunk) % pool;
		done += w;
		if (!(done & ((1ll << 30) - 1))) { double t = now(); printf("%.0f ", 1024 / (t - tg)); fflush(stdout); tg = t; }
	}
	double t1 = now();
	fsync(fd);
	double t2 = now();
	close(fd);
	printf("\n%s: %d GB in %.2f s = %.0f MB/s (fsync %.2f s more: %.0f MB/s)\n", direct ? "direct" : "buffered",
	       gb, t1 - t0, gb * 1024 / (t1 - t0), t2 - t1, gb * 1024 / (t2 - t0));
	return 0;
}
