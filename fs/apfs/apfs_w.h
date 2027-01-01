/*
 * Writing APFS: a container's transaction.
 *
 * One writer, one transaction at a time, built in memory and made live by one block. apfs_w_open reads the live
 * checkpoint: the container superblock (the copy in the descriptor ring with the largest xid), its checkpoint map,
 * and through it the ephemeral objects -- the space manager, the reaper, the two free queues' trees. Everything the
 * transaction changes is a copy: a physical object (an object map's node, a chunk bitmap, a chunk-info block) goes to
 * a block newly allocated, a virtual one (a volume superblock, a file-system tree's node) too, and its object map
 * says where; the blocks they leave go into a free queue. apfs_w_commit then writes the new blocks, the ephemeral
 * objects into the checkpoint data ring, a checkpoint map, and last a container superblock into the descriptor ring
 * with the next xid: until that one block is down, the previous checkpoint is the live one and nothing of the new one
 * is reachable.
 *
 * Blocks freed are held in the free queues until the transaction after the one that freed them is committed, when they go
 * back to the bitmaps (enough for a single writer: only the last checkpoint is ever mounted, and a block freed in
 * transaction N is one checkpoint N-1 used, not N).
 *
 * What a commit may hold is limited. A free queue's tree has a node limit, which the volume states and which is a function
 * of its size (apfsck holds a volume to it), and the queues' nodes go into the checkpoint rings three commits' worth at a
 * time. The main queue takes a record for every run freed. The internal pool's takes one for every chunk bitmap and
 * chunk-info block changed, and on a large volume that limit is less than the chunks there are (406 chunks and 4
 * chunk-info blocks on a 50 GB volume, 288 records): so
 *   - blocks go back to the bitmaps only as far as the commit has room for the chunks they lie in; the rest of them stay
 *     in the main queue for the commits after (a transaction that freed blocks all over the volume could not be
 *     committed after otherwise, and no commit can be too early for that);
 *   - an allocation takes no block of a chunk that the commit would have no room for;
 *   - the caller commits when apfs_w_queues_full says so, before the next operation, and an operation that frees without
 *     end does it in steps (apfs_w_may_free; apfs_fs_purge and _cut, apfs_fsw.h).
 *
 * What the reader keeps (apfs_lib's caches) is not changed here: after a commit a mount reads the container again.
 * Plain C, no kernel: the host tool tests it (tools/apfs/apfs-wtest.c) and apfsck judges what it writes.
 */
#ifndef _MISCFS_APFS_APFS_W_H_
#define _MISCFS_APFS_APFS_W_H_

#include "apfs_lib.h"
#include "apfs_format.h"

#define APFS_W_HASH     1024            /* buckets of the transaction's block table (a power of two) */
#define APFS_W_RUN_ANY  0xffffffffu     /* a chunk whose longest free run is not known */

/* A block the transaction has: read, or made, and changed (dirty: written at the commit) */
struct apfs_wblk {
	struct apfs_wblk *next;         /* in its hash bucket */
	struct apfs_wblk *lru_prev;     /* in the list of all of them, the one used last first */
	struct apfs_wblk *lru_next;
	uint64_t          addr;
	bool              dirty;
	bool              fresh;        /* allocated in this transaction */
	uint8_t          *data;
};

/* The blocks a deferred commit leaves to be written (copies), in order: those before SUPER_FROM, a flush, the rest, a flush */
struct apfs_wio {
	uint64_t addr;
	uint8_t *data;
};

struct apfs_wiolist {
	struct apfs_wio *v;
	uint32_t         n, room;
	uint32_t         super_from;    /* the first of the container superblock's writes */
	uint64_t         xid;           /* the transaction they make live */
};

/*
 * A free queue's entries, in memory: (xid, paddr) -> count. The first SORTED of them are in order, the others as they came:
 * fq_sort puts them in their places, before the queue is gone through or written.
 */
