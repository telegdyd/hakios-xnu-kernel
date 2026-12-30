/* lx_tx.c: a frame the radio never answered for is given back once, and no other frame ever is. */
#include <string.h>
#include "core.h"

#define S 1000000000ull
static unsigned checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAILED line %d: %s\n", __LINE__, #x); } } while (0)

static const struct hal_params params = { .num_tx_rings = RINGS };
static struct device device;
static struct ath11k_base ab;
static struct ath11k ar;
static u32 pointers[2 * RINGS];		/* where the radio writes how far it is */
static struct sk_buff frames[IDS];
static unsigned long long now;
static unsigned looks;
static bool any_lock;

void spin_lock_bh(spinlock_t *l) { CHECK(!l->held); l->held = any_lock = true; }
void spin_unlock_bh(spinlock_t *l) { CHECK(l->held); l->held = any_lock = false; }
void *idr_get_next(struct idr *idr, int *id)
{
	CHECK(idr->lock->held);
	looks++;
	for (int i = *id; i < IDS; i++) if (idr->things[i] != NULL) { *id = i; return idr->things[i]; }
	return NULL;
}
void *idr_remove(struct idr *idr, int id)
{
	void *was = idr->things[id];
	CHECK(idr->lock->held);
	idr->things[id] = NULL;
	return was;
}
void dma_unmap_single(struct device *dev, dma_addr_t at, size_t size, int direction)
{
	CHECK(dev == &device && direction == DMA_TO_DEVICE && !any_lock);
	for (int i = 0; i < IDS; i++) if (frames[i].cb.paddr == at) { CHECK(frames[i].len == size && !frames[i].freed); frames[i].unmapped++; return; }
	CHECK(!"an address of no frame");
}
void dev_kfree_skb_any(struct sk_buff *skb) { CHECK(skb->unmapped == 1 && !any_lock); skb->freed++; }
unsigned long long lx_os_continuous_nanoseconds(void) { return now; }

static void begin(void)
{
	memset(&ab, 0, sizeof(ab)); memset(&ar, 0, sizeof(ar)); memset(frames, 0, sizeof(frames));
	ab.dev = &device; ab.hw_params.hal_params = &params; ar.ab = &ab;
	now = 1000 * S; looks = 0;
	for (u32 i = 0; i < RINGS; i++) {
		struct dp_tx_ring *ring = &ab.dp.tx_ring[i];
		ring->tcl_data_ring.ring_id = i; ring->tcl_comp_ring.ring_id = RINGS + i;
		ring->txbuf_idr.lock = &ring->tx_idr_lock;
		pointers[i] = ab.hal.srng_list[i].u.src_ring.hp = 40 + i;
		pointers[RINGS + i] = ab.hal.srng_list[RINGS + i].u.dst_ring.tp = 80 + i;
		ab.hal.srng_list[i].u.src_ring.tp_addr = &pointers[i];
		ab.hal.srng_list[RINGS + i].u.dst_ring.hp_addr = &pointers[RINGS + i];
	}
}
static struct sk_buff *frame(int ring, int id, unsigned long long age)
{
	struct sk_buff *skb = &frames[id];
	skb->len = 60 + (u32)id; skb->cb.paddr = 0xa0000000u + 4096u * (u32)id; skb->cb.lx_given_ns = now - age;
	ab.dp.tx_ring[ring].txbuf_idr.things[id] = skb;
	ar.dp.num_tx_pending.v++;
	return skb;
}
#define LEFT(ring, id) (ab.dp.tx_ring[ring].txbuf_idr.things[id] == &frames[id] && !frames[id].freed && !frames[id].unmapped)
#define GONE(ring, id) (ab.dp.tx_ring[ring].txbuf_idr.things[id] == NULL && frames[id].freed == 1 && frames[id].unmapped == 1)

int main(void)
{
	/* nothing on its way: not even looked at */
	begin();
	CHECK(lx_tx_give_up(&ar) == 0 && looks == 0);

	/* one that is long without an answer: given back, once, and the count is right for the doze */
	begin(); frame(0, 5, 60 * S);
	CHECK(lx_tx_give_up(&ar) == 1 && GONE(0, 5) && ar.dp.num_tx_pending.v == 0);
	CHECK(lx_tx_give_up(&ar) == 0 && GONE(0, 5) && ar.dp.num_tx_pending.v == 0);

	/* one that may still be answered */
	begin(); frame(0, 5, 60 * S - 1);
	CHECK(lx_tx_give_up(&ar) == 0 && LEFT(0, 5) && ar.dp.num_tx_pending.v == 1);
	now++;
	CHECK(lx_tx_give_up(&ar) == 1 && GONE(0, 5) && ar.dp.num_tx_pending.v == 0);

	/* the radio has not taken everything, or there are answers not read yet: these frames may be among it */
	begin(); frame(0, 0, 300 * S); pointers[0]--;
	CHECK(lx_tx_give_up(&ar) == 0 && LEFT(0, 0) && ar.dp.num_tx_pending.v == 1);
	begin(); frame(0, 0, 300 * S); pointers[RINGS]++;
	CHECK(lx_tx_give_up(&ar) == 0 && LEFT(0, 0) && ar.dp.num_tx_pending.v == 1);

	/* among others, the first and the last number included; a busy ring does not keep the next from being looked at */
	begin();
	frame(0, 1, 300 * S); pointers[0]--;
	frame(1, 0, 61 * S); frame(1, 3, 2 * S); frame(1, 4, 90 * S); frame(1, 5, 90 * S); frame(1, 6, 0);
	frame(2, IDS - 1, 3600 * S);
	CHECK(lx_tx_give_up(&ar) == 4 && ar.dp.num_tx_pending.v == 3);
	CHECK(LEFT(0, 1) && GONE(1, 0) && LEFT(1, 3) && GONE(1, 4) && GONE(1, 5) && LEFT(1, 6) && GONE(2, IDS - 1));

	printf("lx_tx: %u checks, %u failed\n", checks, failures);
	return failures != 0;
}
