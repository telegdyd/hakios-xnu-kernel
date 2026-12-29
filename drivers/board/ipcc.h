/* The doorbells the chip's processors ring us through (board/ipcc.c), for the drivers that talk to one of them */
#ifndef HAKIOS_BOARD_IPCC_H
#define HAKIOS_BOARD_IPCC_H

#include <stdbool.h>
#include <stdint.h>

/* One processor's doorbells: its driver's, static, filled in with the first two */
struct hakios_ipcc_ring {
	const char *name;               /* "the modem" */
	uint32_t client;                /* its number at the block (dt: the second cell of its mboxes, over 16 bits) */
	volatile uint32_t glink, smp2p; /* its rings so far, by signal */
	volatile uint32_t rang;         /* one since the last wait ended */
	uint32_t by_ring, by_net;       /* waits a ring ended, and those that ended by themselves */
	uint32_t net_found;             /* ... and then found work: a ring that did not come (the driver counts it) */
};

/* From before the processor's signals are listened for (IPCC_ENABLE) until after they are not. Not in interrupt context. */
void hakios_ipcc_listen(struct hakios_ipcc_ring *ring);
void hakios_ipcc_unlisten(struct hakios_ipcc_ring *ring);
/* The interrupt is taken: rings are counted and cleared there, and a driver leaves IPCC_RECEIVED alone. */
bool hakios_ipcc_taken(void);
/*
 * Until the processor has rung, or RETRY_MS are over (0: the net, some 100 ms, or a second with the screen off). True for
 * a ring. Without the interrupt: a millisecond, and true.
 */
bool hakios_ipcc_wait(struct hakios_ipcc_ring *ring, uint32_t retry_ms);
/* Ends that wait, as a ring does: there is work for the thread that did not come from the processor. */
void hakios_ipcc_kick(struct hakios_ipcc_ring *ring);
/* The interrupt, once taken; 0: not taken */
uint32_t hakios_ipcc_intid(void);

#endif /* HAKIOS_BOARD_IPCC_H */
