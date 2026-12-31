/*
 * apfs-grow: an APFS container made larger where it lies, for a data volume whose partition grew.
 *
 *   apfs-grow info IMAGE            what of the space manager depends on the size
 *   apfs-grow grow IMAGE BLOCKS [LOG]
 *                                   IMAGE, a file or device of at least BLOCKS blocks of 4096, holds a container of
 *                                   fewer: it takes all BLOCKS from here on. LOG: what was written, in order (64-bit
 *                                   byte offset and length, then the bytes), for the same container elsewhere
 *
 * Every file stays where it is. What grows is the list of chunks, and with it the internal pool (the blocks the
 * chunks' bitmaps are written into, three times over): the new pool lies in the first chunk of the new space, the old
 * one's blocks are free after. The change is one transaction of the kernel's own writer (fs/apfs/apfs_w.c, taken in
 * whole for the parts it keeps to itself): until its superblock is down, the container is the old one.
 * The sizes that follow the number of chunks are mkapfs's (tests: tools/apfs/test-grow.sh).
 * Built by tools/apfs/build-grow.sh.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#include "apfs_format.h"
#include "apfs_lib.h"
#include "../../fs/apfs/apfs_w.c"

#define BS 4096

static int fd_dev;
static FILE *wlog;

static int
dev_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	(void)ctx;
	return pread(fd_dev, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static int
dev_store(void *ctx, uint64_t off, const void *buf, size_t len)
{
	uint64_t at[2] = { off, len };

	(void)ctx;
	if (wlog != NULL && (fwrite(at, sizeof(at), 1, wlog) != 1 || fwrite(buf, len, 1, wlog) != 1)) {
		return EIO;
	}
	return pwrite(fd_dev, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static int
dev_sync(void *ctx)
{
	(void)ctx;
	return fsync(fd_dev) == 0 ? 0 : EIO;
}

static void
info(struct apfs_w *w)
{
	struct apfs_spaceman_phys *sm = SM(w);
	struct apfs_nx_superblock *nx = NXSB(w);

	printf("blocks %llu, free %llu, chunks %llu (%u blocks each), chunk-info blocks %u (%u chunks each)\n",
	    (unsigned long long)w->block_count, (unsigned long long)MAIN(w)->sm_free_count, (unsigned long long)w->chunk_count,
	    sm->sm_blocks_per_chunk, w->cib_count, sm->sm_chunks_per_cib);
	printf("internal pool %llu blocks from %llu, its bitmap %u of %u from %llu\n", (unsigned long long)sm->sm_ip_block_count,
	    (unsigned long long)sm->sm_ip_base, sm->sm_ip_bm_size_in_blocks, sm->sm_ip_bm_block_count,
	    (unsigned long long)sm->sm_ip_bm_base);
	printf("free queues' node limits %u %u; rings: %u descriptor, %u data blocks; volumes at most %u\n",
	    sm->sm_fq[APFS_SFQ_IP].sfq_tree_node_limit, sm->sm_fq[APFS_SFQ_MAIN].sfq_tree_node_limit, nx->nx_xp_desc_blocks,
	    nx->nx_xp_data_blocks, nx->nx_max_file_systems);
	printf("space manager %u bytes, its chunk-info addresses at %u; next xid %llu\n", w->sm_size, MAIN(w)->sm_addr_offset,
	    (unsigned long long)w->xid);
}

/* The free queues' limits of nodes, a function of the size: apfsprogs' (lib/parameters.c), which apfsck holds them to */
static uint16_t
ip_node_limit(uint64_t chunks)
{
	uint16_t n = (uint16_t)(3 * (chunks + 751) / 1127 - 1);

	return n == 2 ? 3 : n;
}

static uint16_t
main_node_limit(uint64_t blocks)
{
	uint16_t n = (uint16_t)(blocks < 0x40000 ? 1 + (blocks - 1) / 4544 : blocks < 0x100000 ? 116 + (blocks - 261281) / 2272 : 512);

	return n == 2 ? 3 : n;
}

