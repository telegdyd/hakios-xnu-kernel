/*
 * Qualcomm's IPCC, the doorbells the chip's processors ring each other through, from the side of the one who is rung:
 * one interrupt for all of them, as Linux's drivers/mailbox/qcom-ipcc.c has it (qcom_ipcc_irq_fn()).
 *
 * The block keeps every ring of a signal that is listened for (IPCC_ENABLE) and names them one at a time in
 * IPCC_RECEIVED until each is cleared; its interrupt (level) stays up while one is left. The handler reads and clears
 * them all, counts each for the processor it is from, and wakes the thread of that processor's driver and no other.
 * A ring nobody here has asked for (the always-on processor's after each mailbox message, a processor's from before
 * its driver runs) is cleared too, or it would hold the line up for good.
 *
 * Before, the audio DSP's driver alone took the interrupt and left the others' rings in place, looking every millisecond
 * while one was there; the modem's looked every millisecond always, the sensor DSP's every 100 us for 20 ms after each
 * message, which with the accelerometer's hundred samples a second was always: 10,000 switches of a thread a second on
 * a still home screen.
 *
 * A wait also ends by itself after NET_MS, a net for a ring that did not come; the driver counts what it finds then
 * (kern.hakios.ipcc: "found"). An interrupt with no ring behind it, IDLE_STORM times in a second, gives the line up for
 * this boot. adsp_irq=0: the interrupt is not taken, and every driver looks every millisecond. The board names the
 * interrupt in adsp { } interrupt; one that names none has the same.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "board.h"
#include "ipc.h"
#include "ipcc.h"
#include "mmio.h"

#define NET_MS                  100
#define NET_OFF_MS              1000
#define IDLE_STORM              5000
#define AT_ONCE                 32      /* rings heard in one interrupt; what is left brings the next at once */
#define RINGS                   6

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern bool hakios_screen_off(void) __attribute__((weak));
extern wait_result_t hakios_assert_wait_net(event_t event, uint32_t ms) __attribute__((weak));
extern void hakios_sleep_wake_source(uint32_t intid) __attribute__((weak));     /* psci_idle.c */
extern void hakios_adsp_note_ring(uint32_t who) __attribute__((weak));          /* adsp.c: who rang first after a sleep */

static LCK_GRP_DECLARE(ipcc_lock_group, "hakios-ipcc");
static LCK_MTX_DECLARE(ipcc_lock, &ipcc_lock_group);     /* who listens, and the interrupt taken and given back */

static struct {
	vm_offset_t base;
	uint32_t intid;
	volatile uint32_t on;                           /* taken, and not given up */
	bool attached, given_up;
	struct hakios_ipcc_ring *volatile ring[RINGS];  /* (a driver's static: never freed) */
	uint32_t interrupts, unclaimed, idle, idle_now;
	uint64_t idle_since, second;
} doors;

/* In interrupt context. */
static void
ipcc_arrived(__unused void *context, uint32_t intid)
{
	uint32_t who, heard;

	doors.interrupts++;
	for (heard = 0; heard < AT_ONCE && (who = rd(doors.base + IPCC_RECEIVED)) != IPCC_NOBODY; heard++) {
		struct hakios_ipcc_ring *ring = NULL;

		wr(doors.base + IPCC_CLEAR, who);
		if (hakios_adsp_note_ring != NULL) {
			hakios_adsp_note_ring(who);
		}
		for (unsigned i = 0; i < RINGS && ring == NULL; i++) {
			struct hakios_ipcc_ring *one = doors.ring[i];

			ring = one != NULL && one->client == who >> 16 ? one : NULL;
		}
		if (ring == NULL) {
			doors.unclaimed++;
			continue;
		}
		ring->glink += (who & 0xffff) == IPCC_GLINK;
		ring->smp2p += (who & 0xffff) == IPCC_SMP2P;
		hakios_ipcc_kick(ring);
	}
	if (heard == 0) {
		uint64_t now = mach_absolute_time();

		doors.idle++;
		if (now - doors.idle_since >= doors.second) {
			doors.idle_since = now;
			doors.idle_now = 0;
		}
		if (++doors.idle_now > IDLE_STORM) {
			gic_v3_spi_mask(intid);
			doors.given_up = true;
			__atomic_store_n(&doors.on, 0, __ATOMIC_RELEASE);
			for (unsigned i = 0; i < RINGS; i++) {
				if (doors.ring[i] != NULL) {
					hakios_ipcc_kick(doors.ring[i]);
				}
			}
		}
	}
}

