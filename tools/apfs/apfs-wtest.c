/*
 * Tests of the APFS write path's pieces on the build machine, against images that apfsck (apfsprogs) then judges.
 *
 *   apfs-wtest commit IMAGE [N] N transactions (1) that change nothing: the checkpoint machinery alone
 *   apfs-wtest mkdirs IMAGE N   N directories (and as many empty files) made under the root, one transaction
 *   apfs-wtest files IMAGE N SEED  N files of random sizes written (some appended to, some overwritten in the middle),
 *                               every third one removed after, over several transactions; each kept file's contents
 *                               into DIR (IMAGE.expect/NAME) for the comparison with what the reader reads
 *   apfs-wtest ops IMAGE N SEED [PER]  N random operations against a model in memory (mkdir, create, write anywhere,
 *                               truncate either way, rename -- over an existing name too --, unlink, rmdir, symlink,
 *                               setxattr, removexattr, chmod), a commit every PER (10); then what the model says the
 *                               volume holds into IMAGE.census (as apfs-tool census prints it) and IMAGE.xattrs
 *   apfs-wtest ops2 IMAGE N SEED [PER]  the same against a model of inodes and names apart: hard links, renames over
 *                               and swaps, xattrs long enough for a stream of their own, copies (clonefile's),
 *                               files removed while "open" (orphans) and purged later; the contents and attributes
 *                               read back through the writer's own reading at the end, then IMAGE.census and
 *                               IMAGE.xattrs as for ops
 *   apfs-wtest frees IMAGE FILES RUNS [HOW]  FILES files of RUNS runs of one block each, the runs spread over every chunk of
 *                               the container; then all of them removed while "open" and purged, the transactions
 *                               deferred and committed by the kernel's rule (apfs_rw.c): when the queues are full, or an
 *                               operation says EAGAIN. Every commit must go through, and every block come back. HOW:
 *                               "truncate": cut to a third first, what is left where it was; "stop": it ends after the
 *                               first purge that wanted a commit (the image then is a crash's: purge IMAGE goes on);
 *                               "allocate": the second file's runs on are made in one transaction, which nobody commits
 *                               in time
 *   apfs-wtest full IMAGE FILES XATTRS  a phone's data volume nearly full and in pieces (one free run every 128 blocks, 7
 *                               long at most, 2 % free in all), then FILES files of 1 MB and XATTRS attributes of 800 KB made
 *                               on it, some of them removed and made again: each takes the longest runs there are, none
 *                               makes the rest wait, and all reads back
 *   apfs-wtest big IMAGE RUNS   two files of RUNS runs of blocks on a phone's volume: one removed, one cut to a third, as the
 *                               kernel does it, in steps, with other files made and removed and commits in between; none of
 *                               the steps, and no commit, holds the volume for long
 *   apfs-wtest big IMAGE RUNS stop   the same, and the power goes after a commit in the middle of the cut
 *   apfs-wtest big IMAGE RUNS after  what is there then: the file as long as it was cut to, and no longer by what is past
 *                               its end; that given back, and the file grown again, it has a hole there
 *   apfs-wtest repack IMAGE     every B-tree node of the image taken apart and put together again
 *                               (apfs_enode_load / apfs_enode_store), its checksum made anew, written back in place:
 *                               apfsck must find the image as sound as before
 *
 * Built by tools/apfs/build-wtest.sh from the kernel's own files.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#include "apfs_format.h"
#include "apfs_lib.h"
#include "apfs_node.h"
#include "apfs_w.h"
#include "apfs_fsw.h"

#define BS 4096

static uint32_t
rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void
seal(uint8_t *blk)
{
	uint64_t sum = apfs_fletcher64(blk + 8, BS - 8);

	memcpy(blk, &sum, 8);
}

/* The key and value sizes of a fixed-size tree, by its subtype; 0 for a tree of variable sizes */
static void
fixed_sizes(uint32_t subtype, uint32_t *ks, uint32_t *vs)
{
	*ks = *vs = 0;
	switch (subtype) {
	case APFS_OBJECT_TYPE_OMAP:
		*ks = 16;
		*vs = 16;
		break;
	case APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE:
		*ks = 16;
		*vs = 8;
		break;
	}
}

static int
cmd_repack(const char *path)
{
	int fd = open(path, O_RDWR);
	uint8_t blk[BS], again[BS], data[BS], data2[BS];
	uint64_t nodes = 0, changed = 0, failed = 0;
	off_t size;

	if (fd < 0) {
		perror(path);
		return 1;
	}
	size = lseek(fd, 0, SEEK_END);
	for (off_t at = 0; at + BS <= size; at += BS) {
		struct apfs_enode n, m;
		uint32_t type, subtype, ks, vs;

		if (pread(fd, blk, BS, at) != BS) {
			perror("read");
			return 1;
		}
		if (!apfs_checksum_ok(blk, BS)) {
			continue;
		}
		type = rd32(blk + 24) & APFS_OBJECT_TYPE_MASK;
		subtype = rd32(blk + 28);
		if (type != APFS_OBJECT_TYPE_BTREE && type != APFS_OBJECT_TYPE_BTREE_NODE) {
			continue;
		}
		fixed_sizes(subtype, &ks, &vs);
		if (apfs_enode_load(&n, data, blk, BS, ks, vs) != 0) {
			printf("block %lld: does not load\n", (long long)(at / BS));
			failed++;
			continue;
		}
		nodes++;
		memcpy(again, blk, BS);
		if (apfs_enode_store(&n, again) != 0) {
			printf("block %lld: does not store\n", (long long)(at / BS));
			failed++;
			continue;
		}
		seal(again);
		/* what was stored loads back as the same records */
		if (apfs_enode_load(&m, data2, again, BS, ks, vs) != 0 || m.nrec != n.nrec) {
			printf("block %lld: stored, does not load back the same\n", (long long)(at / BS));
			failed++;
			continue;
		}
		for (uint32_t i = 0; i < n.nrec; i++) {
			if (m.rec[i].klen != n.rec[i].klen || m.rec[i].vlen != n.rec[i].vlen || m.rec[i].ghost != n.rec[i].ghost ||
			    memcmp(apfs_enode_key(&m, i), apfs_enode_key(&n, i), n.rec[i].klen) != 0 ||
			    memcmp(apfs_enode_val(&m, i), apfs_enode_val(&n, i), n.rec[i].vlen) != 0) {
				printf("block %lld: record %u differs after a round trip\n", (long long)(at / BS), i);
				failed++;
				break;
			}
		}
		if (memcmp(again, blk, BS) != 0) {
			changed++;
			if (pwrite(fd, again, BS, at) != BS) {
				perror("write");
				return 1;
			}
		}
	}
	close(fd);
	printf("repack: %llu nodes, %llu written back changed, %llu failed\n", (unsigned long long)nodes,
	    (unsigned long long)changed, (unsigned long long)failed);
	return failed != 0;
}

static int fd_dev;

