/*
 * Holding the phone back when the battery cannot give what it draws ("battery current limiting", BCL): a burst of every
 * core and the GPU at full speed pulls the voltage of a low, cold or old battery down, and under some voltage the phone
 * is simply off. The PM8350B and the PM8350C each watch for that all the time (peripheral 0x47, qcom,bcl-v5): three
 * levels, each an interrupt when the battery's voltage falls under its trip, the first two on the PM8350B also when its
 * current rises over one. What a level holds back is what the phone's own system does at it (the thermal zones
 * pm8350b-bcl-lvl0 to 2 and pm8350c-bcl-lvl0 to 2 of its device tree), given in the board's bcl { }:
 *   - cores the scheduler is not to use (board/cpufreq.c, at its next look: 8 ms at most);
 *   - the GPU some speeds below its fastest (board/adreno.c, at the next submission or look: 50 ms at most).
 * Its system also holds back the modem's transmitter and the compute DSP: neither works here.
 *
 * A level that trips has its interrupt switched off and is looked at every 100 ms; once the condition has passed what
 * it held is given back and the interrupt switched on again. Nothing is polled while nothing is held.
 *
 * What is written to a PMIC, to the two monitors alone: their interrupts' setup and the trips of the current, which the
 * phone's own driver sets from the device tree as well (the voltages' are the boot firmware's, and stay). All of it is
 * put back at the run's end.
 *
 * The interrupts come on the PMIC arbiter's one line, which the buttons' driver has (board/buttons.c): it asks
 * hakios_bcl_interrupt() for a channel that is no key's. While that line is not served, the monitors are read every
 * 100 ms.
 *
 *   bcl=0                    off: nothing read, nothing written (on by default on a board with "bcl-pmic5")
 *   kern.hakios.bcl          what is held now; each monitor's readings, trips and how often each level tripped; the
 *                            time each level was held
 *   kern.hakios.bcl_on       (root) 0: the monitors put back as they were found and nothing held, 1: watched again
 *   kern.hakios.bcl_test     (root) levels to hold as if they had tripped, a bit each; 0 none
 *   kern.hakios.bcl_trip_ma  (root) the current at which level 0 trips, to have the PMIC itself trip it; 0 the board's
 *
 * Registers: Linux drivers/thermal/qcom/bcl_pmic5.c, and for the interrupts drivers/spmi/spmi-pmic-arb.c.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "bcl_core.h"
#include "log.h"

#define say hakios_say

#include "mmio.h"
#include "spmi.h"

/* a monitor's registers */
#define BCL_TYPE                0x04            /* and the subtype after it */
#define BCL_STATUS              0x08            /* a bit per level, as it is now */
#define BCL_MONITOR_EN          0x46            /* [7] */
#define BCL_TRIPS               0x48            /* the voltages' of levels 0, 1 and 2, then the currents' of 0 and 1 */
#define BCL_CURRENT_TRIPS       0x4b
#define BCL_VOLTAGE             0x76
#define BCL_CURRENT             0x86            /* 0: no new reading */

/* ... and every PMIC peripheral's, for its interrupts: a bit per level here */
#define INT_NOW                 0x10
#define INT_SET_TYPE            0x11
#define INT_POLARITY_HIGH       0x12
#define INT_POLARITY_LOW        0x13
#define INT_LATCHED_CLR         0x14
#define INT_EN_SET              0x15            /* (read: those that are on) */
#define INT_EN_CLR              0x16

#define HOLD_MS                 100             /* what a level holds is held this long at least, and looked at as often */
#define NET_MS                  10000           /* the longest wait with nothing held */
#define UNREAD_MOST             10              /* a monitor not read for so many looks: what it held is let go */
#define SAID_MOST               32              /* changes said in the log; all are counted */

extern wait_result_t hakios_assert_wait_net(event_t event, uint32_t ms) __attribute__((weak));

