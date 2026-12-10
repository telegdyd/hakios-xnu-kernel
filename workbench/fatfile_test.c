/*
 * The FAT reader the modem's firmware is taken through (drivers/board/fatfile.h, used by board/mpss.c over the phone's
 * "modem" partition), compiled as it is, over volumes made here in memory: FAT16 as that partition is (checked against
 * the OnePlus 10 Pro's own NON-HLOS by hand: modem.mdt, a 43 MB segment and modem_pr/mcfg/... read the same as 7-Zip's),
 * FAT12 and FAT32; long names and case; files in pieces; and volumes that are broken.
 *
 *   fatfile_test SCENARIO
 */
#include "fakekernel.h"

static unsigned allocated;
#define fat_alloc(size)         (allocated++, calloc(1, (size)))
#define fat_free(pointer, size) (allocated--, free(pointer))
#include "board/fatfile.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- a volume made here ---------------------------------------------------------------------------- */

#define SECTOR          512

static uint8_t *disk;
static uint64_t disk_bytes;
static unsigned reads;

static int
disk_read(void *context, uint64_t offset, uint8_t *buffer, uint64_t length)
{
	(void)context;
	reads++;
	if (offset > disk_bytes || length > disk_bytes - offset) {
		return EIO;
	}
	memcpy(buffer, disk + offset, length);
	return 0;
}

static struct {
	unsigned bits, spc, reserved, fat_sectors, root_entries, clusters;
	uint64_t fat, root, data;
	uint32_t root_cluster;
} made;

static void
put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void
put32(uint8_t *p, uint32_t v)
{
	put16(p, v);
	put16(p + 2, v >> 16);
}

static void
fat_set(uint32_t c, uint32_t next)
{
	uint8_t *f = disk + made.fat;

	if (made.bits == 12) {
		uint32_t at = c + c / 2, word = f[at] | f[at + 1] << 8;

		word = (c & 1) ? (word & 0x000f) | next << 4 : (word & 0xf000) | (next & 0xfff);
		put16(f + at, word);
	} else if (made.bits == 16) {
		put16(f + 2 * c, next);
	} else {
		put32(f + 4 * c, next);
	}
}

static uint8_t *
cluster_at(uint32_t c)
{
	return disk + made.data + (uint64_t)(c - 2) * made.spc * SECTOR;
}

/* a volume of `clusters` clusters of `spc` sectors, FAT12/16/32 by that count */
static void
volume(unsigned clusters, unsigned spc)
{
	unsigned bits = clusters < 4085 ? 12 : clusters < 65525 ? 16 : 32;
	unsigned root_entries = bits == 32 ? 0 : 512, root_sectors = root_entries * 32 / SECTOR;
	unsigned fat_sectors = (unsigned)(((uint64_t)(clusters + 2) * bits / 8 + SECTOR - 1) / SECTOR);
	unsigned reserved = bits == 32 ? 32 : 4, total = reserved + 2 * fat_sectors + root_sectors + clusters * spc;
	uint8_t *b;

	free(disk);
	disk_bytes = (uint64_t)total * SECTOR;
	disk = calloc(1, disk_bytes);
	memset(&made, 0, sizeof(made));
	made.bits = bits;
	made.spc = spc;
	made.clusters = clusters;
	made.fat = (uint64_t)reserved * SECTOR;
	made.root = made.fat + 2ull * fat_sectors * SECTOR;
	made.data = made.root + (uint64_t)root_sectors * SECTOR;
	b = disk;
	b[0] = 0xeb;
	put16(b + 11, SECTOR);
	b[13] = (uint8_t)spc;
	put16(b + 14, reserved);
	b[16] = 2;
	put16(b + 17, root_entries);
	if (total < 65536 && bits != 32) {
		put16(b + 19, total);
	} else {
		put32(b + 32, total);
	}
	if (bits == 32) {
		put32(b + 36, fat_sectors);
		put32(b + 44, 2);
		made.root_cluster = 2;
	} else {
		put16(b + 22, fat_sectors);
	}
	b[510] = 0x55;
	b[511] = 0xaa;
	fat_set(0, 0xffffff8);
	fat_set(1, 0xfffffff);
	if (bits == 32) {
		fat_set(2, 0xfffffff);          /* the root: one cluster */
	}
}