struct apfs_wfq_ent {
	apfs_xid_t xid;
	uint64_t   paddr;
	uint64_t   count;
};

struct apfs_wfq {
	struct apfs_wfq_ent *ent;
	uint32_t             count, room, sorted;
	apfs_oid_t           tree_oid;          /* the ephemeral tree's identifier, kept */
};

/* A chunk-info block, in memory */
struct apfs_wcib {
	uint64_t addr;                  /* where it is now (a new block once changed) */
	uint8_t *data;
	bool     dirty;
};

struct apfs_w {
	struct apfs_dev   dev;
	uint32_t          bs;
	uint64_t          block_count;
	uint8_t          *nxsb;         /* the live container superblock, to become the next */
	apfs_xid_t        xid;          /* the transaction being built: the live one's plus one */
	/* the ephemeral objects */
	uint8_t          *sm;           /* the space manager (sm_size bytes) */
	uint32_t          sm_size;
	apfs_oid_t        sm_oid;
	uint8_t          *reaper;
	apfs_oid_t        reaper_oid;
	struct apfs_wfq   fq[2];        /* APFS_SFQ_IP, APFS_SFQ_MAIN */
	/* the internal pool's bitmap, as the live checkpoint left it, and the transaction's changes to it */
	uint8_t          *ipbm;
	/* chunk-info blocks and chunk bitmaps */
	struct apfs_wcib *cib;
	uint32_t          cib_count;
	struct apfs_wblk **chunk_bm;    /* chunk i's bitmap, once read (or NULL) */
	uint64_t          chunk_count;
	/*
	 * Chunk i's longest run of free blocks: at most this (APFS_W_RUN_ANY: not known yet). An allocation leaves it as it
	 * is, blocks given back make it longer where they make a longer run, and a search that finds less says how long it
	 * really is: a chunk is not looked through again for what it does not have.
	 */
	uint32_t         *chunk_run;
	/* the blocks of the transaction */
	struct apfs_wblk *hash[APFS_W_HASH];
	struct apfs_wblk *blocks;               /* the one used last; the list goes on to the least lately used */
	struct apfs_wblk *blocks_tail;
	/*
	 * The table's own lock, when readers share the writer's (the kernel's: several reads at once, apfs_rw.c):
	 * finding, adding and moving a block go under it, a block's reading from the device does not. NULL: none.
	 */
	void            (*cache_lock)(void *ctx);
	void            (*cache_unlock)(void *ctx);
	void             *cache_ctx;
	uint64_t          nblocks, ndirty;      /* blocks held, and of them to be written at the commit */
	uint64_t          hint;                 /* where the last allocation ended: the next looks from there */
	/*
	 * Deferred commits (apfs_w_set_deferred): a commit builds the transaction's writes in PENDING and does no I/O;
	 * the caller writes them (apfs_w_io_write, without whatever lock guards W) and says so (apfs_w_io_done). Blocks
	 * a transaction freed are used again only once it is on the medium: DURABLE, the newest transaction that is.
	 */
	bool                 defer;
	struct apfs_wiolist *pending;
	uint64_t             durable;
	uint64_t          allocated, freed;     /* in this transaction, for the counts */
	uint32_t          room[2];              /* the records each free queue's tree may hold at a commit (fq_rooms) */
	uint32_t          moves;                /* records the commit will add to the internal pool's queue: see move_cost */
	uint32_t          most[2];              /* the most records a commit has had in each queue, for the counts */
	uint64_t          runs, runs_short;     /* runs allocated since the opening, and of them shorter than asked for */
	uint64_t          looks;                /* chunk bitmaps looked through for them */
	int64_t          *account;              /* when set: blocks allocated added to it, blocks freed taken off (a volume's) */
	const char       *why;                  /* the last error's reason */
};

/* The container on DEV opened for writing: the live checkpoint read, a transaction begun */
int apfs_w_open(struct apfs_w *w, const struct apfs_dev *dev);
void apfs_w_close(struct apfs_w *w);