static int
grow(struct apfs_w *w, uint64_t blocks)
{
	struct apfs_spaceman_phys *sm = SM(w);
	struct apfs_nx_superblock *nx = NXSB(w);
	uint32_t bpc = sm->sm_blocks_per_chunk, per = sm->sm_chunks_per_cib;
	uint64_t was = w->block_count, chunks_was = w->chunk_count, chunks = (blocks + bpc - 1) / bpc;
	uint32_t cibs_was = w->cib_count, cibs = (uint32_t)((chunks + per - 1) / per);
	uint64_t pool_was = sm->sm_ip_block_count, base_was = (uint64_t)sm->sm_ip_base, pool = 3 * (chunks + cibs), base = chunks_was * bpc;
	struct apfs_wcib *cib;
	struct apfs_wblk **bms;
	uint32_t *runs;
	int err;

	if (blocks <= was || base + pool > blocks || pool > bpc) {
		return fail(w, EINVAL, "not a size to grow to: it must be past the old one, with room for the new internal pool");
	}
	if (MAIN(w)->sm_cab_count != 0 || cibs > sm->sm_cibs_per_cab || pool > (uint64_t)sm->sm_ip_bm_size_in_blocks * w->bs * 8 ||
	    MAIN(w)->sm_addr_offset + 8ULL * cibs > w->sm_size) {
		return fail(w, ENOTSUP, "a size whose space manager would need another layout");
	}
	for (uint32_t c = cibs_was; c < cibs; c++) {
		if (*sm64(w, MAIN(w)->sm_addr_offset + 8 * c) != 0) {
			return fail(w, ENOTSUP, "the room for the chunk-info addresses is not empty");
		}
	}
	if (w->fq[APFS_SFQ_IP].count != 0) {
		return fail(w, EIO, "the internal pool's free queue is not empty");
	}
	/* every bitmap there is, in memory: each goes to the new pool */
	for (uint64_t c = 0; c < chunks_was; c++) {
		struct apfs_wblk *bm;

		if (chunk_info(w, c, NULL) == NULL) {
			return fail(w, EIO, "a chunk with no chunk-info entry");
		}
		if (chunk_info(w, c, NULL)->ci_bitmap_addr != 0 && (err = chunk_bitmap(w, c, &bm)) != 0) {
			return err;
		}
	}
	cib = apfs_alloc(cibs * sizeof(*cib));
	bms = apfs_alloc(chunks * sizeof(*bms));
	runs = apfs_alloc(chunks * sizeof(*runs));
	if (cib == NULL || bms == NULL || runs == NULL) {
		return ENOMEM;
	}
	memcpy(cib, w->cib, cibs_was * sizeof(*cib));
	memcpy(bms, w->chunk_bm, chunks_was * sizeof(*bms));
	for (uint32_t c = cibs_was; c < cibs; c++) {
		if ((cib[c].data = apfs_alloc(w->bs)) == NULL) {
			return ENOMEM;
		}
	}
	apfs_free(w->cib, cibs_was * sizeof(*cib));
	apfs_free(w->chunk_bm, chunks_was * sizeof(*bms));
	apfs_free(w->chunk_run, chunks_was * sizeof(*runs));
	for (uint64_t c = 0; c < chunks; c++) {
		runs[c] = APFS_W_RUN_ANY;
	}
	w->cib = cib;
	w->chunk_bm = bms;
	w->chunk_run = runs;
	w->cib_count = cibs;
	w->chunk_count = chunks;
	w->block_count = blocks;
	/* the chunks: the old last one filled up, the new ones all free */
	for (uint64_t c = chunks_was - 1; c < chunks; c++) {
		struct apfs_chunk_info_block *b = (struct apfs_chunk_info_block *)(void *)w->cib[c / per].data;
		struct apfs_chunk_info *ci = &b->cib_chunk_info[c % per];
		uint32_t n = (uint32_t)MIN((uint64_t)bpc, blocks - c * bpc);

		if (c >= chunks_was) {
			b->cib_index = (uint32_t)(c / per);
			b->cib_chunk_info_count = (uint32_t)(c % per) + 1;
			memset(ci, 0, sizeof(*ci));
			ci->ci_addr = (apfs_paddr_t)(c * bpc);
		}
		ci->ci_free_count += n - ci->ci_block_count;
		ci->ci_block_count = n;
		ci->ci_xid = w->xid;
	}
	MAIN(w)->sm_block_count = blocks;
	MAIN(w)->sm_chunk_count = chunks;
	MAIN(w)->sm_cib_count = cibs;
	MAIN(w)->sm_free_count += blocks - was;
	nx->nx_block_count = blocks;
	nx->nx_max_file_systems = (uint32_t)MIN((blocks * w->bs + (512ULL << 20) - 1) / (512ULL << 20), (uint64_t)APFS_NX_MAX_FILE_SYSTEMS);
	/* the pool: the new one's blocks taken, the old one's given back */
	if ((err = mark_main(w, base, pool, true)) != 0 || (err = mark_main(w, base_was, pool_was, false)) != 0) {
		return err;
	}
	sm->sm_ip_base = (apfs_paddr_t)base;
	sm->sm_ip_block_count = pool;
	sm->sm_fq[APFS_SFQ_IP].sfq_tree_node_limit = ip_node_limit(chunks);
	sm->sm_fq[APFS_SFQ_MAIN].sfq_tree_node_limit = main_node_limit(blocks);
	memset(w->ipbm, 0, sm->sm_ip_bm_size_in_blocks * w->bs);
	for (uint64_t c = 0; c < chunks; c++) {
		if (w->chunk_bm[c] != NULL) {
			w->chunk_bm[c]->addr = 0;       /* (its old block went with the old pool) */
			w->chunk_bm[c]->dirty = true;
		}
	}
	for (uint32_t c = 0; c < cibs; c++) {
		w->cib[c].addr = ip_alloc(w);           /* (a place in the pool, which the commit frees as it moves the block on) */
		w->cib[c].dirty = true;
	}
	return apfs_w_commit(w);
}

