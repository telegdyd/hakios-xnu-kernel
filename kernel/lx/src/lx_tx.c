/*
 * The frames the radio never answers for.
 *
 * ath11k counts a frame as on its way from when it gives it to the radio until the radio's answer, and rests (WoW) only
 * when none is. In a rare boot (4 of some 430) one frame gets no answer, and upstream has nothing for that: the frame is
 * counted until the driver is taken down, so every doze after it is refused and no system sleep is deep.
 *
 * Qualcomm's own driver looks for such frames when it finds some on their way as the radio is to rest (qca-wifi-host-cmn,
 * dp_find_missing_tx_comp(); CONFIG_DP_TX_TRACKING, set in this platform's configuration): nothing left in the ring to the
 * radio, nothing in the ring from it, and no answer for 60 s. The same is looked for here. There the frame is given back once
 * its connection is gone; ath11k has no such moment short of taking the driver down, so it is given back at once.
 *
 * An answer that comes all the same finds no frame ("tx completion for unknown msdu_id") and counts nothing.
 */
#include <linux/kernel.h>
#include <linux/skbuff.h>

#include "core.h"
#include "debug.h"
#include "hal.h"

#include <lx_os.h>
#include "lx.h"

#define TX_ANSWER_NS	(60ull * 1000000000ull)

/* Before a doze: how many frames were given up. */
unsigned
lx_tx_give_up(struct ath11k *ar)
{
	struct ath11k_base *ab = ar->ab;
	unsigned given_up = 0;

	if (atomic_read(&ar->dp.num_tx_pending) == 0) {
		return (0);
	}
	for (size_t i = 0; i < ab->hw_params.hal_params->num_tx_rings; i++) {
		struct dp_tx_ring *ring = &ab->dp.tx_ring[i];
		struct hal_srng *to = &ab->hal.srng_list[ring->tcl_data_ring.ring_id];
		struct hal_srng *from = &ab->hal.srng_list[ring->tcl_comp_ring.ring_id];

		/* something still to be taken or answered for: these frames may be among it */
		if (READ_ONCE(*to->u.src_ring.tp_addr) != to->u.src_ring.hp ||
		    READ_ONCE(*from->u.dst_ring.hp_addr) != from->u.dst_ring.tp) {
			continue;
		}
		for (int id = 0;; id++) {
			struct sk_buff *skb;
			unsigned long long waited = 0;

			spin_lock_bh(&ring->tx_idr_lock);
			skb = idr_get_next(&ring->txbuf_idr, &id);
			if (skb != NULL) {
				waited = lx_os_continuous_nanoseconds() - ATH11K_SKB_CB(skb)->lx_given_ns;
				if (waited >= TX_ANSWER_NS) {
					idr_remove(&ring->txbuf_idr, id);	/* (ours now: an answer no longer finds it) */
				}
			}
			spin_unlock_bh(&ring->tx_idr_lock);
			if (skb == NULL) {
				break;
			}
			if (waited < TX_ANSWER_NS) {
				continue;
			}
			ath11k_warn(ab, "tx frame %d (%u bytes) has had no answer in %u s, both rings empty: given up\n",
			    id, skb->len, (unsigned)(waited / 1000000000ull));
			dma_unmap_single(ab->dev, ATH11K_SKB_CB(skb)->paddr, skb->len, DMA_TO_DEVICE);
			dev_kfree_skb_any(skb);
			given_up++;
			atomic_dec(&ar->dp.num_tx_pending);
		}
	}
	return (given_up);
}