static int
dev_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	(void)ctx;
	return pread(fd_dev, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static int
dev_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	(void)ctx;
	return pwrite(fd_dev, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static int
open_w(const char *path, struct apfs_w *w)
{
	struct apfs_dev dev = { .ctx = NULL, .read = dev_read, .write = dev_write };
	int err;

	if ((fd_dev = open(path, O_RDWR)) < 0) {
		perror(path);
		return 1;
	}
	dev.size = (uint64_t)lseek(fd_dev, 0, SEEK_END);
	if ((err = apfs_w_open(w, &dev)) != 0) {
		fprintf(stderr, "apfs_w_open: %d (%s)\n", err, w->why ? w->why : "");
		return 1;
	}
	return 0;
}

static int
cmd_commit(const char *path, int n)
{
	static struct apfs_w w;
	int err;

	if (open_w(path, &w) != 0) {
		return 1;
	}
	for (int i = 0; i < n; i++) {
		if ((err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "commit %d: %d (%s)\n", i, err, w.why ? w.why : "");
			return 1;
		}
	}
	printf("commit: %d transactions, the next xid %llu\n", n, (unsigned long long)w.xid);
	apfs_w_close(&w);
	close(fd_dev);
	return 0;
}

static int
cmd_mkdirs(const char *path, int n, int per_txn)
{
	static struct apfs_w w;
	static struct apfs_wvol v;
	int err;

	if (open_w(path, &w) != 0) {
		return 1;
	}
	for (int i = 0; i < n;) {
		if ((err = apfs_wvol_open(&w, 0, &v)) != 0) {
			fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		v.now = 1764400000ull * 1000000000ull + (uint64_t)i;
		for (int k = 0; k < per_txn && i < n; k++, i++) {
			char name[64];
			uint64_t id;

			snprintf(name, sizeof(name), "dir-%05d", i);
			if ((err = apfs_fs_mkdir(&v, APFS_ROOT_DIR_INO_NUM, name, 0755, &id)) != 0) {
				fprintf(stderr, "mkdir %s: %d (%s)\n", name, err, w.why ? w.why : "");
				return 1;
			}
			snprintf(name, sizeof(name), "file-%05d", i);
			if ((err = apfs_fs_create(&v, APFS_ROOT_DIR_INO_NUM, name, 0644, &id)) != 0) {
				fprintf(stderr, "create %s: %d (%s)\n", name, err, w.why ? w.why : "");
				return 1;
			}
		}
		if ((err = apfs_wvol_flush(&v)) != 0 || (err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "flush/commit: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		apfs_wvol_close(&v);
	}
	printf("mkdirs: %d directories and files, the next xid %llu\n", n, (unsigned long long)w.xid);
	apfs_w_close(&w);
	close(fd_dev);
	return 0;
}

static uint32_t rng;

static uint32_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

/* A file cut, an orphan purged, with all the steps that takes */
static int
truncate_all(struct apfs_wvol *v, uint64_t id, uint64_t size)
{
	int err;

	for (err = apfs_fs_truncate(v, id, size); err == EAGAIN; err = apfs_fs_cut(v, id)) {
	}
	return err;
}

static int
purge_all(struct apfs_wvol *v, uint64_t id)
{
	int err;

	while ((err = apfs_fs_purge(v, id)) == EAGAIN) {
	}
	return err;
}

static int
cmd_files(const char *path, int n, uint32_t seed)
{
	static struct apfs_w w;
	static struct apfs_wvol v;
	char dir[1024];
	int err;

	rng = seed ? seed : 1;
	snprintf(dir, sizeof(dir), "%s.expect", path);
	mkdir(dir, 0755);
	if (open_w(path, &w) != 0) {
		return 1;
	}
	for (int i = 0; i < n;) {
		if ((err = apfs_wvol_open(&w, 0, &v)) != 0) {
			fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		v.now = 1764400000ull * 1000000000ull + (uint64_t)i;
		for (int k = 0; k < 10 && i < n; k++, i++) {
			char name[64], ep[1200];
			uint64_t id, size = rnd() % 200000, at = 0;
			uint8_t *data = calloc(1, size + 1);
			FILE *f;

			for (uint64_t b = 0; b < size; b++) {
				data[b] = (uint8_t)(rnd() >> 7);
			}
			snprintf(name, sizeof(name), "f%05d", i);
			if ((err = apfs_fs_create(&v, APFS_ROOT_DIR_INO_NUM, name, 0644, &id)) != 0) {
				fprintf(stderr, "create %s: %d (%s)\n", name, err, w.why ? w.why : "");
				return 1;
			}
			/* in pieces of random lengths */
			while (at < size) {
				uint64_t piece = 1 + rnd() % 70000;

				piece = piece > size - at ? size - at : piece;
				if ((err = apfs_fs_write(&v, id, at, data + at, piece)) != 0) {
					fprintf(stderr, "write %s: %d (%s)\n", name, err, w.why ? w.why : "");
					return 1;
				}
				at += piece;
			}
			/* and a stretch in the middle written again */
			if (size > 100) {
				uint64_t o = rnd() % (size - 50), l = 1 + rnd() % 50;

				for (uint64_t b = o; b < o + l; b++) {
					data[b] ^= 0x5a;
				}
				if ((err = apfs_fs_write(&v, id, o, data + o, l)) != 0) {
					fprintf(stderr, "rewrite %s: %d\n", name, err);
					return 1;
				}
			}
			snprintf(ep, sizeof(ep), "%s/%s", dir, name);
			if ((f = fopen(ep, "wb")) != NULL) {
				fwrite(data, 1, size, f);
				fclose(f);
			}
			free(data);
			if (i % 3 == 2) {
				/* one made before in this transaction or an earlier one: removed */
				snprintf(name, sizeof(name), "f%05d", i - 1);
				if ((err = apfs_fs_unlink(&v, APFS_ROOT_DIR_INO_NUM, name)) != 0) {
					fprintf(stderr, "unlink %s: %d (%s)\n", name, err, w.why ? w.why : "");
					return 1;
				}
				snprintf(ep, sizeof(ep), "%s/%s", dir, name);
				unlink(ep);
			}
		}
		if ((err = apfs_wvol_flush(&v)) != 0 || (err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "flush/commit: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		apfs_wvol_close(&v);
	}
	printf("files: %d written, the next xid %llu\n", n, (unsigned long long)w.xid);
	apfs_w_close(&w);
	close(fd_dev);
	return 0;
}

/* ---- the model ---- */

#define M_MAX 400
#define M_XA  4

struct mnode {
	bool     used;
	int      parent;
	char     name[48];
	int      type;                  /* APFS_DT_DIR, _REG, _LNK */
	uint64_t id;
	uint8_t *data;
	uint64_t size;
	uint16_t mode;
	char     target[96];
	int      nxa;
	char     xname[M_XA][24];
	uint32_t xlen[M_XA];
	uint8_t  xdata[M_XA][300];
	int      children;
};

static struct mnode M[M_MAX];
static int name_counter;

static int
m_new(void)
{
	for (int i = 1; i < M_MAX; i++) {
		if (!M[i].used) {
			memset(&M[i], 0, sizeof(M[i]));
			return i;
		}
	}
	return -1;
}

static int
m_pick(int type)
{
	int tries = 0;

	while (tries++ < 2000) {
		int i = (int)(rnd() % M_MAX);

		if (i == 0 ? type == APFS_DT_DIR : (M[i].used && (type == 0 || M[i].type == type))) {
			return i;
		}
	}
	return type == APFS_DT_DIR ? 0 : -1;
}

static bool
m_under(int node, int dir)
{
	for (int d = dir; d > 0; d = M[d].parent) {
		if (d == node) {
			return true;
		}
	}
	return false;
}

static void
m_path(int i, char *out, size_t room)
{
	if (i == 0) {
		out[0] = 0;
		return;
	}
	m_path(M[i].parent, out, room);
	strncat(out, "/", room - strlen(out) - 1);
	strncat(out, M[i].name, room - strlen(out) - 1);
}

static uint64_t
m_id(int i)
{
	return i == 0 ? APFS_ROOT_DIR_INO_NUM : M[i].id;
}

static void
m_drop(int i)
{
	free(M[i].data);
	M[i].used = false;
	M[i].data = NULL;
}

#define CHECK(call) do { int e_ = (call); if (e_ != 0) { fprintf(stderr, "op %d: %s: %d (%s)\n", op, #call, e_, w.why ? w.why : ""); return 1; } } while (0)

static int
cmd_ops(const char *path, int n, uint32_t seed, int per)
{
	static struct apfs_w w;
	static struct apfs_wvol v;
	int err, op = 0;
	char p1[1024];

	rng = seed ? seed : 1;
	memset(M, 0, sizeof(M));
	M[0].used = true;
	M[0].type = APFS_DT_DIR;
	if (open_w(path, &w) != 0) {
		return 1;
	}
	while (op < n) {
		if ((err = apfs_wvol_open(&w, 0, &v)) != 0) {
			fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		for (int k = 0; k < per && op < n && !apfs_w_queues_full(&w); k++, op++) {
			uint32_t what = rnd() % 100;

			v.now = 1764400000ull * 1000000000ull + (uint64_t)op * 1000;
			if (what < 12) {                                        /* mkdir */
				int d = m_pick(APFS_DT_DIR), i = m_new();

				if (i < 0) {
					continue;
				}
				snprintf(M[i].name, sizeof(M[i].name), "d%04d", name_counter++);
				CHECK(apfs_fs_mkdir(&v, m_id(d), M[i].name, 0755, &M[i].id));
				M[i].used = true;
				M[i].parent = d;
				M[i].type = APFS_DT_DIR;
				M[i].mode = 040755;
				M[d].children++;
			} else if (what < 30) {                                 /* create (and write) */
				int d = m_pick(APFS_DT_DIR), i = m_new();
				uint64_t size = rnd() % 3 == 0 ? 0 : rnd() % 90000;

				if (i < 0) {
					continue;
				}
				snprintf(M[i].name, sizeof(M[i].name), "f%04d", name_counter++);
				CHECK(apfs_fs_create(&v, m_id(d), M[i].name, 0644, &M[i].id));
				M[i].used = true;
				M[i].parent = d;
				M[i].type = APFS_DT_REG;
				M[i].mode = 0100644;
				M[d].children++;
				M[i].data = calloc(1, size + 1);
				M[i].size = size;
				for (uint64_t b = 0; b < size; b++) {
					M[i].data[b] = (uint8_t)(rnd() >> 9);
				}
				if (size != 0) {
					CHECK(apfs_fs_write(&v, M[i].id, 0, M[i].data, size));
				}
			} else if (what < 45) {                                 /* write somewhere */
				int i = m_pick(APFS_DT_REG);
				uint64_t at, len, end;

				if (i < 0) {
					continue;
				}
				at = rnd() % (M[i].size + 20000);
				len = 1 + rnd() % 30000;
				end = at + len;
				if (end > M[i].size) {
					M[i].data = realloc(M[i].data, end + 1);
					memset(M[i].data + M[i].size, 0, end - M[i].size);
					M[i].size = end;
				}
				for (uint64_t b = at; b < end; b++) {
					M[i].data[b] = (uint8_t)(rnd() >> 11);
				}
				CHECK(apfs_fs_write(&v, M[i].id, at, M[i].data + at, len));
			} else if (what < 53) {                                 /* truncate */
				int i = m_pick(APFS_DT_REG);
				uint64_t size;

				if (i < 0) {
					continue;
				}
				size = rnd() % 2 ? rnd() % (M[i].size + 1) : M[i].size + rnd() % 20000;
				M[i].data = realloc(M[i].data, size + 1);
				if (size > M[i].size) {
					memset(M[i].data + M[i].size, 0, size - M[i].size);
				}
				M[i].size = size;
				CHECK(truncate_all(&v, M[i].id, size));
			} else if (what < 63) {                                 /* rename */
				int i = m_pick(0), d = m_pick(APFS_DT_DIR), t;
				char name[48];

				if (i < 0 || (M[i].type == APFS_DT_DIR && m_under(i, d))) {
					continue;
				}
				t = -1;
				if (rnd() % 3 == 0) {
					/* over an existing name in D: a file over a file, an empty directory over an empty one */
					for (int j = 1; j < M_MAX; j++) {
						if (M[j].used && M[j].parent == d && j != i && (M[j].type == APFS_DT_DIR) == (M[i].type == APFS_DT_DIR) &&
						    (M[j].type != APFS_DT_DIR || M[j].children == 0) && !m_under(j, d)) {
							t = j;
							break;
						}
					}
				}
				if (t >= 0) {
					strcpy(name, M[t].name);
				} else {
					snprintf(name, sizeof(name), "r%04d", name_counter++);
				}
				{
					uint64_t orph;

					CHECK(apfs_fs_rename(&v, m_id(M[i].parent), M[i].name, strlen(M[i].name), m_id(d), name, strlen(name), 0,
					    false, &orph));
				}
				if (t >= 0) {
					M[M[t].parent].children--;
					m_drop(t);
				}
				M[M[i].parent].children--;
				M[d].children++;
				M[i].parent = d;
				strcpy(M[i].name, name);
			} else if (what < 73) {                                 /* unlink a file or link, or an empty directory */
				int i = m_pick(0);

				if (i < 0 || (M[i].type == APFS_DT_DIR && M[i].children != 0)) {
					continue;
				}
				CHECK(apfs_fs_unlink(&v, m_id(M[i].parent), M[i].name));
				M[M[i].parent].children--;
				m_drop(i);
			} else if (what < 80) {                                 /* symlink */
				int d = m_pick(APFS_DT_DIR), i = m_new();

				if (i < 0) {
					continue;
				}
				snprintf(M[i].name, sizeof(M[i].name), "l%04d", name_counter++);
				snprintf(M[i].target, sizeof(M[i].target), "../target/%u", rnd() % 100000);
				CHECK(apfs_fs_symlink(&v, m_id(d), M[i].name, M[i].target, &M[i].id));
				M[i].used = true;
				M[i].parent = d;
				M[i].type = APFS_DT_LNK;
				M[i].mode = 0120755;
				M[d].children++;
			} else if (what < 92) {                                 /* setxattr */
				int i = m_pick(0), x;
				char name[24];

				if (i <= 0 || M[i].type == APFS_DT_LNK) {
					continue;
				}
				snprintf(name, sizeof(name), "user.x%u", rnd() % 6);
				for (x = 0; x < M[i].nxa && strcmp(M[i].xname[x], name) != 0; x++) {
				}
				if (x == M[i].nxa) {
					if (M[i].nxa == M_XA) {
						continue;
					}
					M[i].nxa++;
				}
				strcpy(M[i].xname[x], name);
				M[i].xlen[x] = rnd() % 300;
				for (uint32_t b = 0; b < M[i].xlen[x]; b++) {
					M[i].xdata[x][b] = (uint8_t)rnd();
				}
				CHECK(apfs_fs_setxattr(&v, M[i].id, name, M[i].xdata[x], M[i].xlen[x], 0));
			} else if (what < 96) {                                 /* removexattr */
				int i = m_pick(0);

				if (i <= 0 || M[i].nxa == 0) {
					continue;
				}
				CHECK(apfs_fs_removexattr(&v, M[i].id, M[i].xname[M[i].nxa - 1]));
				M[i].nxa--;
			} else {                                                /* chmod */
				int i = m_pick(0);
				struct apfs_fs_attr a;

				if (i <= 0 || M[i].type == APFS_DT_LNK) {
					continue;
				}
				memset(&a, 0, sizeof(a));
				a.mode = (uint16_t)(rnd() % 0777);
				CHECK(apfs_fs_setattr(&v, M[i].id, APFS_SET_MODE, &a));
				M[i].mode = (uint16_t)((M[i].mode & 0170000) | a.mode);
			}
		}
		if ((err = apfs_wvol_flush(&v)) != 0 || (err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "flush/commit: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		apfs_wvol_close(&v);
	}
	apfs_w_close(&w);
	close(fd_dev);
	/* what the model says is there */
	{
		char cp[1100], xp[1100];
		FILE *c, *x;

		snprintf(cp, sizeof(cp), "%s.census", path);
		snprintf(xp, sizeof(xp), "%s.xattrs", path);
		c = fopen(cp, "w");
		x = fopen(xp, "w");
		for (int i = 1; i < M_MAX; i++) {
			uint64_t h = 0xcbf29ce484222325ULL;

			if (!M[i].used) {
				continue;
			}
			p1[0] = 0;
			m_path(i, p1, sizeof(p1));
			if (M[i].type == APFS_DT_REG) {
				for (uint64_t b = 0; b < M[i].size; b++) {
					h ^= M[i].data[b];
					h *= 0x100000001b3ULL;
				}
				fprintf(c, "%s\t8\t%06o\t%llu\t%016llx\n", p1, M[i].mode, (unsigned long long)M[i].size, (unsigned long long)h);
			} else if (M[i].type == APFS_DT_DIR) {
				fprintf(c, "%s\t4\t%06o\n", p1, M[i].mode);
			} else {
				fprintf(c, "%s\t10\t%s\n", p1, M[i].target);
			}
			for (int k = 0; k < M[i].nxa; k++) {
				fprintf(x, "%s\t%s\t%u\n", p1, M[i].xname[k], M[i].xlen[k]);
			}
		}
		fclose(c);
		fclose(x);
	}
	printf("ops: %d done\n", n);
	return 0;
}

/* ---- ops2: inodes and names ---- */

#define I_MAX 300
#define N_MAX 500
#define X_MAX 4

struct minode {
	bool     used;
	uint64_t id;
	int      type;          /* APFS_DT_* */
	uint16_t mode;
	uint8_t *data;
	uint64_t size;
	char     target[96];
	int      nx;
	char     xname[X_MAX][32];
	uint32_t xlen[X_MAX];
	uint8_t *xdata[X_MAX];
	int      nlink;         /* names */
	int      children;      /* a directory's */
	bool     orphan;        /* no name, kept: to be purged */
};

struct mname {
	bool used;
	int  parent;            /* an inode (a directory) */
	int  ino;
	char name[40];
};

static struct minode I2[I_MAX];
static struct mname N2[N_MAX];

static int
i2_new(void)
{
	for (int i = 1; i < I_MAX; i++) {
		if (!I2[i].used) {
			memset(&I2[i], 0, sizeof(I2[i]));
			I2[i].used = true;
			return i;
		}
	}
	return -1;
}

static int
n2_new(void)
{
	for (int i = 0; i < N_MAX; i++) {
		if (!N2[i].used) {
			memset(&N2[i], 0, sizeof(N2[i]));
			N2[i].used = true;
			return i;
		}
	}
	return -1;
}

static int
n2_pick(int type)
{
	for (int t = 0; t < 3000; t++) {
		int n = (int)(rnd() % N_MAX);

		if (N2[n].used && (type == 0 || I2[N2[n].ino].type == type)) {
			return n;
		}
	}
	return -1;
}

static int
dir_pick(void)
{
	int n = rnd() % 4 == 0 ? -1 : n2_pick(APFS_DT_DIR);

	return n < 0 ? 0 : N2[n].ino;
}

static int
name_of_dir(int dino)
{
	for (int n = 0; n < N_MAX; n++) {
		if (N2[n].used && N2[n].ino == dino) {
			return n;
		}
	}
	return -1;
}

/* is directory inode A at or above directory inode B? */
static bool
dir_above(int a, int b)
{
	for (int d = b, guard = 0; guard < 100; guard++) {
		int n;

		if (d == a) {
			return true;
		}
		if (d == 0) {
			return false;
		}
		n = name_of_dir(d);
		if (n < 0) {
			return false;
		}
		d = N2[n].parent;
	}
	return true;
}

static void
dir_path(int dino, char *out, size_t room)
{
	int n;

	if (dino == 0) {
		out[0] = 0;
		return;
	}
	n = name_of_dir(dino);
	dir_path(N2[n].parent, out, room);
	strncat(out, "/", room - strlen(out) - 1);
	strncat(out, N2[n].name, room - strlen(out) - 1);
}

static uint64_t
i2_id(int i)
{
	return i == 0 ? APFS_ROOT_DIR_INO_NUM : I2[i].id;
}

static void
i2_drop(int i)
{
	free(I2[i].data);
	for (int x = 0; x < I2[i].nx; x++) {
		free(I2[i].xdata[x]);
	}
	memset(&I2[i], 0, sizeof(I2[i]));
}

static int
n2_find(int parent, const char *name)
{
	for (int n = 0; n < N_MAX; n++) {
		if (N2[n].used && N2[n].parent == parent && strcmp(N2[n].name, name) == 0) {
			return n;
		}
	}
	return -1;
}

/* a name gone from the model: its inode's count, and the inode with it if that was the last (unless kept) */
static void
n2_remove(int n, bool keep)
{
	int i = N2[n].ino;

	I2[N2[n].parent].children--;
	N2[n].used = false;
	if (I2[i].type == APFS_DT_DIR) {
		i2_drop(i);
		return;
	}
	if (--I2[i].nlink == 0) {
		if (keep) {
			I2[i].orphan = true;
		} else {
			i2_drop(i);
		}
	}
}

#define TR(...) do { if (getenv("APFS_WTEST_TRACE")) { printf("op %d: ", op); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int
cmd_ops2(const char *path, int n, uint32_t seed, int per)
{
	static struct apfs_w w;
	static struct apfs_wvol v;
	int err, op = 0, counter = 0;
	bool scatter;

	rng = seed ? seed : 1;
	memset(I2, 0, sizeof(I2));
	memset(N2, 0, sizeof(N2));
	I2[0].used = true;
	I2[0].type = APFS_DT_DIR;
	if (open_w(path, &w) != 0) {
		return 1;
	}
	apfs_w_set_deferred(&w, getenv("APFS_WTEST_DEFER") != NULL);
	/* (APFS_WTEST_SCATTER: what each operation allocates lies anywhere in the container, not after the last one's) */
	scatter = getenv("APFS_WTEST_SCATTER") != NULL;
	while (op < n) {
		if ((err = apfs_wvol_open(&w, 0, &v)) != 0) {
			fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		for (int k = 0; k < per && op < n && !apfs_w_queues_full(&w); k++, op++) {
			uint32_t what = rnd() % 100;
			char name[40];

			v.now = 1764400000ull * 1000000000ull + (uint64_t)op * 1000;
			snprintf(name, sizeof(name), "n%05d", counter++);
			if (scatter) {
				w.hint = (uint64_t)rnd() * rnd() % w.block_count;
			}
			if (what < 10) {                                        /* mkdir */
				int d = dir_pick(), i = i2_new(), nm = n2_new();

				if (i < 0 || nm < 0) {
					if (i >= 0) {
						I2[i].used = false;
					}
					if (nm >= 0) {
						N2[nm].used = false;
					}
					continue;
				}
				CHECK(apfs_fs_mkdir(&v, i2_id(d), name, 0755, &I2[i].id));
				TR("mkdir %s in %d -> inode %d", name, d, i);
				I2[i].type = APFS_DT_DIR;
				I2[i].mode = 040755;
				N2[nm] = (struct mname){ true, d, i, "" };
				strcpy(N2[nm].name, name);
				I2[d].children++;
			} else if (what < 25) {                                 /* create, write */
				int d = dir_pick(), i = i2_new(), nm = n2_new();
				uint64_t size = rnd() % 3 == 0 ? 0 : rnd() % 70000;

				if (i < 0 || nm < 0) {
					if (i >= 0) {
						I2[i].used = false;
					}
					if (nm >= 0) {
						N2[nm].used = false;
					}
					continue;
				}
				CHECK(apfs_fs_create(&v, i2_id(d), name, 0644, &I2[i].id));
				TR("create %s in %d -> inode %d", name, d, i);
				I2[i].type = APFS_DT_REG;
				I2[i].mode = 0100644;
				I2[i].nlink = 1;
				I2[i].data = calloc(1, size + 1);
				I2[i].size = size;
				for (uint64_t b = 0; b < size; b++) {
					I2[i].data[b] = (uint8_t)(rnd() >> 9);
				}
				if (size != 0) {
					/* in pieces, in no order, some past a hole */
					uint64_t at = size;

					while (at > 0) {
						uint64_t piece = 1 + rnd() % 20000, from;

						piece = MIN(piece, at);
						from = at - piece;
						CHECK(apfs_fs_write(&v, I2[i].id, from, I2[i].data + from, piece));
						at = from;
					}
				}
				N2[nm] = (struct mname){ true, d, i, "" };
				strcpy(N2[nm].name, name);
				I2[d].children++;
			} else if (what < 35) {                                 /* write somewhere, or truncate */
				int nm = n2_pick(APFS_DT_REG), i;
				uint64_t at, len, end;

				if (nm < 0) {
					continue;
				}
				i = N2[nm].ino;
				if (rnd() % 3 == 0) {
					uint64_t size = rnd() % 2 ? rnd() % (I2[i].size + 1) : I2[i].size + rnd() % 60000;

					I2[i].data = realloc(I2[i].data, size + 1);
					if (size > I2[i].size) {
						memset(I2[i].data + I2[i].size, 0, size - I2[i].size);
					}
					I2[i].size = size;
					CHECK(truncate_all(&v, I2[i].id, size));
					continue;
				}
				at = rnd() % (I2[i].size + 30000);
				len = 1 + rnd() % 20000;
				end = at + len;
				if (end > I2[i].size) {
					I2[i].data = realloc(I2[i].data, end + 1);
					memset(I2[i].data + I2[i].size, 0, end - I2[i].size);
					I2[i].size = end;
				}
				for (uint64_t b = at; b < end; b++) {
					I2[i].data[b] = (uint8_t)(rnd() >> 11);
				}
				CHECK(apfs_fs_write(&v, I2[i].id, at, I2[i].data + at, len));
			} else if (what < 43) {                                 /* link */
				int nm = n2_pick(0), d = dir_pick(), nn = n2_new(), i;

				if (nm < 0 || nn < 0 || I2[N2[nm].ino].type == APFS_DT_DIR) {
					if (nn >= 0) {
						N2[nn].used = false;
					}
					continue;
				}
				i = N2[nm].ino;
				TR("link inode %d (%s) as %s in %d", i, N2[nm].name, name, d);
				CHECK(apfs_fs_link(&v, I2[i].id, i2_id(d), name, strlen(name)));
				N2[nn] = (struct mname){ true, d, i, "" };
				strcpy(N2[nn].name, name);
				I2[i].nlink++;
				I2[d].children++;
			} else if (what < 53) {                                 /* rename, over a name, or a swap */
				int nm = n2_pick(0), d = dir_pick(), t = -1, i;
				bool swap = rnd() % 4 == 0;
				uint64_t orph = 0;

				if (nm < 0) {
					continue;
				}
				i = N2[nm].ino;
				if (I2[i].type == APFS_DT_DIR && dir_above(i, d)) {
					continue;
				}
				if (swap || rnd() % 3 == 0) {
					for (int c = 0; c < N_MAX; c++) {
						if (N2[c].used && N2[c].parent == d && c != nm &&
						    (swap || ((I2[N2[c].ino].type == APFS_DT_DIR) == (I2[i].type == APFS_DT_DIR) &&
						    (I2[N2[c].ino].type != APFS_DT_DIR || I2[N2[c].ino].children == 0))) &&
						    !(I2[N2[c].ino].type == APFS_DT_DIR && dir_above(N2[c].ino, N2[nm].parent)) &&
						    !(swap && I2[i].type == APFS_DT_DIR && dir_above(i, d))) {
							t = c;
							break;
						}
					}
					if (swap && t < 0) {
						continue;
					}
				}
				if (swap) {
					TR("swap %s in %d with %s in %d", N2[nm].name, N2[nm].parent, N2[t].name, d);
					CHECK(apfs_fs_rename(&v, i2_id(N2[nm].parent), N2[nm].name, strlen(N2[nm].name), i2_id(d), N2[t].name,
					    strlen(N2[t].name), APFS_RENAME_SWAP, false, &orph));
					{
						int a = N2[nm].ino;

						N2[nm].ino = N2[t].ino;
						N2[t].ino = a;
					}
					continue;
				}
				{
					bool keep = rnd() % 2 == 0;
					const char *to = t >= 0 ? N2[t].name : name;

					TR("rename %s in %d (inode %d) to %s in %d%s", N2[nm].name, N2[nm].parent, i, to, d, t >= 0 ? " over" : "");

					CHECK(apfs_fs_rename(&v, i2_id(N2[nm].parent), N2[nm].name, strlen(N2[nm].name), i2_id(d), to,
					    strlen(to), 0, keep, &orph));
					if (t >= 0) {
						if (N2[t].ino == i) {
							continue;       /* (two names of one file) */
						}
						strcpy(name, N2[t].name);
						n2_remove(t, keep);
					}
					I2[N2[nm].parent].children--;
					I2[d].children++;
					N2[nm].parent = d;
					strcpy(N2[nm].name, name);
				}
			} else if (what < 63) {                                 /* remove a name (sometimes kept: an orphan) */
				int nm = n2_pick(0), i;
				bool keep = rnd() % 3 == 0, orphaned;

				if (nm < 0) {
					continue;
				}
				i = N2[nm].ino;
				if (I2[i].type == APFS_DT_DIR && I2[i].children != 0) {
					continue;
				}
				TR("remove %s in %d (inode %d, %d links)%s", N2[nm].name, N2[nm].parent, i, I2[i].nlink, keep ? " keep" : "");
				CHECK(apfs_fs_remove(&v, i2_id(N2[nm].parent), N2[nm].name, strlen(N2[nm].name), keep, &orphaned));
				if (orphaned != (keep && I2[i].type != APFS_DT_DIR && I2[i].nlink == 1)) {
					fprintf(stderr, "op %d: remove says orphaned %d\n", op, orphaned);
					return 1;
				}
				n2_remove(nm, keep);
			} else if (what < 67) {                                 /* purge an orphan */
				for (int i = 1; i < I_MAX && getenv("APFS_WTEST_NO_PURGE") == NULL; i++) {
					if (I2[i].used && I2[i].orphan) {
						CHECK(purge_all(&v, I2[i].id));
						i2_drop(i);
						break;
					}
				}
			} else if (what < 72) {                                 /* symlink */
				int d = dir_pick(), i = i2_new(), nm = n2_new();

				if (i < 0 || nm < 0) {
					if (i >= 0) {
						I2[i].used = false;
					}
					if (nm >= 0) {
						N2[nm].used = false;
					}
					continue;
				}
				snprintf(I2[i].target, sizeof(I2[i].target), "../t/%u", rnd() % 100000);
				CHECK(apfs_fs_symlink(&v, i2_id(d), name, I2[i].target, &I2[i].id));
				I2[i].type = APFS_DT_LNK;
				I2[i].mode = 0120755;
				I2[i].nlink = 1;
				N2[nm] = (struct mname){ true, d, i, "" };
				strcpy(N2[nm].name, name);
				I2[d].children++;
			} else if (what < 84) {                                 /* setxattr: short, or long (a stream) */
				int nm = n2_pick(0), i, x;
				char xn[32];

				if (nm < 0 || I2[N2[nm].ino].type == APFS_DT_LNK) {
					continue;
				}
				i = N2[nm].ino;
				{
					static const char *const special[] = { "com.apple.ResourceFork", "com.apple.system.Security",
						                               "com.apple.FinderInfo" };
					uint32_t r = rnd() % 9;

					if (r < 3) {
						snprintf(xn, sizeof(xn), "%s", special[r]);
					} else {
						snprintf(xn, sizeof(xn), "user.x%u", r);
					}
				}
				for (x = 0; x < I2[i].nx && strcmp(I2[i].xname[x], xn) != 0; x++) {
				}
				if (x == I2[i].nx) {
					if (x == X_MAX) {
						continue;
					}
					I2[i].nx++;
					I2[i].xdata[x] = NULL;
				}
				strcpy(I2[i].xname[x], xn);
				free(I2[i].xdata[x]);
				I2[i].xlen[x] = strcmp(xn, "com.apple.FinderInfo") == 0 ? 32 : rnd() % 3 == 0 ? 3800 + rnd() % 20000 : rnd() % 300;
				I2[i].xdata[x] = malloc(I2[i].xlen[x] + 1);
				for (uint32_t b = 0; b < I2[i].xlen[x]; b++) {
					I2[i].xdata[x][b] = (uint8_t)rnd();
				}
				CHECK(apfs_fs_setxattr(&v, I2[i].id, xn, I2[i].xdata[x], I2[i].xlen[x], 0));
			} else if (what < 88) {                                 /* removexattr */
				int nm = n2_pick(0), i;

				if (nm < 0 || I2[N2[nm].ino].nx == 0) {
					continue;
				}
				i = N2[nm].ino;
				CHECK(apfs_fs_removexattr(&v, I2[i].id, I2[i].xname[I2[i].nx - 1]));
				free(I2[i].xdata[--I2[i].nx]);
			} else if (what < 94) {                                 /* clone a file: a copy of its data and attributes */
				int nm = n2_pick(APFS_DT_REG), d = dir_pick(), i = i2_new(), nn = n2_new(), s;
				struct apfs_fs_attr a = { .mode = 0100600 };

				if (nm < 0 || i < 0 || nn < 0) {
					if (i >= 0) {
						I2[i].used = false;
					}
					if (nn >= 0) {
						N2[nn].used = false;
					}
					continue;
				}
				s = N2[nm].ino;
				CHECK(apfs_fs_make(&v, i2_id(d), name, strlen(name), 0, &a, NULL, 0, &I2[i].id));
				CHECK(apfs_fs_copy_data(&v, I2[s].id, I2[i].id));
				CHECK(apfs_fs_copy_xattrs(&v, I2[s].id, I2[i].id, false));
				I2[i].type = APFS_DT_REG;
				I2[i].mode = 0100600;
				I2[i].nlink = 1;
				I2[i].size = I2[s].size;
				I2[i].data = malloc(I2[s].size + 1);
				memcpy(I2[i].data, I2[s].data, I2[s].size);
				/* (a clone's ACL is VFS's to give: the copy leaves it behind) */
				I2[i].nx = 0;
				for (int x = 0; x < I2[s].nx; x++) {
					int y;

					if (strcmp(I2[s].xname[x], "com.apple.system.Security") == 0) {
						continue;
					}
					y = I2[i].nx++;
					strcpy(I2[i].xname[y], I2[s].xname[x]);
					I2[i].xlen[y] = I2[s].xlen[x];
					I2[i].xdata[y] = malloc(I2[s].xlen[x] + 1);
					memcpy(I2[i].xdata[y], I2[s].xdata[x], I2[s].xlen[x]);
				}
				N2[nn] = (struct mname){ true, d, i, "" };
				strcpy(N2[nn].name, name);
				I2[d].children++;
			} else {                                                /* chmod */
				int nm = n2_pick(0), i;
				struct apfs_fs_attr a;

				if (nm < 0 || I2[N2[nm].ino].type == APFS_DT_LNK) {
					continue;
				}
				i = N2[nm].ino;
				memset(&a, 0, sizeof(a));
				a.mode = (uint16_t)(rnd() % 0777);
				CHECK(apfs_fs_setattr(&v, I2[i].id, APFS_SET_MODE, &a));
				I2[i].mode = (uint16_t)((I2[i].mode & 0170000) | a.mode);
			}
		}
		/* the last transaction: everything read back through the writer itself, against the model */
		if (op >= n) {
			int bad = 0;

			for (int i = 1; i < I_MAX; i++) {
				struct apfs_fs_inode st;

				if (!I2[i].used) {
					continue;
				}
				if ((err = apfs_fs_stat(&v, I2[i].id, &st)) != 0) {
					fprintf(stderr, "stat of inode %d: %d\n", i, err);
					return 1;
				}
				if (I2[i].type != APFS_DT_DIR && st.nlink != I2[i].nlink && !I2[i].orphan) {
					fprintf(stderr, "inode %llu: %d links, the model %d\n", (unsigned long long)I2[i].id, st.nlink, I2[i].nlink);
					bad++;
				}
				if (I2[i].type == APFS_DT_REG) {
					uint8_t *got = malloc(I2[i].size + 1);
					uint64_t g;

					if (st.size != I2[i].size || apfs_fs_read(&v, I2[i].id, 0, got, I2[i].size, &g) != 0 || g != I2[i].size ||
					    memcmp(got, I2[i].data, I2[i].size) != 0) {
						fprintf(stderr, "inode %llu: contents differ (size %llu, the model %llu)\n", (unsigned long long)I2[i].id,
						    (unsigned long long)st.size, (unsigned long long)I2[i].size);
						bad++;
					}
					free(got);
				}
				for (int x = 0; x < I2[i].nx; x++) {
					uint8_t *got = malloc(I2[i].xlen[x] + 1);
					uint32_t l = 0;

					if (apfs_fs_getxattr(&v, I2[i].id, I2[i].xname[x], got, I2[i].xlen[x], &l) != 0 || l != I2[i].xlen[x] ||
					    memcmp(got, I2[i].xdata[x], l) != 0) {
						fprintf(stderr, "inode %llu: xattr %s differs\n", (unsigned long long)I2[i].id, I2[i].xname[x]);
						bad++;
					}
					free(got);
				}
				if (I2[i].type == APFS_DT_LNK) {
					char t[128];
					uint32_t l;

					if (apfs_fs_readlink(&v, I2[i].id, t, sizeof(t), &l) != 0 || l != strlen(I2[i].target) ||
					    memcmp(t, I2[i].target, l) != 0) {
						fprintf(stderr, "inode %llu: link differs\n", (unsigned long long)I2[i].id);
						bad++;
					}
				}
			}
			printf("ops2: read back through the writer: %d differences\n", bad);
			if (bad) {
				return 1;
			}
		}
		if ((err = apfs_wvol_flush(&v)) != 0 || (err = apfs_w_commit(&w)) != 0) {
			fprintf(stderr, "flush/commit: %d (%s)\n", err, w.why ? w.why : "");
			return 1;
		}
		apfs_wvol_close(&v);
		if (w.defer) {
			/*
			 * deferred: the writes made now -- or, with APFS_WTEST_CRASH=N, at the Nth commit not at all, as if the
			 * phone stopped before they went out: what is on the image must still be a whole volume (apfsck), the
			 * one the commit before left. (The data written straight to the device meanwhile is in it too.)
			 */
			struct apfs_wiolist *l = apfs_w_take_io(&w);
			static int commits;

			if (getenv("APFS_WTEST_CRASH") && ++commits == atoi(getenv("APFS_WTEST_CRASH"))) {
				apfs_w_io_done(&w, l, EIO);
				apfs_w_close(&w);
				close(fd_dev);
				printf("ops2: stopped before commit %d went out, after %d operations\n", commits, op);
				return 0;
			}
			err = apfs_w_io_write(&w.dev, w.bs, l);
			apfs_w_io_done(&w, l, err);
			if (err != 0) {
				fprintf(stderr, "io write: %d\n", err);
				return 1;
			}
		}
		apfs_w_trim(&w, getenv("APFS_WTEST_KEEP") ? (uint64_t)atoi(getenv("APFS_WTEST_KEEP")) : 1u << 30);
	}
	apfs_w_close(&w);
	close(fd_dev);
	{
		char cp[1100], xp[1100], dp[1024];
		FILE *c, *x;

		snprintf(cp, sizeof(cp), "%s.census", path);
		snprintf(xp, sizeof(xp), "%s.xattrs", path);
		c = fopen(cp, "w");
		x = fopen(xp, "w");
		for (int nm = 0; nm < N_MAX; nm++) {
			struct minode *m;
			char p1[1200];

			if (!N2[nm].used) {
				continue;
			}
			m = &I2[N2[nm].ino];
			dir_path(N2[nm].parent, dp, sizeof(dp));
			snprintf(p1, sizeof(p1), "%s/%s", dp, N2[nm].name);
			if (m->type == APFS_DT_REG) {
				uint64_t h = 0xcbf29ce484222325ULL;

				for (uint64_t b = 0; b < m->size; b++) {
					h ^= m->data[b];
					h *= 0x100000001b3ULL;
				}
				fprintf(c, "%s\t8\t%06o\t%llu\t%016llx\n", p1, m->mode, (unsigned long long)m->size, (unsigned long long)h);
			} else if (m->type == APFS_DT_DIR) {
				fprintf(c, "%s\t4\t%06o\n", p1, m->mode);
			} else {
				fprintf(c, "%s\t10\t%s\n", p1, m->target);
			}
			for (int k = 0; k < m->nx; k++) {
				fprintf(x, "%s\t%s\t%u\n", p1, m->xname[k], m->xlen[k]);
			}
		}
		fclose(c);
		fclose(x);
	}
	{
		int orphans = 0, links = 0;

		for (int i = 1; i < I_MAX; i++) {
			orphans += I2[i].used && I2[i].orphan;
			links += I2[i].used && I2[i].nlink > 1;
		}
		printf("ops2: %d done; %d orphans left, %d files with several names\n", n, orphans, links);
	}
	return 0;
}

/* ---- the kernel's transactions (apfs_rw.c): deferred, committed when the queues are full ---- */

static struct apfs_w kw;
static struct apfs_wvol kv;
static int kcommits;

static int
k_commit(void)
{
	struct apfs_wiolist *l;
	int err;

	if ((err = apfs_wvol_flush(&kv)) != 0 || (err = apfs_w_commit(&kw)) != 0) {
		fprintf(stderr, "commit %d: %d (%s)\n", kcommits, err, kw.why ? kw.why : "");
		return err;
	}
	kcommits++;
	apfs_wvol_close(&kv);
	if ((err = apfs_wvol_open(&kw, 0, &kv)) != 0) {
		return err;
	}
	l = apfs_w_take_io(&kw);
	err = apfs_w_io_write(&kw.dev, kw.bs, l);
	apfs_w_io_done(&kw, l, err);
	apfs_w_trim(&kw, 16384);
	kv.now = 1764400000ull * 1000000000ull + (uint64_t)kcommits;
	return err;
}

/* (rw_room: a commit of what is there, and more of them while what was freed before is still in the queues) */
static int
k_room(void)
{
	int err = 0;

	for (int k = 0; k < 3 && err == 0 && apfs_w_queues_full(&kw); k++) {
		err = k_commit();
	}
	return err;
}

static int
k_purge(uint64_t id)
{
	int err;

	while ((err = k_room()) == 0 && (err = apfs_fs_purge(&kv, id)) == EAGAIN) {
	}
	return err;
}

static int
k_open(const char *path)
{
	int err;

	kcommits = 0;
	if (open_w(path, &kw) != 0) {
		return 1;
	}
	apfs_w_set_deferred(&kw, true);
	if ((err = apfs_wvol_open(&kw, 0, &kv)) != 0) {
		fprintf(stderr, "apfs_wvol_open: %d (%s)\n", err, kw.why ? kw.why : "");
		return 1;
	}
	kv.now = 1764400000ull * 1000000000ull;
	return 0;
}

#define K(e) do { \
	if ((err = (e)) != 0) { \
		fprintf(stderr, "frees: line %d: %d (%s)\n", __LINE__, err, kw.why ? kw.why : ""); \
		return 1; \
	} \
} while (0)

static int
cmd_frees(const char *path, uint32_t files, uint32_t runs, const char *how)
{
	const bool cut = strcmp(how, "truncate") == 0, stop = strcmp(how, "stop") == 0, burst = strcmp(how, "allocate") == 0;
	uint64_t *id = calloc(files, sizeof(*id)), *at = calloc((size_t)files * runs, sizeof(*at)), space, back;
	uint32_t bpc, left = runs, made;
	bool orphaned;
	int err;

	if (id == NULL || at == NULL || k_open(path) != 0) {
		return 1;
	}
	bpc = ((struct apfs_spaceman_phys *)(void *)kw.sm)->sm_blocks_per_chunk;
	K(k_commit());
	K(k_commit());
	space = apfs_w_space(&kw);
	/* each run in the chunk after the last one's, and never right after another: runs that cannot be put together */
	for (uint32_t f = 0, g = 0; f < files; f++) {
		char name[40];

		snprintf(name, sizeof(name), "frees-%05u", f);
		K(apfs_fs_create(&kv, APFS_ROOT_DIR_INO_NUM, name, 0644, &id[f]));
		K(apfs_fs_grow(&kv, id[f], (uint64_t)runs * BS));
		for (uint32_t r = 0; r < runs; r++, g++) {
			uint64_t chunk = g % kw.chunk_count, got;

			kw.hint = chunk * bpc + (kw.chunk_count > 8 ? 4096 : 512) + 2 * (g / kw.chunk_count);
			K(apfs_fs_map(&kv, id[f], r, 1, true, &at[(size_t)f * runs + r], &got));
			/* (few in a transaction: it is what goes that is tried -- unless HOW says, once every chunk has a bitmap) */
			if ((!burst || f == 0) && g % 32 == 31) {
				K(k_commit());
			}
		}
	}
	K(k_commit());
	K(k_commit());
	made = kcommits;
	if (cut) {
		left = runs / 3;
		for (uint32_t f = 0; f < files; f++) {
			struct apfs_fs_inode st;

			K(k_room());
			for (err = apfs_fs_truncate(&kv, id[f], (uint64_t)left * BS); err == EAGAIN; err = apfs_fs_cut(&kv, id[f])) {
				K(k_room());
			}
			K(err);
			K(apfs_fs_stat(&kv, id[f], &st));
			if (st.size != (uint64_t)left * BS || st.alloced != st.size) {
				fprintf(stderr, "frees: a file cut to %u blocks says %llu bytes, %llu allocated\n", left,
				    (unsigned long long)st.size, (unsigned long long)st.alloced);
				return 1;
			}
		}
	}
	for (uint32_t f = 0; f < files; f++) {
		for (uint32_t r = 0; r < left; r++) {
			uint64_t p, got;

			K(apfs_fs_map(&kv, id[f], r, 1, false, &p, &got));
			if (p != at[(size_t)f * runs + r]) {
				fprintf(stderr, "frees: file %u block %u is not where it was put\n", f, r);
				return 1;
			}
		}
	}
	for (uint32_t f = 0; f < files; f++) {
		char name[40];

		snprintf(name, sizeof(name), "frees-%05u", f);
		K(k_room());
		K(apfs_fs_remove(&kv, APFS_ROOT_DIR_INO_NUM, name, strlen(name), true, &orphaned));
		if (stop) {
			if ((err = apfs_fs_purge(&kv, id[f])) == EAGAIN) {
				K(k_commit());
				printf("frees: stopped in the middle of a purge\n");
				apfs_wvol_close(&kv);
				apfs_w_close(&kw);
				close(fd_dev);
				return 0;
			}
			K(err);
		} else {
			K(k_purge(id[f]));
		}
	}
	if (stop) {
		fprintf(stderr, "frees: no purge wanted a commit\n");
		return 1;
	}
	/* what a phone does next: a small change a second, and what was freed comes back */
	for (int k = 0; k < 12; k++) {
		K(k_commit());
	}
	back = apfs_w_space(&kw);
	printf("frees: %u files of %u runs, %u commits to make them, %d to remove them; free blocks %llu, then %llu\n", files, runs,
	    made, kcommits - (int)made, (unsigned long long)space, (unsigned long long)back);
	/* (the trees keep some nodes more than they had) */
	if (back + 64 < space) {
		fprintf(stderr, "frees: %llu blocks did not come back\n", (unsigned long long)(space - back));
		return 1;
	}
	apfs_wvol_close(&kv);
	apfs_w_close(&kw);
	close(fd_dev);
	free(id);
	free(at);
	return 0;
}

static double
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

/* The longest free run of the container, bit by bit: nothing of the writer's own search in it */
static uint64_t
longest_free(void)
{
	uint32_t per = ((struct apfs_spaceman_phys *)(void *)kw.sm)->sm_chunks_per_cib;
	uint64_t best = 0;

	for (uint64_t c = 0; c < kw.chunk_count; c++) {
		const struct apfs_chunk_info *ci =
		    &((struct apfs_chunk_info_block *)(void *)kw.cib[c / per].data)->cib_chunk_info[c % per];
		uint8_t read[BS], *bm = kw.chunk_bm[c] != NULL ? kw.chunk_bm[c]->data : read;
		uint64_t run = 0;

		if (bm == read) {
			memset(read, 0, BS);
			if (ci->ci_bitmap_addr != 0 && dev_read(NULL, (uint64_t)ci->ci_bitmap_addr * BS, read, BS) != 0) {
				return ~0ULL;
			}
		}
		for (uint64_t i = 0; i < ci->ci_block_count; i++) {
			run = (bm[i / 8] >> (i % 8)) & 1 ? 0 : run + 1;
			best = run > best ? run : best;
		}
	}
	return best;
}

#define FULL_PARTS      64              /* files the volume is filled with, and as many that make the gaps */
#define FULL_FILE       256             /* blocks of a file */
#define FULL_XATTR      (800u * 1000)   /* bytes of an attribute */
#define FULL_MS         50.0            /* the most any one operation may take (the search alone was seconds) */

/* What a program does that writes a file: its blocks asked for as the cluster layer does, 128 KB and what is left of them */
static int
full_file(uint32_t n, uint64_t *id, uint64_t *pieces, double *most, uint32_t *passed_over)
{
	char name[40];
	int err;

	snprintf(name, sizeof(name), "full-%05u", n);
	K(k_room());
	K(apfs_fs_create(&kv, APFS_ROOT_DIR_INO_NUM, name, 0644, id));
	K(apfs_fs_grow(&kv, *id, FULL_FILE * BS));
	for (uint64_t b = 0, got; b < FULL_FILE; b += got, (*pieces)++) {
		uint64_t want = MIN(32 - b % 32, FULL_FILE - b), p, left;
		double t0, t;

		K(k_room());
		t0 = now_ms();
		K(apfs_fs_map(&kv, *id, b, want, true, &p, &got));
		t = now_ms() - t0;
		*most = t > *most ? t : *most;
		/* (less than asked for: then nothing longer is left. Not at every one, it takes long) */
		if (got < want && *pieces % 16 == 0 && (left = longest_free()) > got && (*passed_over)++ == 0) {
			fprintf(stderr, "full: %llu blocks wanted, %llu given, with a run of %llu free\n", (unsigned long long)want,
			    (unsigned long long)got, (unsigned long long)left);
		}
	}
	return 0;
}

static void
full_bytes(uint8_t *data, uint32_t n)
{
	for (uint32_t i = 0; i < FULL_XATTR; i++) {
		data[i] = (uint8_t)(i * 7 + i / 251 + n * 31);
	}
}

static int
cmd_full(const char *path, uint32_t files, uint32_t xattrs)
{
	static const uint8_t lens[16] = { 1, 1, 1, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 5, 6, 7 };     /* (as the phone's were) */
	uint8_t *data = malloc(FULL_XATTR), *back = malloc(FULL_XATTR);
	uint64_t used[FULL_PARTS], gaps[FULL_PARTS], *id = calloc(files, sizeof(*id)), holder, pieces = 0, blocks, space;
	double most = 0, most_x = 0, t0, file_ms = 0, xattr_ms = 0;
	uint32_t passed_over = 0;
	char name[40];
	bool orphaned;
	int err;

	if (data == NULL || back == NULL || id == NULL || k_open(path) != 0) {
		return 1;
	}
	/* the volume filled: files of what stays, and as many between their runs, which go */
	rng = 1;
	K(apfs_fs_create(&kv, APFS_ROOT_DIR_INO_NUM, "attributes", 0644, &holder));
	space = apfs_w_space(&kw);
	for (uint32_t f = 0; f < FULL_PARTS; f++) {
		uint64_t at_used = 0, at_gaps = 0, p, got;

		snprintf(name, sizeof(name), "used-%03u", f);
		K(apfs_fs_create(&kv, APFS_ROOT_DIR_INO_NUM, name, 0644, &used[f]));
		snprintf(name, sizeof(name), "gaps-%03u", f);
		K(apfs_fs_create(&kv, APFS_ROOT_DIR_INO_NUM, name, 0644, &gaps[f]));
		while (apfs_w_space(&kw) > space - (space - 40000) / FULL_PARTS * (f + 1)) {
			K(apfs_fs_map(&kv, used[f], at_used, 80 + rnd() % 90, true, &p, &got));
			at_used += got;
			K(apfs_fs_map(&kv, gaps[f], at_gaps, lens[rnd() % 16], true, &p, &got));
			at_gaps += got;
		}
		/* (what is left at the end) */
		while (f == FULL_PARTS - 1 && apfs_w_space(&kw) > 4000) {
			K(apfs_fs_map(&kv, used[f], at_used, 32768, true, &p, &got));
			at_used += got;
		}
		K(k_commit());
	}
	for (uint32_t f = 0; f < FULL_PARTS; f++) {
		snprintf(name, sizeof(name), "gaps-%03u", f);
		K(k_room());
		K(apfs_fs_remove(&kv, APFS_ROOT_DIR_INO_NUM, name, strlen(name), true, &orphaned));
		K(k_purge(gaps[f]));
	}
	for (int k = 0; k < 12; k++) {
		K(k_commit());
	}
	blocks = apfs_w_space(&kw);
	printf("full: %llu of %llu blocks free, the longest run %llu\n", (unsigned long long)blocks,
	    (unsigned long long)kw.block_count, (unsigned long long)longest_free());
	/* files and attributes made; every other one removed, and made again in what came back */
	for (int round = 0; round < 2; round++) {
		for (uint32_t f = round; f < files; f += 1 + round) {
			t0 = now_ms();
			if (full_file(f, &id[f], &pieces, &most, &passed_over) != 0) {
				return 1;
			}
			file_ms += now_ms() - t0;
		}
		for (uint32_t x = round; x < xattrs; x += 1 + round) {
			double t;

			snprintf(name, sizeof(name), "test.full-%u", x);
			full_bytes(data, x + (uint32_t)round);
			K(k_room());
			t0 = now_ms();
			K(apfs_fs_setxattr(&kv, holder, name, data, FULL_XATTR, 0));
			t = now_ms() - t0;
			xattr_ms += t;
			most_x = t > most_x ? t : most_x;
		}
		K(k_commit());
		if (round == 0) {
			for (uint32_t f = 1; f < files; f += 2) {
				snprintf(name, sizeof(name), "full-%05u", f);
				K(k_room());
				K(apfs_fs_remove(&kv, APFS_ROOT_DIR_INO_NUM, name, strlen(name), true, &orphaned));
				K(k_purge(id[f]));
			}
			K(k_commit());
			K(k_commit());
		}
	}
	for (uint32_t x = 0; x < xattrs; x++) {
		uint32_t len = 0;

		snprintf(name, sizeof(name), "test.full-%u", x);
		full_bytes(data, x + x % 2);
		K(apfs_fs_getxattr(&kv, holder, name, back, FULL_XATTR, &len));
		if (len != FULL_XATTR || memcmp(data, back, len) != 0) {
			fprintf(stderr, "full: attribute %u does not read back\n", x);
			return 1;
		}
	}
	printf("full: %u files of 1 MB in %llu runs, %.1f ms each, the longest search %.1f ms; %u attributes of 800 KB, %.1f ms each, "
	    "the longest %.1f ms; %d commits\n", files + files / 2, (unsigned long long)pieces, file_ms / (files + files / 2), most,
	    xattrs + xattrs / 2, xattr_ms / (xattrs + xattrs / 2), most_x, kcommits);
	apfs_wvol_close(&kv);
	apfs_w_close(&kw);
	close(fd_dev);
	if (passed_over != 0 || most > FULL_MS || most_x > 4 * FULL_MS) {
		fprintf(stderr, "full: longer runs passed over %u times; the longest search %.1f ms (%.0f at most), the longest attribute "
		    "%.1f ms (%.0f): the rest of the system waits meanwhile\n", passed_over, most, FULL_MS, most_x, 4 * FULL_MS);
		return 1;
	}
	return 0;
}

#define BIG_MS          40.0            /* the most the volume may be held by one step, or by a commit's first half */

/* What others do between two steps: a file made, one removed, now and then a commit; the commit's time under the lock */
static int
big_beside(uint32_t step, double *most)
{
	struct apfs_wiolist *l;
	char name[40];
	bool orphaned;
	uint64_t id;
	double t0;
	int err;

	snprintf(name, sizeof(name), "beside-%05u", step);
	K(apfs_fs_create(&kv, APFS_ROOT_DIR_INO_NUM, name, 0644, &id));
	K(apfs_fs_setxattr(&kv, id, "test.beside", name, 12, 0));
	if (step >= 3) {
		snprintf(name, sizeof(name), "beside-%05u", step - 3);
		K(apfs_fs_remove(&kv, APFS_ROOT_DIR_INO_NUM, name, strlen(name), false, &orphaned));
	}
	if (step % 7 == 6) {
		t0 = now_ms();
		K(apfs_wvol_flush(&kv));
		K(apfs_w_commit(&kw));
		t0 = now_ms() - t0;
		*most = t0 > *most ? t0 : *most;
		kcommits++;
		apfs_wvol_close(&kv);
		K(apfs_wvol_open(&kw, 0, &kv));
		l = apfs_w_take_io(&kw);
		err = apfs_w_io_write(&kw.dev, kw.bs, l);
		apfs_w_io_done(&kw, l, err);
		K(err);
	}
	return 0;
}

#define BIG_LEFT(runs)  ((uint64_t)((runs) / 3) * BS - 1000)    /* what the file is cut to: into a block */

/* The last block the cut leaves: its bytes up to the end AA, as they were written, and those past it PAST */
static int
big_last(uint64_t p, uint8_t past)
{
	uint8_t blk[BS];
	int err;

	K(kw.dev.read(kw.dev.ctx, p * BS, blk, BS));
	for (uint32_t i = 0; i < BS; i++) {
		if (blk[i] != (i < BS - 1000 ? 0xaa : past)) {
			fprintf(stderr, "big: byte %u of the last block is %02x\n", i, blk[i]);
			return 1;
		}
	}
	return 0;
}

static int
cmd_big_after(const char *path, uint32_t runs)
{
	const uint64_t left = BIG_LEFT(runs);
	struct apfs_fs_inode st;
	uint64_t id, p, got, past;
	uint32_t steps = 0;
	uint8_t dtype;
	int err;

	if (k_open(path) != 0) {
		return 1;
	}
	K(apfs_fs_lookup(&kv, APFS_ROOT_DIR_INO_NUM, "cut", 3, &id, &dtype));
	K(apfs_fs_stat(&kv, id, &st));
	past = st.alloced - left;
	if (st.size != left || past <= BS) {
		fprintf(stderr, "big: after the power went a file cut to %llu bytes says %llu, %llu allocated\n", (unsigned long long)left,
		    (unsigned long long)st.size, (unsigned long long)st.alloced);
		return 1;
	}
	do {
		K(k_room());
		steps++;
	} while ((err = apfs_fs_cut(&kv, id)) == EAGAIN);
	K(err);
	K(apfs_fs_grow(&kv, id, (uint64_t)runs * BS));
	for (uint32_t r = 0; r < runs; r++) {
		K(apfs_fs_map(&kv, id, r, 1, false, &p, &got));
		if ((p != 0) != (r < runs / 3)) {
			fprintf(stderr, "big: block %u of the file grown again is %s\n", r, p != 0 ? "one of those it had" : "not there");
			return 1;
		}
		if (r == runs / 3 - 1 && big_last(p, 0) != 0) {
			return 1;
		}
	}
	K(k_commit());
	printf("big: after the power went: %llu blocks past the end, gone in %u steps\n", (unsigned long long)(past / BS), steps);
	apfs_wvol_close(&kv);
	apfs_w_close(&kw);
	close(fd_dev);
	return 0;
}

static int
cmd_big(const char *path, uint32_t runs, bool stop)
{
	static const char *const names[2] = { "removed", "cut" };
	uint64_t *at = calloc((size_t)2 * runs, sizeof(*at)), id[2], space, back;
	uint32_t bpc, steps[2] = { 0, 0 }, n = 0, left = runs / 3;
	double most[2] = { 0, 0 }, most_c = 0, all[2] = { 0, 0 }, t;
	struct apfs_fs_inode st;
	bool orphaned, more;
	int err;

	if (at == NULL || k_open(path) != 0) {
		return 1;
	}
	bpc = ((struct apfs_spaceman_phys *)(void *)kw.sm)->sm_blocks_per_chunk;
	K(k_commit());
	K(k_commit());
	space = apfs_w_space(&kw);
	for (uint32_t f = 0, g = 0; f < 2; f++) {
		K(apfs_fs_create(&kv, APFS_ROOT_DIR_INO_NUM, names[f], 0644, &id[f]));
		K(apfs_fs_grow(&kv, id[f], (uint64_t)runs * BS));
		for (uint32_t r = 0; r < runs; r++, g++) {
			uint64_t got;

			/* (here and there in 200 chunks: what one commit can change) */
			kw.hint = (uint64_t)(g * 77 % 200) * bpc + 4096 + 2 * (g / 200);
			K(apfs_fs_map(&kv, id[f], r, 1, true, &at[(size_t)f * runs + r], &got));
			if (g % 8192 == 8191) {
				K(k_commit());
			}
		}
	}
	K(k_commit());
	K(k_commit());
	{
		uint8_t blk[BS];

		memset(blk, 0xaa, BS);
		K(kw.dev.write(kw.dev.ctx, at[(size_t)runs + left - 1] * BS, blk, BS));
	}
	K(apfs_fs_remove(&kv, APFS_ROOT_DIR_INO_NUM, names[0], strlen(names[0]), true, &orphaned));
	for (int f = 0; f < 2; f++) {
		do {
			K(k_room());
			t = now_ms();
			err = f == 0 ? apfs_fs_purge(&kv, id[0]) : steps[1] == 0 ? apfs_fs_truncate(&kv, id[1], BIG_LEFT(runs)) :
			    apfs_fs_cut(&kv, id[1]);
			t = now_ms() - t;
			most[f] = t > most[f] ? t : most[f];
			all[f] += t;
			steps[f]++;
			more = err == EAGAIN;
			K(more ? 0 : err);
			if (more && big_beside(n++, &most_c) != 0) {
				return 1;
			}
			if (more && f == 1) {
				/* (a commit may have been just now: the length it was cut to, whatever is past it) */
				K(apfs_fs_stat(&kv, id[1], &st));
				if (st.size != BIG_LEFT(runs)) {
					fprintf(stderr, "big: a file being cut to %llu bytes says %llu\n", (unsigned long long)BIG_LEFT(runs),
					    (unsigned long long)st.size);
					return 1;
				}
				if (stop && steps[1] == 20) {
					K(k_commit());
					printf("big: stopped in the middle of a cut\n");
					apfs_wvol_close(&kv);
					apfs_w_close(&kw);
					close(fd_dev);
					return 0;
				}
			}
		} while (more);
		t = now_ms();
		K(k_commit());
		t = now_ms() - t;       /* (its writes too, here) */
		most_c = t > most_c ? t : most_c;
	}
	if (big_last(at[(size_t)runs + left - 1], 0) != 0) {
		return 1;
	}
	K(apfs_fs_stat(&kv, id[1], &st));
	if (st.size != BIG_LEFT(runs) || st.alloced != (uint64_t)left * BS) {
		fprintf(stderr, "big: a file cut to %u blocks says %llu bytes, %llu allocated\n", left, (unsigned long long)st.size,
		    (unsigned long long)st.alloced);
		return 1;
	}
	for (uint32_t r = 0; r < left; r++) {
		uint64_t p, got;

		K(apfs_fs_map(&kv, id[1], r, 1, false, &p, &got));
		if (p != at[(size_t)runs + r]) {
			fprintf(stderr, "big: block %u of the file that was cut is not where it was put\n", r);
			return 1;
		}
	}
	for (int k = 0; k < 12; k++) {
		K(k_commit());
	}
	back = apfs_w_space(&kw);
	printf("big: files of %u runs: removed in %u steps, %.0f ms, the longest %.1f; cut in %u, %.0f ms, the longest %.1f; the longest "
	    "commit %.1f ms; free blocks %llu, then %llu\n", runs, steps[0], all[0], most[0], steps[1], all[1], most[1], most_c,
	    (unsigned long long)space, (unsigned long long)back);
	/* (the trees keep some nodes more than they had) */
	if (back + left + 64 + runs / 32 < space) {
		fprintf(stderr, "big: %llu blocks did not come back\n", (unsigned long long)(space - left - back));
		return 1;
	}
	apfs_wvol_close(&kv);
	apfs_w_close(&kw);
	close(fd_dev);
	free(at);
	if (most[0] > BIG_MS || most[1] > BIG_MS || most_c > 4 * BIG_MS) {
		fprintf(stderr, "big: the volume held for %.1f ms to remove, %.1f to cut (%.0f at most), %.1f to commit (%.0f): the rest of the "
		    "system waits meanwhile\n", most[0], most[1], BIG_MS, most_c, 4 * BIG_MS);
		return 1;
	}
	return 0;
}

static int
purge_cb(void *ctx, uint64_t id)
{
	int *count = ctx;

	(*count)++;
	return k_purge(id);
}

/* What a mount after a crash does: the orphans purged */
static int
cmd_purge(const char *path)
{
	int err, count = 0;

	if (k_open(path) != 0) {
		return 1;
	}
	if ((err = apfs_fs_orphans(&kv, purge_cb, &count)) != 0 || (err = k_commit()) != 0) {
		fprintf(stderr, "purge: %d (%s)\n", err, kw.why ? kw.why : "");
		return 1;
	}
	apfs_wvol_close(&kv);
	apfs_w_close(&kw);
	close(fd_dev);
	printf("purge: %d orphans, %d commits\n", count, kcommits);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc >= 3 && strcmp(argv[1], "purge") == 0) {
		return cmd_purge(argv[2]);
	}
	if (argc >= 5 && strcmp(argv[1], "frees") == 0) {
		return cmd_frees(argv[2], (uint32_t)atoi(argv[3]), (uint32_t)atoi(argv[4]), argc > 5 ? argv[5] : "");
	}
	if (argc >= 4 && strcmp(argv[1], "big") == 0) {
		if (argc > 4 && strcmp(argv[4], "after") == 0) {
			return cmd_big_after(argv[2], (uint32_t)atoi(argv[3]));
		}
		return cmd_big(argv[2], (uint32_t)atoi(argv[3]), argc > 4 && strcmp(argv[4], "stop") == 0);
	}
	if (argc >= 5 && strcmp(argv[1], "full") == 0) {
		return cmd_full(argv[2], (uint32_t)atoi(argv[3]), (uint32_t)atoi(argv[4]));
	}
	if (argc >= 5 && strcmp(argv[1], "ops2") == 0) {
		return cmd_ops2(argv[2], atoi(argv[3]), (uint32_t)atoi(argv[4]), argc > 5 ? atoi(argv[5]) : 10);
	}
	if (argc >= 5 && strcmp(argv[1], "ops") == 0) {
		return cmd_ops(argv[2], atoi(argv[3]), (uint32_t)atoi(argv[4]), argc > 5 ? atoi(argv[5]) : 10);
	}
	if (argc >= 4 && strcmp(argv[1], "files") == 0) {
		return cmd_files(argv[2], atoi(argv[3]), argc > 4 ? (uint32_t)atoi(argv[4]) : 1);
	}
	if (argc >= 4 && strcmp(argv[1], "mkdirs") == 0) {
		return cmd_mkdirs(argv[2], atoi(argv[3]), argc > 4 ? atoi(argv[4]) : 1000000);
	}
	if (argc >= 3 && strcmp(argv[1], "commit") == 0) {
		return cmd_commit(argv[2], argc > 3 ? atoi(argv[3]) : 1);
	}
	if (argc == 3 && strcmp(argv[1], "repack") == 0) {
		return cmd_repack(argv[2]);
	}
	fprintf(stderr, "usage: apfs-wtest commit IMAGE [N] | repack IMAGE\n");
	return 2;
}