static uint32_t next_free = 3;          /* (2 is the FAT32 root's) */

static uint32_t
end_mark(void)
{
	return made.bits == 12 ? 0xfff : made.bits == 16 ? 0xffff : 0x0fffffff;
}

/* a chain of n clusters starting at the next free one, each `gap` clusters after the last (1: consecutive) */
static uint32_t
chain(unsigned n, unsigned gap)
{
	uint32_t first = next_free, c = first;

	for (unsigned i = 0; i < n; i++) {
		uint32_t next = c + gap;

		fat_set(c, i + 1 < n ? next : end_mark());
		if (i + 1 < n) {
			c = next;
		}
	}
	next_free = c + 1;
	return first;
}

static uint8_t
short_sum(const uint8_t *name11)
{
	uint8_t sum = 0;

	for (unsigned i = 0; i < 11; i++) {
		sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name11[i]);
	}
	return sum;
}

/*
 * An entry in a directory's bytes at slot *slot: the short name `short11` (11 characters, padded), the long name
 * `long_name` before it when there is one.
 */
static void
entry(uint8_t *dir, unsigned *slot, const char *short11, const char *long_name, uint8_t attributes, uint32_t cluster,
    uint32_t size)
{
	uint8_t sum = short_sum((const uint8_t *)short11);

	if (long_name != NULL) {
		static const uint8_t places[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
		size_t length = strlen(long_name);
		unsigned parts = (unsigned)((length + 12) / 13);

		for (unsigned part = parts; part >= 1; part--) {
			uint8_t *e = dir + 32 * (*slot)++;

			memset(e, 0, 32);
			e[0] = (uint8_t)(part | (part == parts ? 0x40 : 0));
			e[11] = 0x0f;
			e[13] = sum;
			for (unsigned i = 0; i < 13; i++) {
				size_t at = (part - 1) * 13 + i;
				uint16_t ch = at < length ? (uint8_t)long_name[at] : at == length ? 0 : 0xffff;

				put16(e + places[i], ch);
			}
		}
	}
	{
		uint8_t *e = dir + 32 * (*slot)++;

		memset(e, 0, 32);
		memcpy(e, short11, 11);
		e[11] = attributes;
		put16(e + 26, cluster);
		put16(e + 20, made.bits == 32 ? cluster >> 16 : 0);
		put32(e + 28, size);
	}
}

static uint8_t *
root_dir(void)
{
	return made.bits == 32 ? cluster_at(made.root_cluster) : disk + made.root;
}

/* a file's bytes: its offset into the pattern, so each file and each place in it is known */
static uint8_t
pattern(uint32_t seed, uint64_t at)
{
	return (uint8_t)((at * 131 + seed * 7 + (at >> 9)) & 0xff);
}

static void
fill(uint32_t first, uint32_t size, uint32_t seed)
{
	uint32_t c = first, cluster = made.spc * SECTOR;

	for (uint64_t at = 0; at < size; at++) {
		if (at != 0 && at % cluster == 0) {
			struct fat_volume v = { .bits = made.bits, .fat = disk + made.fat, .clusters = made.clusters };

			c = fat_next(&v, c);
		}
		cluster_at(c)[at % cluster] = pattern(seed, at);
	}
}

static uint32_t
file_in(uint8_t *dir, unsigned *slot, const char *short11, const char *long_name, uint32_t size, uint32_t seed, unsigned gap)
{
	uint32_t cluster_bytes = made.spc * SECTOR, n = (size + cluster_bytes - 1) / cluster_bytes;
	uint32_t first = size == 0 ? 0 : chain(n, gap);

	entry(dir, slot, short11, long_name, 0x20, first, size);
	if (size != 0) {
		fill(first, size, seed);
	}
	return first;
}

/* the layout of the phone's partition: image/modem.mdt, image/modem.b08 in pieces, image/modem_pr/mcfg/mbn_hw.txt */
static void
modem_like(unsigned clusters, unsigned spc)
{
	unsigned root_slot = 0, image_slot = 0, pr_slot = 0, mcfg_slot = 0;
	uint32_t image, pr, mcfg;
	uint8_t *dir;

	volume(clusters, spc);
	next_free = 3;
	entry(root_dir(), &root_slot, "NON-HLOS   ", NULL, 0x08, 0, 0);          /* the label */
	image = chain(1, 1);
	entry(root_dir(), &root_slot, "IMAGE      ", "image", 0x10, image, 0);
	entry(root_dir(), &root_slot, "VERINFO    ", "verinfo", 0x10, 0, 0);
	dir = cluster_at(image);
	entry(dir, &image_slot, "MODEM~1 DEL", "deleted.bin", 0x20, 0, 0);
	dir[32 * (image_slot - 1)] = 0xe5;                                       /* deleted, with its long name before it */
	dir[32 * (image_slot - 2)] = 0xe5;
	file_in(dir, &image_slot, "MODEM   MDT", NULL, 5584, 1, 1);
	file_in(dir, &image_slot, "MODEM   B08", NULL, 3 * spc * SECTOR + 100, 2, 3);  /* in pieces, apart */
	file_in(dir, &image_slot, "MODEM   B09", NULL, 9 * spc * SECTOR, 3, 1);         /* consecutive: one read */
	file_in(dir, &image_slot, "EMPTY   TXT", NULL, 0, 0, 1);
	pr = chain(1, 1);
	entry(dir, &image_slot, "MODEM_PR   ", "modem_pr", 0x10, pr, 0);
	dir = cluster_at(pr);
	mcfg = chain(1, 1);
	entry(dir, &pr_slot, "MCFG       ", "mcfg", 0x10, mcfg, 0);
	dir = cluster_at(mcfg);
	file_in(dir, &mcfg_slot, "MBN_HW~1TXT", "mbn_hw.txt", 407, 4, 1);
	file_in(dir, &mcfg_slot, "A_VERY~1BIN", "a_very_long_name_of_more_than_thirteen.bin", 70, 5, 1);
}

static void
check_file(struct fat_volume *v, const char *path, uint64_t size, uint32_t seed)
{
	uint8_t *data = NULL;
	uint64_t got = 0;
	int error = fat_file(v, path, 1u << 30, &data, &got);
	uint64_t wrong = 0;

	CHECK(error == 0, "%s: %d", path, error);
	if (error != 0) {
		return;
	}
	CHECK(got == size, "%s: %llu bytes, not %llu", path, (unsigned long long)got, (unsigned long long)size);
	for (uint64_t at = 0; at < got && at < size; at++) {
		wrong += data[at] != pattern(seed, at);
	}
	CHECK(wrong == 0, "%s: %llu bytes not the file's", path, (unsigned long long)wrong);
	fat_free(data, got != 0 ? got : 1);
}

static void
check_missing(struct fat_volume *v, const char *path, int expected)
{
	uint8_t *data = (uint8_t *)1;
	uint64_t size = 1;
	int error = fat_file(v, path, 1u << 30, &data, &size);

	CHECK(error == expected, "%s: %d, not %d", path, error, expected);
	CHECK(data == NULL && size == 0, "%s: something given", path);
}

static void
layout(unsigned clusters, unsigned spc, unsigned bits)
{
	struct fat_volume v;
	unsigned before;

	modem_like(clusters, spc);
	CHECK(fat_open(&v, disk_read, NULL) == 0, "open");
	CHECK(v.bits == bits, "FAT%u, not FAT%u", v.bits, bits);
	check_file(&v, "image/modem.mdt", 5584, 1);
	check_file(&v, "IMAGE/MODEM.B08", 3 * spc * SECTOR + 100, 2);
	before = reads;
	check_file(&v, "image/modem.b09", 9 * spc * SECTOR, 3);
	/* the root, image/, then the nine clusters at once */
	CHECK(reads - before == 3, "%u reads", reads - before);
	check_file(&v, "image/modem_pr/mcfg/mbn_hw.txt", 407, 4);
	check_file(&v, "Image/Modem_PR/MCFG/A_Very_Long_Name_Of_More_Than_Thirteen.BIN", 70, 5);
	check_file(&v, "image/modem_pr/mcfg/MBN_HW~1.TXT", 407, 4);     /* its short name too */
	check_file(&v, "image/empty.txt", 0, 0);
	check_missing(&v, "image/deleted.bin", ENOENT);
	check_missing(&v, "image/modem.b10", ENOENT);
	check_missing(&v, "image", ENOENT);                             /* a directory is not a file */
	check_missing(&v, "image/modem.mdt/x", ENOENT);                 /* nor is a file a directory */
	check_missing(&v, "verinfo/x", ENOENT);                         /* an empty directory, no cluster */
	check_missing(&v, "non-hlos", ENOENT);                          /* the label is no file */
	check_missing(&v, "", ENOENT);
	check_missing(&v, "image//modem.mdt", ENOENT);
	{
		uint8_t *data;
		uint64_t size;

		CHECK(fat_file(&v, "image/modem.b09", 100, &data, &size) == EFBIG, "a file larger than allowed");
	}
	fat_close(&v);
	CHECK(allocated == 0, "%u allocations not given back", allocated);
}

static void
fat16(void)
{
	layout(19193, 32, 16);          /* as the phone's: 16 KB clusters */
}

static void
fat12(void)
{
	layout(2000, 1, 12);
}

static void
fat32(void)
{
	layout(70000, 1, 32);
}

/* a chain that comes back on itself, and one that ends before its file does */
static void
broken(void)
{
	struct fat_volume v;
	unsigned slot = 0;
	uint32_t looped, short_chain;

	volume(19193, 1);
	next_free = 3;
	looped = file_in(root_dir(), &slot, "LOOP    BIN", NULL, 5 * SECTOR, 1, 2);
	fat_set(looped + 8, looped);    /* the last cluster back to the first */
	entry(root_dir(), &slot, "HUGE    BIN", NULL, 0x20, looped, 50000 * SECTOR);
	short_chain = file_in(root_dir(), &slot, "SHORT   BIN", NULL, SECTOR, 2, 1);
	entry(root_dir(), &slot, "LONGER  BIN", NULL, 0x20, short_chain, 4 * SECTOR);
	entry(root_dir(), &slot, "OUTSIDE BIN", NULL, 0x20, 19300, SECTOR);  /* past the last cluster, 19194 */
	CHECK(fat_open(&v, disk_read, NULL) == 0, "open");
	check_missing(&v, "huge.bin", EIO);
	check_missing(&v, "longer.bin", EIO);
	check_missing(&v, "outside.bin", EIO);
	check_file(&v, "short.bin", SECTOR, 2);
	fat_close(&v);
	CHECK(allocated == 0, "%u allocations not given back", allocated);
}

/* what is not a FAT volume, or cannot be read */
static void
not_fat(void)
{
	struct fat_volume v;

	volume(19193, 32);
	disk[511] = 0;
	CHECK(fat_open(&v, disk_read, NULL) == EINVAL, "no signature");
	volume(19193, 32);
	disk[13] = 3;
	CHECK(fat_open(&v, disk_read, NULL) == EINVAL, "3 sectors a cluster");
	volume(19193, 32);
	put16(disk + 17, 0);            /* FAT16 by its count, no root entries */
	CHECK(fat_open(&v, disk_read, NULL) == EINVAL, "a FAT16 volume without a root");
	volume(19193, 32);
	put16(disk + 22, 1);            /* a FAT too small for its clusters */
	CHECK(fat_open(&v, disk_read, NULL) == EINVAL, "a FAT too small");
	disk_bytes = 100;
	CHECK(fat_open(&v, disk_read, NULL) == EIO, "a read that fails");
	{
		uint8_t *data;
		uint64_t size;
		struct fat_volume none;

		memset(&none, 0, sizeof(none));
		CHECK(fat_file(&none, "image/modem.mdt", 1, &data, &size) == ENXIO, "a volume not opened");
	}
	CHECK(allocated == 0, "%u allocations not given back", allocated);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "fat16", fat16 }, { "fat12", fat12 }, { "fat32", fat32 }, { "broken", broken }, { "not_fat", not_fat },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-16s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