static struct monitor {
	uint16_t id;                            /* slave << 8 | peripheral */
	int channel;
	vm_offset_t observer, write;            /* write 0: not in use */
	bool current;                           /* it sees the battery's current */
	uint8_t trips[5];                       /* as they are set now */
	uint8_t found_interrupts[3], found_current[2];
	uint8_t held;                           /* the levels under way: their interrupts are off */
	unsigned unread;
	uint32_t count[BCL_LEVELS];
	uint32_t least_mv;                      /* read when a level tripped (0: none has) */
	int32_t most_ma;
} monitors[HAKIOS_BCL_MONITORS];

static struct hakios_spmi arb;
static LCK_GRP_DECLARE(bcl_lck_grp, "hakios-bcl");
static LCK_MTX_DECLARE(bcl_lock, &bcl_lck_grp);
static bool running, leaving;
static uint32_t watching = 1;                   /* kern.hakios.bcl_on */
static uint32_t held, held_test;                /* levels, a bit each */
static uint32_t trip_ma;                        /* kern.hakios.bcl_trip_ma */
static uint32_t held_cores, held_gpu;           /* what that holds back, for cpufreq.c and adreno.c */
static uint64_t held_since, held_for[BCL_LEVELS];
static uint32_t interrupts, failed, said;
static volatile uint32_t rang;

/* ---- the monitors' registers --------------------------------------------------------------------- */

/*
 * One transfer; asked for again, twice at most, if the arbiter drops it. On the way back to the loader, interrupts off,
 * the others who use the bus are stopped, one of them perhaps holding its lock: it is not taken then.
 */
static const char *
transfer(const struct monitor *m, uint8_t reg, uint8_t *bytes, uint32_t count, bool write)
{
	const bool locked = !leaving || ml_get_interrupts_enabled();
	const char *problem = NULL;

	for (unsigned again = 0; again < 3; again++) {
		if (locked) {
			hakios_spmi_lock();
		}
		problem = write ? hakios_spmi_write(m->write, reg, bytes[0]) : hakios_spmi_read(m->observer, reg, bytes, count);
		if (locked) {
			hakios_spmi_unlock();
		}
		if (problem == NULL) {
			return NULL;
		}
	}
	failed++;
	return problem;
}

static const char *
monitor_read(const struct monitor *m, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	return transfer(m, reg, bytes, count, false);
}

static const char *
monitor_write(const struct monitor *m, uint8_t reg, uint8_t value)
{
	return transfer(m, reg, &value, 1, true);
}

/* the voltage of one cell and the battery's current as the monitor last read them; 0 for what it has not */
static void
readings(const struct monitor *m, uint32_t *mv, int32_t *ma)
{
	uint8_t voltage = BCL_VOLTAGE_NONE, current = 0;

	(void)monitor_read(m, BCL_VOLTAGE, &voltage, 1);
	if (m->current) {
		(void)monitor_read(m, BCL_CURRENT, &current, 1);
	}
	*mv = voltage != BCL_VOLTAGE_NONE ? bcl_mv(voltage) : 0;
	*ma = bcl_ma(current);
}

/* ---- what is held back (the lock held) ------------------------------------------------------------ */

uint32_t
hakios_bcl_paused_cores(void)
{
	return os_atomic_load(&held_cores, relaxed);
}

uint32_t
hakios_bcl_gpu_down(void)
{
	return os_atomic_load(&held_gpu, relaxed);
}

static void
account(void)
{
	const uint64_t now = mach_absolute_time();

	for (unsigned level = 0; level < BCL_LEVELS; level++) {
		held_for[level] += (held >> level & 1) ? now - held_since : 0;
	}
	held_since = now;
}

static void
apply(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t want = held_test & BCL_ALL_LEVELS;

	for (unsigned i = 0; i < HAKIOS_BCL_MONITORS; i++) {
		want |= monitors[i].held;
	}
	if (want == held) {
		return;
	}
	account();
	held = want;
	os_atomic_store(&held_cores, bcl_cores(held, board->bcl.pause_cores), relaxed);
	os_atomic_store(&held_gpu, bcl_gpu(held, board->bcl.gpu_down), relaxed);
	if (said < SAID_MOST) {
		said++;
		say("bcl: levels %#x under way%s: cores %#x not used, the GPU %u speeds below its fastest%s\n", held,
		    held_test != 0 ? " (kern.hakios.bcl_test)" : "", held_cores, held_gpu,
		    said == SAID_MOST ? " (no more of these lines: kern.hakios.bcl counts them)" : "");
	}
}

