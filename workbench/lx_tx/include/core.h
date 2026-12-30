/* What lx_tx.c uses of ath11k, LinuxKPI and the kernel, by the names and shapes they have there. */
#ifndef LX_TX_TEST_CORE_H
#define LX_TX_TEST_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint64_t u64, dma_addr_t;
typedef struct { int v; } atomic_t;
typedef struct { bool held; } spinlock_t;
#define __printflike(a, b) __attribute__((format(printf, a, b)))
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define atomic_read(a) ((a)->v)
#define atomic_dec(a) ((void)(a)->v--)
enum { DMA_TO_DEVICE = 1, RINGS = 3, IDS = 16 };

struct ath11k_skb_cb { dma_addr_t paddr; u64 lx_given_ns; };
struct sk_buff { u32 len; struct ath11k_skb_cb cb; int freed, unmapped; };
#define ATH11K_SKB_CB(skb) (&(skb)->cb)

struct idr { struct sk_buff *things[IDS]; spinlock_t *lock; };
struct device { int unused; };
struct dp_srng { u32 ring_id; };
struct dp_tx_ring { struct dp_srng tcl_data_ring, tcl_comp_ring; struct idr txbuf_idr; spinlock_t tx_idr_lock; };
struct hal_srng { union { struct { u32 hp; u32 *tp_addr; } src_ring; struct { u32 tp; u32 *hp_addr; } dst_ring; } u; };
struct hal_params { size_t num_tx_rings; };
struct ath11k_base {
	struct device *dev;
	struct { const struct hal_params *hal_params; } hw_params;
	struct { struct dp_tx_ring tx_ring[RINGS]; } dp;
	struct { struct hal_srng srng_list[2 * RINGS]; } hal;
};
struct ath11k { struct ath11k_base *ab; struct { atomic_t num_tx_pending; } dp; };

void spin_lock_bh(spinlock_t *lock);
void spin_unlock_bh(spinlock_t *lock);
void *idr_get_next(struct idr *idr, int *id);
void *idr_remove(struct idr *idr, int id);
void dma_unmap_single(struct device *dev, dma_addr_t at, size_t size, int direction);
void dev_kfree_skb_any(struct sk_buff *skb);
unsigned long long lx_os_continuous_nanoseconds(void);
#define ath11k_warn(ab, ...) ((void)(ab), (void)snprintf(NULL, 0, __VA_ARGS__))
unsigned lx_tx_give_up(struct ath11k *ar);
#endif