int
main(int argc, char **argv)
{
	static struct apfs_w w;
	struct apfs_dev dev = { .ctx = NULL, .read = dev_read, .write = dev_store, .flush = dev_sync };
	bool growing = (argc == 4 || argc == 5) && strcmp(argv[1], "grow") == 0;
	uint64_t blocks = growing ? strtoull(argv[3], NULL, 10) : 0;
	int err;

	if (!growing && !(argc == 3 && strcmp(argv[1], "info") == 0)) {
		fprintf(stderr, "usage: apfs-grow info IMAGE | grow IMAGE BLOCKS [LOG]\n");
		return 2;
	}
	if ((fd_dev = open(argv[2], growing ? O_RDWR : O_RDONLY)) < 0) {
		perror(argv[2]);
		return 1;
	}
	dev.size = (uint64_t)lseek(fd_dev, 0, SEEK_END);
	if (growing && dev.size / BS < blocks) {
		fprintf(stderr, "apfs-grow: %s has %llu blocks, not %llu\n", argv[2], (unsigned long long)(dev.size / BS), (unsigned long long)blocks);
		return 1;
	}
	if (growing && argc == 5 && (wlog = fopen(argv[4], "wb")) == NULL) {
		perror(argv[4]);
		return 1;
	}
	if ((err = apfs_w_open(&w, &dev)) != 0) {
		fprintf(stderr, "apfs-grow: %s: %s (%s)\n", argv[2], strerror(err), w.why ? w.why : "");
		return 1;
	}
	info(&w);
	if (growing) {
		if ((err = grow(&w, blocks)) != 0) {
			fprintf(stderr, "apfs-grow: %s; nothing of it is live\n", w.why ? w.why : strerror(err));
			return 1;
		}
		printf("grown:\n");
		apfs_w_close(&w);
		if ((err = apfs_w_open(&w, &dev)) != 0) {
			fprintf(stderr, "apfs-grow: it does not open again: %s (%s)\n", strerror(err), w.why ? w.why : "");
			return 1;
		}
		info(&w);
	}
	apfs_w_close(&w);
	if (wlog != NULL && fclose(wlog) != 0) {
		perror(argv[4]);
		return 1;
	}
	return close(fd_dev) != 0;
}