/* those levels of that monitor have tripped: their interrupts off until the condition has passed */
static void
tripped(struct monitor *m, uint8_t levels)
{
	uint32_t mv;
	int32_t ma;

	(void)monitor_write(m, INT_EN_CLR, levels);
	(void)monitor_write(m, INT_LATCHED_CLR, levels);
	m->held |= levels;
	for (unsigned level = 0; level < BCL_LEVELS; level++) {
		m->count[level] += levels >> level & 1;
	}
	readings(m, &mv, &ma);
	if (mv != 0 && (m->least_mv == 0 || mv < m->least_mv)) {
		m->least_mv = mv;
	}
	m->most_ma = MAX(m->most_ma, ma);
}

static void
look(struct monitor *m)
{
	uint8_t status, passed;

	if (monitor_read(m, BCL_STATUS, &status, 1) != NULL) {
		if (++m->unread >= UNREAD_MOST && m->held != 0) {
			say("bcl: slave %u has not been read for %u looks: what it held is let go\n", m->id >> 8, m->unread);
			m->held = 0;
		}
		return;
	}
	m->unread = 0;
	status &= BCL_ALL_LEVELS;
	passed = m->held & (uint8_t)~status;
	if ((status & (uint8_t)~m->held) != 0) {
		tripped(m, status & (uint8_t)~m->held);
	}
	if (passed != 0) {
		m->held &= (uint8_t)~passed;
		(void)monitor_write(m, INT_LATCHED_CLR, passed);
		(void)monitor_write(m, INT_EN_SET, passed);
		/* (back again before its interrupt was on: no edge will say so) */
		if (monitor_read(m, BCL_STATUS, &status, 1) == NULL && (status & passed) != 0) {
			tripped(m, status & passed);
		}
	}
}

/*
 * The arbiter's interrupt is for this channel (the buttons' thread, which serves its line): false if it is not one of
 * the monitors'.
 */
bool
hakios_bcl_interrupt(uint32_t channel)
{
	for (unsigned i = 0; i < HAKIOS_BCL_MONITORS && !leaving && watching; i++) {
		struct monitor *m = &monitors[i];
		uint32_t status;

		if (m->write == 0 || m->channel != (int)channel) {
			continue;
		}
		lck_mtx_lock(&bcl_lock);
		status = rd(m->write + CHNL_IRQ_STATUS);
		wr(m->write + CHNL_IRQ_CLEAR, status);
		interrupts++;
		if ((status & BCL_ALL_LEVELS) != 0) {
			tripped(m, status & BCL_ALL_LEVELS);
			apply();
		}
		lck_mtx_unlock(&bcl_lock);
		__atomic_store_n(&rang, 1, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&rang);
		return true;
	}
	return false;
}

/* ---- the start, the watch, the end ------------------------------------------------------------------ */

/* The monitor found, its state said (the lock held). */
static bool
monitor_start(struct monitor *m, uint16_t id, bool current)
{
	const char *problem;
	uint8_t kind[2] = { 0, 0 }, enable = 0, is[8] = { 0 };
	bool ours = false;
	uint32_t mv;
	int32_t ma;

	m->id = id;
	m->channel = hakios_spmi_find(&arb, id, &ours);
	if (m->channel < 0 || !ours) {
		say("bcl: slave %u, peripheral %#x: %s: not watched\n", id >> 8, id & 0xff,
		    m->channel < 0 ? "no channel of the arbiter" : "its channel is another system's to write");
		return false;
	}
	m->observer = hakios_spmi_observer(&arb, (uint32_t)m->channel);
	if ((problem = monitor_read(m, BCL_TYPE, kind, 2)) != NULL || (problem = monitor_read(m, BCL_MONITOR_EN, &enable, 1)) != NULL ||
	    (problem = monitor_read(m, BCL_TRIPS, m->trips, 5)) != NULL || (problem = monitor_read(m, INT_NOW, is, 8)) != NULL) {
		say("bcl: slave %u: %s: not watched\n", id >> 8, problem);
		return false;
	}
	memcpy(m->found_interrupts, &is[1], sizeof(m->found_interrupts));
	memcpy(m->found_current, &m->trips[3], sizeof(m->found_current));
	m->current = current;
	readings(m, &mv, &ma);
	say("bcl: slave %u channel %d: type %#x/%#x, enable %#x, trips %#x %#x %#x, current's %#x %#x; interrupts: now %#x, edge %#x, "
	    "high %#x, low %#x, on %#x; %u mV a cell, %d mA\n", id >> 8, m->channel, kind[0], kind[1], enable, m->trips[0],
	    m->trips[1], m->trips[2], m->trips[3], m->trips[4], is[0], is[1], is[2], is[3], is[5], mv, ma);

	m->write = hakios_spmi_map_write(&arb, (uint32_t)m->channel);
	if (m->write == 0) {
		say("bcl: slave %u: its write channel cannot be mapped: not watched\n", id >> 8);
		return false;
	}
	if (!(enable & 0x80)) {
		(void)monitor_write(m, BCL_MONITOR_EN, 0x80);
	}
	return true;
}

