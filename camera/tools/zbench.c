#define _GNU_SOURCE
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "zstd.h"
#include "lz4.h"
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
#define W 1920
#define H 1080
static uint16_t *in;
static uint8_t *tmp, *out;
static size_t cap;
/* filters: 16-bit raw -> tmp, returns bytes */
static size_t f_none(void) { memcpy(tmp, in, W * H * 2); return W * H * 2; }
/* 4 pixels -> 5 bytes */
static size_t f_pack10(void)
{
	uint8_t *o = tmp;
	for (size_t i = 0; i < W * H; i += 4) {
		uint64_t v = (uint64_t)in[i] | (uint64_t)in[i + 1] << 10 | (uint64_t)in[i + 2] << 20 | (uint64_t)in[i + 3] << 30;
		memcpy(o, &v, 8); o += 5;
	}
	return o - tmp;
}
/* difference to the same-colour pixel on the left, low bytes then high bytes */
static size_t f_delta_planes(void)
{
	uint8_t *lo = tmp, *hi = tmp + W * H;
	for (int y = 0; y < H; y++) {
		const uint16_t *r = in + (size_t)y * W;
		lo[0] = r[0]; hi[0] = r[0] >> 8; lo[1] = r[1]; hi[1] = r[1] >> 8;
		for (int x = 2; x < W; x++) {
			int d = r[x] - r[x - 2];
			unsigned z = (unsigned)((d << 1) ^ (d >> 31));	/* zigzag */
			lo[x] = z; hi[x] = z >> 8;
		}
		lo += W; hi += W;
	}
	return W * H * 2;
}
/* the same, the zigzag differences as 8 bits when they all fit a row, else 16 */
static size_t f_delta8(void)
{
	uint8_t *o = tmp;
	for (int y = 0; y < H; y++) {
		const uint16_t *r = in + (size_t)y * W;
		uint8_t *flag = o++;
		unsigned big = 0;
		uint16_t z[W];
		z[0] = r[0]; z[1] = r[1];
		for (int x = 2; x < W; x++) { int d = r[x] - r[x - 2]; z[x] = (d << 1) ^ (d >> 31); big |= z[x]; }
		if (big < 256) { *flag = 0; memcpy(o, &z[0], 4); o += 4; for (int x = 2; x < W; x++) *o++ = z[x]; }
		else { *flag = 1; memcpy(o, z, W * 2); o += W * 2; }
	}
	return o - tmp;
}
static size_t c_store(const void *s, size_t n) { memcpy(out, s, n); return n; }
static int zl;
static size_t c_zstd(const void *s, size_t n) { return ZSTD_compress(out, cap, s, n, zl); }
static size_t c_lz4(const void *s, size_t n) { return LZ4_compress_fast(s, (char *)out, n, cap, zl); }
int main(int argc, char **argv)
{
	cpu_set_t set; CPU_ZERO(&set); CPU_SET(argc > 2 ? atoi(argv[2]) : 7, &set); sched_setaffinity(0, sizeof(set), &set);
	FILE *f = fopen(argv[1], "r");
	in = malloc(W * H * 2); cap = W * H * 4; tmp = malloc(cap); out = malloc(cap);
	if (!f || fread(in, 1, W * H * 2, f) != W * H * 2) return 1;
	struct { const char *name; size_t (*fn)(void); } filters[] = {
		{ "raw16", f_none }, { "pack10", f_pack10 }, { "delta+planes", f_delta_planes }, { "delta8", f_delta8 } };
	struct { const char *name; size_t (*fn)(const void *, size_t); int level; } comps[] = {
		{ "store", c_store, 0 }, { "lz4", c_lz4, 1 }, { "zstd -5", c_zstd, -5 }, { "zstd -1", c_zstd, -1 },
		{ "zstd 1", c_zstd, 1 }, { "zstd 3", c_zstd, 3 } };
	printf("%s: MB/s of 16-bit input on one core, output as %% of pack10 (2.59 MB)\n", argv[1]);
	for (unsigned i = 0; i < 4; i++)
		for (unsigned j = 0; j < 6; j++) {
			size_t n = 0, c = 0; int reps = 0;
			double t0 = now(), t;
			do { n = filters[i].fn(); zl = comps[j].level; c = comps[j].fn(tmp, n); reps++; } while ((t = now()) - t0 < 0.5);
			printf("  %-13s %-8s %6.0f MB/s  %5.1f %%  (%.2f MB)\n", filters[i].name, comps[j].name,
			       reps * (W * H * 2 / 1048576.0) / (t - t0), 100.0 * c / (W * H * 10 / 8), c / 1048576.0);
		}
	return 0;
}