/* Block ADDR as the transaction sees it (its own copy if it has one); the pointer stays good until the commit */
int apfs_w_read(struct apfs_w *w, uint64_t addr, uint8_t **out);

/* A block allocated for metadata or data: its address, and a zeroed buffer marked to be written */
int apfs_w_alloc(struct apfs_w *w, uint64_t *addr, uint8_t **out);

/*
 * Contiguous blocks allocated (file data): *GOT of them from *ADDR on; nothing is buffered for them. COUNT of them, the
 * first such run after the last allocation; where no run is that long, the longest there is. ENOSPC: not one block.
 */
int apfs_w_alloc_run(struct apfs_w *w, uint64_t count, uint64_t *addr, uint64_t *got);

/* Blocks ADDR..ADDR+COUNT-1 freed: into the main free queue, back in the bitmaps from the next transaction on */
int apfs_w_free(struct apfs_w *w, uint64_t addr, uint64_t count);

/*
 * A physical object changed: if it was allocated in this transaction, its buffer as it is; else a new block
 * with a copy of it (its oid the new address, its xid this transaction's) and the old one freed. *NEW_ADDR the
 * object's address from now on.
 */
int apfs_w_cow(struct apfs_w *w, uint64_t addr, uint64_t *new_addr, uint8_t **out);

/* Was block ADDR allocated in this transaction (so that it may be changed where it is)? */
bool apfs_w_fresh(struct apfs_w *w, uint64_t addr);

/* Marks a buffer from apfs_w_read/alloc/cow to be written at the commit */
void apfs_w_dirty(struct apfs_w *w, uint64_t addr);

/* The object header's identifier, xid, type and subtype set; the checksum is made at the commit */
void apfs_w_obj_init(uint8_t *blk, uint64_t oid, apfs_xid_t xid, uint32_t type, uint32_t subtype);

/*
 * Is the transaction near what the free queues' trees may hold? Commit before the next operation, then (and once more if
 * it still is: a transaction's own frees leave the main queue at the commit after its own).
 */
bool apfs_w_queues_full(struct apfs_w *w);

/* May an operation that has freed many runs free more in this transaction? (It stops where it can go on later, if not.) */
bool apfs_w_may_free(struct apfs_w *w);

/* Blocks freed and not free for allocation yet: the commits to come give them back */
uint64_t apfs_w_held(struct apfs_w *w);

/* The free blocks this transaction can still allocate: apfs_w_space, or less where the chunks they lie in are too many */
uint64_t apfs_w_reach(struct apfs_w *w);

/* Blocks free for allocation now (those freed in this transaction come back after the next commit) */
uint64_t apfs_w_space(struct apfs_w *w);

/*
 * After a commit: the blocks held for reading again dropped down to KEEP of them, the least lately used first.
 * (Every block is clean after a commit, and nothing holds a pointer into one.)
 */
void apfs_w_trim(struct apfs_w *w, uint64_t keep);

/*
 * The transaction written and made live; another begun (deferred: its writes left in w->pending, to be taken, written and
 * said to be done before the next commit)
 */
int apfs_w_commit(struct apfs_w *w);

/* Deferred commits on or off; a deferred commit's writes taken (NULL: none), written, and said to be done */
void apfs_w_set_deferred(struct apfs_w *w, bool on);
struct apfs_wiolist *apfs_w_take_io(struct apfs_w *w);
int apfs_w_io_write(const struct apfs_dev *dev, uint32_t bs, const struct apfs_wiolist *l);
void apfs_w_io_done(struct apfs_w *w, struct apfs_wiolist *l, int err);

/* A virtual object identifier, from the container's nx_next_oid */
uint64_t apfs_w_next_oid(struct apfs_w *w);

#endif /* _MISCFS_APFS_APFS_W_H_ */