/* The current's trips and the interrupts, as this driver has them (the lock held). */
static void
monitor_set(struct monitor *m)
{
	const uint32_t *current_ma = hakios_board()->bcl.current_ma;
	const uint8_t *is = m->found_interrupts;
	const char *problem = NULL;
	uint8_t on = 0;

	for (unsigned i = 0; m->current && problem == NULL && i < 2; i++) {
		problem = monitor_write(m, (uint8_t)(BCL_CURRENT_TRIPS + i), bcl_ma_code(current_ma[i]));
	}
	/* a level's interrupt: its bit going up */
	wr(m->write + CHNL_IRQ_CLEAR, 0xff);
	wr(m->write + CHNL_ACC_ENABLE, 1);
	if (problem != NULL || (problem = monitor_write(m, INT_SET_TYPE, is[0] | BCL_ALL_LEVELS)) != NULL ||
	    (problem = monitor_write(m, INT_POLARITY_HIGH, is[1] | BCL_ALL_LEVELS)) != NULL ||
	    (problem = monitor_write(m, INT_POLARITY_LOW, is[2] & (uint8_t)~BCL_ALL_LEVELS)) != NULL ||
	    (problem = monitor_write(m, INT_LATCHED_CLR, BCL_ALL_LEVELS)) != NULL ||
	    (problem = monitor_write(m, INT_EN_SET, BCL_ALL_LEVELS)) != NULL || (problem = monitor_read(m, BCL_TRIPS, m->trips, 5)) != NULL ||
	    (problem = monitor_read(m, INT_EN_SET, &on, 1)) != NULL) {
		say("bcl: slave %u: setting it up: %s\n", m->id >> 8, problem);
	}
	say("bcl: slave %u trips under %u, %u and %u mV a cell; interrupts on %#x\n", m->id >> 8, bcl_mv(m->trips[0]),
	    bcl_compare_mv(m->trips[1]), bcl_compare_mv(m->trips[2]), on);
	if (m->current) {
		say("bcl: slave %u trips over %d and %d mA\n", m->id >> 8, bcl_ma(m->trips[3]), bcl_ma(m->trips[4]));
	}
}

/* ... and as the firmware left them */
static void
monitor_reset(struct monitor *m)
{
	(void)monitor_write(m, INT_EN_CLR, BCL_ALL_LEVELS);
	(void)monitor_write(m, INT_LATCHED_CLR, BCL_ALL_LEVELS);
	(void)monitor_write(m, INT_SET_TYPE, m->found_interrupts[0]);
	(void)monitor_write(m, INT_POLARITY_HIGH, m->found_interrupts[1]);
	(void)monitor_write(m, INT_POLARITY_LOW, m->found_interrupts[2]);
	for (unsigned level = 0; m->current && level < 2; level++) {
		(void)monitor_write(m, (uint8_t)(BCL_CURRENT_TRIPS + level), m->found_current[level]);
	}
	wr(m->write + CHNL_ACC_ENABLE, 0);
	wr(m->write + CHNL_IRQ_CLEAR, 0xff);
}