/* ipcc_lock held */
static void
ipcc_take(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t wanted = 1;

	if (doors.attached || doors.given_up || board == NULL || board->adsp.interrupt == 0 || board->ipc.ipcc == 0) {
		return;
	}
	PE_parse_boot_argn("adsp_irq", &wanted, sizeof(wanted));
	if (wanted == 0) {
		printf("ipcc: the doorbells' interrupt is not taken (adsp_irq=0): each link's thread looks every millisecond\n");
		return;
	}
	if (doors.base == 0) {
		doors.base = ml_io_map(board->ipc.ipcc, 0x1000);
	}
	doors.intid = board->adsp.interrupt;
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &doors.second);
	/* (attaching enables the line: rings already there come at once) */
	__atomic_store_n(&doors.on, 1, __ATOMIC_RELEASE);
	if (gic_v3_spi_attach(doors.intid, false, ipcc_arrived, NULL) != KERN_SUCCESS) {
		__atomic_store_n(&doors.on, 0, __ATOMIC_RELEASE);
		printf("ipcc: THE DOORBELLS' INTERRUPT (GIC %u) CANNOT BE TAKEN: each link's thread looks every millisecond\n", doors.intid);
		return;
	}
	doors.attached = true;
	printf("ipcc: the doorbells' interrupt (GIC %u, level) wakes the thread of whoever's processor rang\n", doors.intid);
	/*
	 * And the system while it sleeps (COMMON-PORT.md "System sleep", step 3): the battery manager's notices (a charger
	 * plugged in or pulled out) and the modem's calls ring these doorbells. The handler runs once the sleep is over (a
	 * dark wake), and the link's thread reads what was said.
	 */
	if (hakios_sleep_wake_source != NULL) {
		hakios_sleep_wake_source(doors.intid);
	}
}

void
hakios_ipcc_listen(struct hakios_ipcc_ring *ring)
{
	unsigned at = RINGS;

	lck_mtx_lock(&ipcc_lock);
	for (unsigned i = RINGS; i-- > 0;) {
		if (doors.ring[i] == ring) {
			at = i;
			break;
		}
		at = doors.ring[i] == NULL ? i : at;
	}
	if (at < RINGS) {
		ring->glink = ring->smp2p = 0;
		__atomic_store_n(&doors.ring[at], ring, __ATOMIC_RELEASE);
	} else {
		printf("ipcc: NO PLACE LEFT for %s: its rings are not heard, its thread goes by the net\n", ring->name);
	}
	ipcc_take();
	lck_mtx_unlock(&ipcc_lock);
}

void
hakios_ipcc_unlisten(struct hakios_ipcc_ring *ring)
{
	bool others = false;

	lck_mtx_lock(&ipcc_lock);
	for (unsigned i = 0; i < RINGS; i++) {
		if (doors.ring[i] == ring) {
			doors.ring[i] = NULL;
			printf("ipcc: %s: GLINK rang %u times, SMP2P %u; waits ended by a ring %u, by the net %u (%u of them found work)\n",
			    ring->name, ring->glink, ring->smp2p, ring->by_ring, ring->by_net, ring->net_found);
		}
		others = others || doors.ring[i] != NULL;
	}
	if (!others && doors.attached) {
		__atomic_store_n(&doors.on, 0, __ATOMIC_RELEASE);
		gic_v3_spi_detach(doors.intid);
		doors.attached = false;
	}
	lck_mtx_unlock(&ipcc_lock);
}

bool
hakios_ipcc_taken(void)
{
	return __atomic_load_n(&doors.on, __ATOMIC_ACQUIRE) != 0;
}

uint32_t
hakios_ipcc_intid(void)
{
	return doors.attached ? doors.intid : 0;
}

void
hakios_ipcc_kick(struct hakios_ipcc_ring *ring)
{
	__atomic_store_n(&ring->rang, 1, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&ring->rang);
}

bool
hakios_ipcc_wait(struct hakios_ipcc_ring *ring, uint32_t retry_ms)
{
	bool off;

	if (!hakios_ipcc_taken()) {
		delay_for_interval(1, NSEC_PER_MSEC);
		return true;
	}
	off = hakios_screen_off != NULL && hakios_screen_off();
	if (retry_ms != 0) {
		assert_wait_timeout((event_t)&ring->rang, THREAD_UNINT, retry_ms, NSEC_PER_MSEC);
	} else if (off && hakios_assert_wait_net != NULL) {
		(void)hakios_assert_wait_net((event_t)&ring->rang, NET_OFF_MS);
	} else {
		assert_wait_timeout((event_t)&ring->rang, THREAD_UNINT, off ? NET_OFF_MS : NET_MS, NSEC_PER_MSEC);
	}
	if (__atomic_exchange_n(&ring->rang, 0, __ATOMIC_ACQUIRE) != 0) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		ring->by_ring++;
		return true;
	}
	(void)thread_block(THREAD_CONTINUE_NULL);
	if (__atomic_exchange_n(&ring->rang, 0, __ATOMIC_ACQUIRE) != 0) {
		ring->by_ring++;
		return true;
	}
	ring->by_net += retry_ms == 0;
	return false;
}

static int
sysctl_ipcc SYSCTL_HANDLER_ARGS
{
	char text[768];
	size_t at;

#pragma unused(oidp, arg1, arg2)
	at = (size_t)snprintf(text, sizeof(text), "taken %u interrupts %u, of them empty %u; rings of nobody's here %u\n",
	    hakios_ipcc_taken(), doors.interrupts, doors.idle, doors.unclaimed);
	for (unsigned i = 0; i < RINGS; i++) {
		struct hakios_ipcc_ring *ring = doors.ring[i];

		if (ring != NULL && at < sizeof(text)) {
			at += (size_t)snprintf(text + at, sizeof(text) - at, "%s: glink %u smp2p %u waits: rung %u net %u found %u\n", ring->name,
			    ring->glink, ring->smp2p, ring->by_ring, ring->by_net, ring->net_found);
		}
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, ipcc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_ipcc, "A",
    "the other processors' doorbells: the interrupts, and each processor's rings and its thread's waits");
