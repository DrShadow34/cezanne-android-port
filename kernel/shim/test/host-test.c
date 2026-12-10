// SPDX-License-Identifier: GPL-2.0
/*
 * Runs shim.c's C path on the build host: the phone's boot memory
 * (0x40000000..0x4e000000) is mapped at the same addresses, the kernel blob
 * goes where lk loads it and lk's FDT into lk's dtb slot, then shim_main()
 * runs unmodified. Writes the resulting DTB, the Image at its destination
 * and the shim's log for run.sh to check.
 * usage: host-test <kernel blob> <lk.dtb> <out.dtb> <out.Image> <out.log>
 *        [<failed boots before> <out.ramdisk>]
 * The optional pair sets the shim's failed-boot counter first, fills lk's
 * ramdisk slot with lk's ramdisk size of a pattern, prints the counter
 * afterwards and saves the ramdisk the DTB's initrd range points at.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "../shim.c"

struct desc desc;

void dcache_inval(u64 addr, u64 len) { (void)addr; (void)len; }
void copy_fwd(u64 dst, u64 src, u64 len) { memmove((void *)dst, (void *)src, len); }
void copy_bwd(u64 dst, u64 src, u64 len) { memmove((void *)dst, (void *)src, len); }

#define MEM_BASE	0x40000000UL
#define MEM_SIZE	0x0e000000UL
#define LK_LOAD		0x40080000UL

static long load(const char *path, u64 at, long max)
{
	FILE *f = fopen(path, "rb");
	long n;

	if (!f) { perror(path); exit(2); }
	n = fread((void *)at, 1, max, f);
	fclose(f);
	return n;
}

static void save(const char *path, u64 at, long n)
{
	FILE *f = fopen(path, "wb");

	if (!f || fwrite((void *)at, 1, n, f) != (size_t)n) { perror(path); exit(2); }
	fclose(f);
}

int main(int argc, char **argv)
{
	struct boot b = { 0 };
	long n;

	if (argc != 6 && argc != 8) {
		fprintf(stderr, "usage: %s blob lk.dtb out.dtb out.Image out.log [tries out.rd]\n", argv[0]);
		return 2;
	}
	if (mmap((void *)MEM_BASE, MEM_SIZE, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)MEM_BASE) {
		perror("mmap");
		return 2;
	}
	memset((void *)MEM_BASE, 0xa5, MEM_SIZE);	/* stale DRAM, not zeros */
	n = load(argv[1], LK_LOAD, 0x46e00000 - LK_LOAD);
	memcpy(&desc, (void *)(LK_LOAD + 64), sizeof(desc));
	load(argv[2], DTB_DEST, DTB_SLOT);
	printf("blob %ld B, desc dtb %#lx+%#lx Image %#lx+%#lx\n", n,
	       desc.dtb_off, desc.dtb_size, desc.kern_off, desc.kern_size);

	if (argc == 8) {
		u64 start, end;

		wr64(BOOTSEL_ADDR + 16, BOOTSEL_TRIES_TAG << 32 | strtoul(argv[6], NULL, 0));
		if (!fdt_get_chosen(DTB_DEST, "linux,initrd-start", &start) &&
		    !fdt_get_chosen(DTB_DEST, "linux,initrd-end", &end))
			memset((void *)start, 0x5a, end - start);	/* "lk's ramdisk" */
	}

	shim_main(DTB_DEST, LK_LOAD, &b);

	if (b.x0 != DTB_DEST || b.entry != KERNEL_DEST || b.move_len) {
		fprintf(stderr, "boot: x0 %#lx entry %#lx move %#lx\n", b.x0, b.entry, b.move_len);
		return 1;
	}
	save(argv[3], DTB_DEST, be32(DTB_DEST + 4));
	save(argv[4], KERNEL_DEST, desc.kern_size);
	save(argv[5], LOG_BUF + 12, rd32(LOG_BUF + 8));
	if (argc == 8) {
		u64 start, end, t = rd64(BOOTSEL_ADDR + 16);

		printf("tries %lu\n", (t >> 32) == BOOTSEL_TRIES_TAG ? t & 0xffffffff : 0);
		if (fdt_get_chosen(DTB_DEST, "linux,initrd-start", &start) ||
		    fdt_get_chosen(DTB_DEST, "linux,initrd-end", &end))
			return 1;
		printf("initrd %#lx %#lx\n", start, end);
		save(argv[7], start, end - start);
	}
	/* lk's FDT must be kept intact in the carve-out */
	n = load(argv[2], MEM_BASE, DTB_SLOT);	/* reload into the free start */
	if (memcmp((void *)LKFDT_SAVE, (void *)MEM_BASE, n)) {
		fprintf(stderr, "lk FDT copy differs\n");
		return 1;
	}
	return 0;
}