/* true if an interrupt ended it */
static bool
bcl_wait(uint32_t ms)
{
	if (hakios_assert_wait_net != NULL) {
		(void)hakios_assert_wait_net((event_t)&rang, ms);
	} else {
		assert_wait_timeout((event_t)&rang, THREAD_UNINT, ms, NSEC_PER_MSEC);
	}
	if (__atomic_load_n(&rang, __ATOMIC_ACQUIRE) != 0) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
	return __atomic_exchange_n(&rang, 0, __ATOMIC_ACQUIRE) != 0;
}

static void
bcl_thread(__unused void *arg, __unused wait_result_t result)
{
	const struct hakios_board *board = hakios_board();
	unsigned watched = 0;

	lck_mtx_lock(&bcl_lock);
	if (hakios_spmi_map(&arb)) {
		running = true;
		for (unsigned i = 0; i < HAKIOS_BCL_MONITORS && board->bcl.monitors[i] != 0; i++) {
			if (monitor_start(&monitors[i], board->bcl.monitors[i], i == 0)) {
				monitor_set(&monitors[i]);
				watched++;
			}
		}
	}
	lck_mtx_unlock(&bcl_lock);
	if (watched == 0) {
		say("bcl: no monitor to watch: nothing is held back for the battery\n");
		thread_terminate(current_thread());
		return;
	}
	while (!leaving) {
		bool quiet = true;

		lck_mtx_lock(&bcl_lock);
		for (unsigned i = 0; i < HAKIOS_BCL_MONITORS && !leaving; i++) {
			if (monitors[i].write != 0 && watching) {
				look(&monitors[i]);
				quiet = quiet && monitors[i].held == 0;
			}
		}
		apply();
		lck_mtx_unlock(&bcl_lock);
		if (bcl_wait(!watching || (quiet && hakios_spmi_interrupts()) ? NET_MS : HOLD_MS)) {
			delay_for_interval(HOLD_MS, NSEC_PER_MSEC);     /* (what the interrupt held, held so long at least) */
		}
	}
	thread_terminate(current_thread());
}

/* The monitors as the firmware left them (loader_return.c, reboot.c). */
void
hakios_bcl_quiesce(void)
{
	const bool threads = ml_get_interrupts_enabled();       /* (before a reset; on the way to the loader all are stopped) */

	if (!running || leaving) {
		return;
	}
	leaving = true;
	if (threads) {
		lck_mtx_lock(&bcl_lock);
	}
	for (unsigned i = 0; i < HAKIOS_BCL_MONITORS; i++) {
		struct monitor *m = &monitors[i];

		if (m->write == 0) {
			continue;
		}
		monitor_reset(m);
		say("bcl: slave %u as it was found; levels tripped %u, %u and %u times\n", m->id >> 8, m->count[0], m->count[1],
		    m->count[2]);
	}
	if (threads) {
		lck_mtx_unlock(&bcl_lock);
	}
}

static uint64_t
milliseconds(uint64_t abs)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_MSEC;
}

static int
bcl_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static char text[800];          /* (under the lock) */
	size_t at;
	int error;

	lck_mtx_lock(&bcl_lock);
	account();
	at = (size_t)snprintf(text, sizeof(text), "%s: levels %#x held (cores %#x, GPU -%u); held %llu %llu %llu ms; %u interrupts%s, "
	    "%u failed transfers", running && watching ? "on" : "off", held, held_cores, held_gpu, milliseconds(held_for[0]),
	    milliseconds(held_for[1]), milliseconds(held_for[2]), interrupts, hakios_spmi_interrupts() ? "" : " (not served: polled)",
	    failed);
	for (unsigned i = 0; i < HAKIOS_BCL_MONITORS && at < sizeof(text); i++) {
		const struct monitor *m = &monitors[i];
		uint32_t mv;
		int32_t ma;

		if (m->write == 0) {
			continue;
		}
		readings(m, &mv, &ma);
		at += (size_t)snprintf(text + at, sizeof(text) - at, "; slave %u: %u mV, trips %u %u %u mV", m->id >> 8, mv,
		    bcl_mv(m->trips[0]), bcl_compare_mv(m->trips[1]), bcl_compare_mv(m->trips[2]));
		if (m->current && at < sizeof(text)) {
			at += (size_t)snprintf(text + at, sizeof(text) - at, ", %d mA, trips %d %d mA", ma, bcl_ma(m->trips[3]),
			    bcl_ma(m->trips[4]));
		}
		if (at < sizeof(text)) {
			at += (size_t)snprintf(text + at, sizeof(text) - at, ", tripped %u %u %u, at worst %u mV %d mA", m->count[0],
			    m->count[1], m->count[2], m->least_mv, m->most_ma);
		}
	}
	error = SYSCTL_OUT(req, text, strlen(text) + 1);
	lck_mtx_unlock(&bcl_lock);
	return error;
}

static int
bcl_test_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)held_test, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value < 0 || value > (int)BCL_ALL_LEVELS || !running) {
		return EINVAL;
	}
	lck_mtx_lock(&bcl_lock);
	held_test = (uint32_t)value;
	apply();
	lck_mtx_unlock(&bcl_lock);
	return 0;
}

static int
bcl_on_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = running && watching, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if ((value != 0 && value != 1) || !running || leaving) {
		return EINVAL;
	}
	if ((uint32_t)value == watching) {
		return 0;
	}
	lck_mtx_lock(&bcl_lock);
	for (unsigned i = 0; i < HAKIOS_BCL_MONITORS; i++) {
		if (monitors[i].write == 0) {
			continue;
		}
		if (value) {
			monitor_set(&monitors[i]);
		} else {
			monitor_reset(&monitors[i]);
			monitors[i].held = 0;
		}
	}
	watching = (uint32_t)value;
	trip_ma = 0;
	apply();
	lck_mtx_unlock(&bcl_lock);
	__atomic_store_n(&rang, 1, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&rang);          /* (a level under way already is found by a look) */
	return 0;
}

static int
bcl_trip_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)trip_ma, error = sysctl_handle_int(oidp, &value, 0, req);
	const uint32_t usual = hakios_board() != NULL ? hakios_board()->bcl.current_ma[0] : 0;
	struct monitor *m = &monitors[0];

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value < 0 || (uint32_t)value > usual || m->write == 0 || !watching || leaving) {
		return EINVAL;
	}
	lck_mtx_lock(&bcl_lock);
	if (monitor_write(m, BCL_CURRENT_TRIPS, bcl_ma_code(value != 0 ? (uint32_t)value : usual)) != NULL ||
	    monitor_read(m, BCL_TRIPS, m->trips, sizeof(m->trips)) != NULL) {
		error = EIO;
	} else {
		trip_ma = (uint32_t)value;
	}
	lck_mtx_unlock(&bcl_lock);
	return error;
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, bcl, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, bcl_sysctl, "A",
    "the battery's current limiter: what is held back now, each monitor's readings and trips, how often each level tripped");
SYSCTL_PROC(_kern_hakios, OID_AUTO, bcl_on, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, bcl_on_sysctl, "I",
    "1: the battery's current limiter watches; 0: the PMICs' monitors as they were found, nothing held");
SYSCTL_PROC(_kern_hakios, OID_AUTO, bcl_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, bcl_test_sysctl, "I",
    "levels of the battery's current limiter to hold as if they had tripped, a bit each (0 to 7)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, bcl_trip_ma, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, bcl_trip_sysctl, "I",
    "the battery's current at which the limiter's level 0 trips, in mA, to test it: at most the board's; 0 the board's");

void
hakios_bcl_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on = 1;
	thread_t thread;

	/* On by default on a board that lists "bcl-pmic5": cores and the GPU held back while the battery is near its limit. bcl=0: off. */
	PE_parse_boot_argn("bcl", &on, sizeof(on));
	if (!hakios_board_has(HAKIOS_HAS_BCL_PMIC5) || on == 0) {
		return;
	}
	if (board->spmi.core == 0 || board->spmi.channels == 0 || board->bcl.monitors[0] == 0) {
		say("bcl: off: no spmi { } with channels in the SoC file, or no bcl { } in the board file\n");
		return;
	}
	if (kernel_thread_start(bcl_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
