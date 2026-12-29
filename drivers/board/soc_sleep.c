/*
 * SoC sleep and active power management for boards listing "soc-sleep" (SM8450):
 *   - APSS DRV (DRV 2) RPMh BCM vote keeper and DDR/LLCC floor following CPU clocks
 *   - Sleep/wake TCS sets 3 and 5 (dropping CPU active-only votes in cluster sleep, and USB's but while a host has the link)
 *   - HLOS ARC sleep & CX/MMCX collapse in TCS sets 4 and 6 (xo.lvl, mmcx.lvl, cx.lvl)
 *   - AOP sleep statistics (aosd, cxsd), DDR statistics, CX vote monitor, and 30 s power log
 *
 * All hardware base addresses come from hakios_board() (board/board.h). Drivers outside
 * here connect through weak-compatible APIs declared in <sys/board/input.h>.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <stdarg.h>

#include "kernel.h"
#include "board.h"
#include "cmd_db.h"
#include "gcc8450.h"
#include "log.h"
#include "mmio.h"
#include "rpmh.h"
#include "smem.h"
#include <vm/memory_types.h>        /* (VM_WIMG_WCOMB: the shared memory mapped as adsp.c and mpss.c map it) */

static inline void
ss_barrier(void)
{
#if defined(HAKIOS_MMIO_TEST)
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#else
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
}

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())
#define tell say

#define BCM_COMMIT              (1u << 30)
#define BCM_VALID               (1u << 29)
#define BCM_VOTE(x, y)          (BCM_COMMIT | BCM_VALID | ((uint32_t)(x) & 0x3fffu) << 14 | ((uint32_t)(y) & 0x3fffu))
#define BCM_ACV_APPS            8u

#define KEEP_BCMS               16
#define KEEP_CLIENTS            HAKIOS_RPMH_CLIENTS
#define KEEP_SLEEP_TCS          3u
#define KEEP_WAKE_TCS           5u
/* clients whose votes the sleep set leaves out. Bluetooth's QUP core vote: a QUP BCM's vote runs the core clocks of all
 * three QUP wrappers, and held through a system sleep it kept wrapper 0's running at every sleep set's ask, so CX never
 * collapsed (power rounds 12-13); Linux drops it with the UART's runtime suspend, which a system sleep always follows */
#define KEEP_ACTIVE_ONLY        ((1u << HAKIOS_RPMH_CPU) | (1u << HAKIOS_RPMH_USB) | (1u << HAKIOS_RPMH_BT))
#define KEEP_ALL                ((1u << KEEP_CLIENTS) - 1u)

#define ARC_SLEEP_TCS           4u
#define ARC_WAKE_TCS            6u
#define ARC_MAX                 8u
#define ARC_GATES               16u

#define RSC_TCS_COUNT           8u
#define RSC_CMDS                16u
#define RSC_STRIDE              0x2a0u
#define SET_REG(t, reg)         (rsc_base + rsc_tcs_off + RSC_STRIDE * (t) + (reg))

#define GCC_SIZE_8450           0x1f4200UL
#define DISPCC_SIZE             0x10000UL
#define DISPCC_MDSS_INT2_GDSCR  0xb000u

#define SS_WINDOW               0x10000UL
#define SS_RECORDS              3
#define SS_RECORD               32
#define DDR_MAGIC               0xa1157a75u
#define DDR_MAX_MODES           0x14u
#define DDR_DRVS                18u
#define DDR_SIZE                (8u + 16u * DDR_MAX_MODES + 4u * DDR_DRVS)
#define VX_SIZE                 0x400u
#define VX_DRVS                 20u
#define VX_WORDS                ((VX_DRVS + 3u) / 4u)
#define AOP_TICKS_PER_MS        19200ull
#define LOG_SECONDS             30u
#define LOG_SAMPLES             480u
#define LOG_FREQS               12u

extern bool hakios_display_off(void) __attribute__((weak));
extern bool hakios_screen_off(void) __attribute__((weak));
extern bool hakios_ufs_power_down(void) __attribute__((weak));
extern bool hakios_gcc_vote_lock(void) __attribute__((weak));       /* board.c: the GCC's vote words, shared */
extern void hakios_gcc_vote_unlock(bool held) __attribute__((weak));
extern bool hakios_pcie_drv_cx_ready(void) __attribute__((weak));       /* pcie.c */
extern unsigned hakios_pcie_drv_age_ms(void) __attribute__((weak));     /* pcie.c */
extern bool hakios_aop_message(const char *text) __attribute__((weak));
extern bool hakios_battery_get(int *soc, int *present, int *charger) __attribute__((weak));
extern bool hakios_battery_power(int *ma, int *mv, int *charger) __attribute__((weak));
extern int hakios_mmio_try_read32(const volatile void *addr, unsigned *out) __attribute__((weak));
extern void hakios_rpmh_lock(void) __attribute__((weak));
extern void hakios_rpmh_unlock(void) __attribute__((weak));

struct cmd_db_bcm {
	uint32_t unit;
	uint16_t width;
	uint8_t vcd, reserved;
};

static LCK_GRP_DECLARE(soc_sleep_lck_grp, "hakios-soc-sleep");
static LCK_MTX_DECLARE(keep_lock, &soc_sleep_lck_grp);
static LCK_MTX_DECLARE(ss_lock, &soc_sleep_lck_grp);

static vm_offset_t rsc_base;
static uint32_t rsc_tcs_off;

static void
rsc_lock(void)
{
	if (hakios_rpmh_lock != NULL) {
		hakios_rpmh_lock();
	}
}

static void
rsc_unlock(void)
{
	if (hakios_rpmh_unlock != NULL) {
		hakios_rpmh_unlock();
	}
}

static const struct cmd_db_header *
cmd_db_map(uint32_t *size_out)
{
	static const struct cmd_db_header *db;
	static uint32_t db_size;
	const struct hakios_board *board = hakios_board();

	if (db == NULL && board != NULL && board->rpmh.cmd_db != 0 && board->rpmh.cmd_db_size >= sizeof(*db)) {
		db = (const struct cmd_db_header *)ml_io_map_wcomb(board->rpmh.cmd_db, board->rpmh.cmd_db_size);
		db_size = board->rpmh.cmd_db_size;
	}
	if (size_out != NULL) {
		*size_out = db_size;
	}
	return db;
}

static uint32_t
cmd_db_addr(const char *name)
{
	uint32_t db_size = 0;
	const struct cmd_db_header *db = cmd_db_map(&db_size);
	const struct cmd_db_entry *e = db != NULL ? hakios_cmd_db_find(db, db_size, name, CMD_DB_BCM, NULL) : NULL;

	return e != NULL ? e->address : 0;
}

static bool
bcm_aux(const char *name, uint32_t *unit, uint32_t *width)
{
	uint32_t db_size = 0;
	const struct cmd_db_header *db = cmd_db_map(&db_size);
	unsigned slave = 0;
	const struct cmd_db_entry *e;
	const void *data;
	unsigned len = 0;
	struct cmd_db_bcm aux;

	if (db == NULL) {
		return false;
	}
	e = hakios_cmd_db_find(db, db_size, name, CMD_DB_BCM, &slave);
	if (e == NULL) {
		return false;
	}
	data = hakios_cmd_db_data(db, db_size, slave, e, &len);
	if (data == NULL || len < sizeof(aux)) {
		return false;
	}
	memcpy(&aux, data, sizeof(aux));
	*unit = aux.unit;
	*width = aux.width;
	return aux.unit != 0;
}

static uint32_t
rpmh_db_find(const char *name, uint16_t *levels, unsigned *nlevels, unsigned *kind)
{
	uint32_t db_size = 0;
	const struct cmd_db_header *db = cmd_db_map(&db_size);
	unsigned slave = 0;
	const struct cmd_db_entry *e;

	*nlevels = 0;
	*kind = 0;
	if (db == NULL) {
		return 0;
	}
	e = hakios_cmd_db_find(db, db_size, name, CMD_DB_ANY, &slave);
	if (e == NULL) {
		return 0;
	}
	*kind = db->slave[slave].id;
	if (*kind == CMD_DB_ARC) {
		(void)hakios_cmd_db_levels(db, db_size, name, levels, 16, nlevels);
	}
	return e->address;
}

/* ---- APSS DRV BCM vote keeper, sleep/wake TCS 3/5, and DDR/LLCC floor ------------------------- */

static struct {
	char            name[8];
	uint32_t        address, unit, width;
	uint32_t        ab[KEEP_CLIENTS], ib[KEEP_CLIENTS];
	uint32_t        sent;
} keep[KEEP_BCMS];
static unsigned keep_n, keep_writes, keep_failures;
static bool keep_on, keep_sets;
static unsigned keep_sets_n, keep_set_writes;
static uint32_t keep_slept[KEEP_BCMS], keep_woke[KEEP_BCMS];
static uint32_t keep_probe_mhz;
static int keep_drop;

static const struct {
	uint32_t small_khz, big_khz, ddr_mhz, llcc_mhz;
} floor_rows[] = {
	{ 1100000,    1100000,    547,  300 },
	{ 1400000,    1500000,    1017, 466 },
	{ 1800000,    2000000,    1555, 600 },
	{ UINT32_MAX, 2600000,    2092, 806 },
	{ UINT32_MAX, UINT32_MAX, 3196, 1066 },
};
#define FLOOR_OFF_DDR           200u
#define FLOOR_OFF_LLCC          300u

static const struct {
	const char      *bcm;
	unsigned        client;
	uint32_t        ab, ib;
} keep_loader[] = {
	{ "MM0", HAKIOS_RPMH_DISPLAY, 2180, 4255 },
	{ "MM1", HAKIOS_RPMH_DISPLAY, 0, 1 },
	{ "CN0", HAKIOS_RPMH_CPU, 0, 1 },
	{ "SN2", HAKIOS_RPMH_USB, 1265, 1264 },
};
#define KEEP_LOADER             (sizeof(keep_loader) / sizeof(keep_loader[0]))
static int keep_loader_slot[KEEP_LOADER] = { -1, -1, -1, -1 };

static int keep_mc0 = -1, keep_sh0 = -1, keep_acv = -1;
static uint32_t floor_ddr, floor_llcc, floor_changes;
static bool floor_display, floor_display_known, floor_usb, floor_usb_known;
/*
 * USB's votes in the sleep set. They were active-only, and with the screen off a packet from the PC then waited for
 * the next wake that put them back -- the watchdog's, every 5 s: wakes by USB came at 5001, 10001, 25001 ms, a
 * connection took 2.1 to 4.4 s (IOS27-BUGS.md). Linux keeps its usb-ddr and apps-usb paths voted in both sets for as
 * long as the controller is not suspended. So here while a host has configured the link (usb_net.c,
 * hakios_usb_host_link) and the phone draws from it: usb_sleep_vote 1 (the default) keeps the USB path's own
 * vote (SN2), 2 that and the least DDR/LLCC (MC0/SH0 at the screen-off floor, ACV for the APSS), 0 none. Power round 1,
 * two runs: with 1 every packet after a sleep woke it at once (79 to 395 ms answers), as with 2, so 1: DDR free to
 * reach its low-power mode while the phone sleeps on a computer.
 */
static bool usb_host_link, floor_usb_sleep;
static int usb_sleep_vote = 1;
static bool floor_scanout;
/*
 * The screen lit, but nothing sent to it (the panel shows its picture from its own memory: iokit's
 * MiniIOMobileFramebuffer.cpp, fb_on_demand): the display's votes are given up as with the screen off, and so is the part of
 * the lowest row of the processors' floor that is there for the screen. With keep_lock.
 */
static bool display_resting;
static uint32_t display_rests, floor_want_ddr, floor_want_llcc;
static bool pcie_bw_needed;
static int pcie_bw_slot = -1;
static char floor_line[320];
static void floor_describe(void);

SYSCTL_DECL(_kern_hakios);

static int
ddr_floor_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, floor_line, sizeof(floor_line));
	}
	if (keep_on) {
		floor_describe();               /* (the screen's part comes and goes without a line of its own) */
	}
	return SYSCTL_OUT(req, floor_line, strlen(floor_line) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, ddr_floor, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, ddr_floor_sysctl, "A",
    "the processors' DDR/LLCC floor now (MHz, MC0/SH0 votes), its changes, the APSS BCM writes and failures");

static int
keep_slot(const char *name)
{
	char id[8] = { 0 };
	uint32_t address;

	strlcpy(id, name, sizeof(id));
	for (unsigned k = 0; k < keep_n; k++) {
		if (memcmp(keep[k].name, id, sizeof(id)) == 0) {
			return (int)k;
		}
	}
	address = cmd_db_addr(name);
	if (keep_n == KEEP_BCMS || address == 0) {
		return -1;
	}
	memcpy(keep[keep_n].name, id, sizeof(id));
	keep[keep_n].address = address;
	(void)bcm_aux(name, &keep[keep_n].unit, &keep[keep_n].width);
	return (int)keep_n++;
}

static uint32_t
keep_sum(unsigned k, uint32_t clients)
{
	uint32_t ab = 0, ib = 0;
	bool mask = strncmp(keep[k].name, "ACV", 8) == 0;

	for (unsigned c = 0; c < KEEP_CLIENTS; c++) {
		if (!(clients & (1u << c))) {
			continue;
		}
		ab = MIN(ab + keep[k].ab[c], 0x3fffu);
		ib = mask ? (ib | keep[k].ib[c]) : MAX(ib, keep[k].ib[c]);
	}
	return (ab == 0 && ib == 0) ? BCM_COMMIT : BCM_VOTE(ab, MIN(ib, 0x3fffu));
}

static uint32_t
keep_mhz(int k, uint32_t mhz)
{
	uint64_t vote;

	if (k < 0 || keep[k].unit == 0) {
		return 0;
	}
	vote = ((uint64_t)mhz * keep[k].width * 1000000ull + keep[k].unit - 1ull) / keep[k].unit;
	return (uint32_t)MIN(vote, 0x3fffu);
}

static uint32_t
keep_sleep_cmd(unsigned k)
{
	if (keep[k].sent == 0) {
		return 0;
	}
	if (keep_probe_mhz != 0 && (int)k == keep_mc0) {
		return BCM_VOTE(0, keep_mhz((int)k, keep_probe_mhz));
	}
	return keep_sum(k, KEEP_ALL & ~(floor_usb_sleep ? (1u << HAKIOS_RPMH_CPU) : KEEP_ACTIVE_ONLY) & ~(uint32_t)keep_drop);
}

static void
keep_sets_write(void)
{
	uint32_t address[KEEP_BCMS], sleep[KEEP_BCMS], wake[KEEP_BCMS];
	unsigned n = 0;
	bool same = true;

	if (!keep_sets || rsc_base == 0) {
		return;
	}
	for (unsigned k = 0; k < keep_n; k++) {
		uint32_t s = keep_sleep_cmd(k);

		same = same && keep_slept[k] == s && keep_woke[k] == keep[k].sent;
		if (keep[k].sent == 0) {
			continue;
		}
		address[n] = keep[k].address;
		sleep[n] = s;
		wake[n++] = keep[k].sent;
	}
	if (same && n == keep_sets_n) {
		return;
	}
	rsc_lock();
	for (unsigned t = KEEP_SLEEP_TCS; t <= KEEP_WAKE_TCS; t += KEEP_WAKE_TCS - KEEP_SLEEP_TCS) {
		wr(SET_REG(t, 0x1cu), 0);
		for (unsigned i = 0; i < n; i++) {
			wr(SET_REG(t, 0x30u + 20u * i), 0x10008u | 0x100u);
			wr(SET_REG(t, 0x34u + 20u * i), address[i]);
			wr(SET_REG(t, 0x38u + 20u * i), t == KEEP_SLEEP_TCS ? sleep[i] : wake[i]);
		}
		wr(SET_REG(t, 0x1cu), n ? (1u << n) - 1u : 0);
	}
	rsc_unlock();
	for (unsigned k = 0; k < keep_n; k++) {
		keep_slept[k] = keep_sleep_cmd(k);
		keep_woke[k] = keep[k].sent;
	}
	keep_sets_n = n;
	keep_set_writes++;
}

static bool
keep_flush_active(void)
{
	uint32_t address[KEEP_BCMS], data[KEEP_BCMS];
	unsigned n = 0, which[KEEP_BCMS];
	const char *problem;

	for (unsigned k = 0; k < keep_n; k++) {
		uint32_t command = keep_sum(k, KEEP_ALL);

		if (command != keep[k].sent) {
			address[n] = keep[k].address;
			data[n] = command;
			which[n++] = k;
		}
	}
	if (n == 0) {
		return true;
	}
	rsc_lock();
	problem = hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, address, data, n);
	rsc_unlock();
	keep_writes++;
	if (problem != NULL) {
		keep_failures++;
		return false;
	}
	for (unsigned i = 0; i < n; i++) {
		keep[which[i]].sent = data[i];
	}
	return true;
}

static bool
keep_flush(void)
{
	bool done = keep_flush_active();

	keep_sets_write();
	return done;
}

static void
floor_describe(void)
{
	snprintf(floor_line, sizeof(floor_line),
	    "ddr %u MHz (MC0 %u) llcc %u MHz (SH0 %u) changes %u writes %u failed %u%s sets %s %u/%u display %s probe %u usb %s%s drop %#x, screen's memory %s (given up %u times)",
	    floor_ddr, keep_mhz(keep_mc0, floor_ddr), floor_llcc, keep_mhz(keep_sh0, floor_llcc), floor_changes,
	    keep_writes, keep_failures, keep_on ? "" : " (off)", keep_sets ? "on" : "off", keep_sets_n, keep_set_writes,
	    floor_display ? "on" : "off", keep_probe_mhz, floor_usb ? "in" : "out",
	    floor_usb_sleep ? (usb_sleep_vote >= 2 ? " (asleep too, with ddr)" : " (asleep too)") : "", keep_drop, display_resting ? "resting" : "in use", display_rests);
}

static void
keep_loader_set(unsigned client, bool on)
{
	for (unsigned i = 0; i < KEEP_LOADER; i++) {
		int k = keep_loader_slot[i];

		if (k >= 0 && keep_loader[i].client == client) {
			keep[k].ab[client] = on ? keep_loader[i].ab : 0;
			keep[k].ib[client] = on ? keep_loader[i].ib : 0;
		}
	}
}

bool
hakios_rpmh_bw(enum hakios_rpmh_client client, const char *bcm, uint32_t vote_a, uint32_t vote_b)
{
	bool done = false;
	int k;

	if (client >= KEEP_CLIENTS || rsc_base == 0 || bcm == NULL) {
		return false;
	}
	lck_mtx_lock(&keep_lock);
	if ((k = keep_slot(bcm)) >= 0) {
		keep[k].ab[client] = vote_a;
		keep[k].ib[client] = vote_b;
		done = keep_flush();
	}
	lck_mtx_unlock(&keep_lock);
	return done;
}

/* The display's votes, on or given up: with keep_lock. */
static void
floor_display_votes(bool on)
{
	if (keep_mc0 >= 0) {
		keep[keep_mc0].ib[HAKIOS_RPMH_DISPLAY] = on ? keep_mhz(keep_mc0, floor_rows[0].ddr_mhz) : 0;
	}
	if (keep_sh0 >= 0) {
		keep[keep_sh0].ib[HAKIOS_RPMH_DISPLAY] = on ? keep_mhz(keep_sh0, floor_rows[0].llcc_mhz) : 0;
	}
	if (keep_acv >= 0) {
		keep[keep_acv].ib[HAKIOS_RPMH_DISPLAY] = on ? BCM_ACV_APPS : 0;
	}
	keep_loader_set(HAKIOS_RPMH_DISPLAY, on);
	floor_display = on;
	floor_display_known = true;
}

static void
floor_display_set(bool on)
{
	if (!keep_on) {
		return;
	}
	lck_mtx_lock(&keep_lock);
	on = on && !display_resting;
	if (floor_display_known && on == floor_display) {
		lck_mtx_unlock(&keep_lock);
		return;
	}
	floor_display_votes(on);
	(void)keep_flush();
	lck_mtx_unlock(&keep_lock);
	floor_describe();
}

/* The floor asked for (floor_want_*), as votes: with keep_lock. */
static void
floor_votes(void)
{
	const bool least = display_resting && floor_want_ddr == floor_rows[0].ddr_mhz;
	const uint32_t ddr_mhz = least ? FLOOR_OFF_DDR : floor_want_ddr, llcc_mhz = least ? FLOOR_OFF_LLCC : floor_want_llcc;

	if (keep_mc0 >= 0) {
		keep[keep_mc0].ab[HAKIOS_RPMH_CPU] = 0;
		keep[keep_mc0].ib[HAKIOS_RPMH_CPU] = keep_mhz(keep_mc0, ddr_mhz);
	}
	if (keep_sh0 >= 0) {
		keep[keep_sh0].ab[HAKIOS_RPMH_CPU] = 0;
		keep[keep_sh0].ib[HAKIOS_RPMH_CPU] = keep_mhz(keep_sh0, llcc_mhz);
	}
	floor_ddr = ddr_mhz;
	floor_llcc = llcc_mhz;
}

/*
 * Nothing is sent to the lit screen any more (true), or it is about to be again (false: the votes are back when this
 * returns). May wait. False: there is no floor to give up (ddr_floor=0), or the votes were not sent.
 */
bool
hakios_display_rests(bool resting)
{
	bool done = true;

	if (!keep_on) {
		return false;
	}
	lck_mtx_lock(&keep_lock);
	if (resting != display_resting) {
		display_resting = resting;
		display_rests += resting;
		floor_display_votes(!resting);
		floor_votes();
		done = keep_flush();
	}
	lck_mtx_unlock(&keep_lock);
	return done;
}

/* At the run's end and on a panic's way out (one processor, no locks), before the last frames are sent. */
void
hakios_display_rests_leaving(void)
{
	uint32_t a[4], v[4];
	unsigned n = 0;

	if (!keep_on || !display_resting || rsc_base == 0 || keep_mc0 < 0 || keep_sh0 < 0) {
		return;
	}
	a[n] = keep[keep_mc0].address;
	v[n++] = BCM_VOTE(0, keep_mhz(keep_mc0, floor_rows[0].ddr_mhz));
	a[n] = keep[keep_sh0].address;
	v[n++] = BCM_VOTE(0, keep_mhz(keep_sh0, floor_rows[0].llcc_mhz));
	for (unsigned i = 0; i < KEEP_LOADER && n < 4; i++) {
		if (keep_loader_slot[i] >= 0 && keep_loader[i].client == HAKIOS_RPMH_DISPLAY) {
			a[n] = keep[keep_loader_slot[i]].address;
			v[n++] = BCM_VOTE(keep_loader[i].ab, keep_loader[i].ib);
		}
	}
	display_resting = false;
	(void)hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, a, v, n);
}

static void mm_display_set(bool on);

void
hakios_display_bandwidth(bool needed)
{
	bool screen_off = hakios_screen_off != NULL && hakios_screen_off();

	__atomic_store_n(&floor_scanout, needed, __ATOMIC_RELEASE);
	floor_display_set(needed || !screen_off);
	if (needed) {
		mm_display_set(true);
	} else if (hakios_display_off != NULL && hakios_display_off()) {
		mm_display_set(false);
	}
}

static void
floor_usb_set(void)
{
	int soc = -1, present = 0, charger = 1, vote;
	bool in;

	if (hakios_battery_get != NULL) {
		(void)hakios_battery_get(&soc, &present, &charger);
	}
	in = charger != 0;
	vote = in && __atomic_load_n(&usb_host_link, __ATOMIC_ACQUIRE) ? usb_sleep_vote : 0;
	if (!keep_on || (floor_usb_known && in == floor_usb && (vote != 0) == floor_usb_sleep &&
	    (vote == 0 || keep_mc0 < 0 || (keep[keep_mc0].ib[HAKIOS_RPMH_USB] != 0) == (vote >= 2)))) {
		return;
	}
	lck_mtx_lock(&keep_lock);
	keep_loader_set(HAKIOS_RPMH_USB, in);
	if (keep_mc0 >= 0) {
		keep[keep_mc0].ib[HAKIOS_RPMH_USB] = vote >= 2 ? keep_mhz(keep_mc0, FLOOR_OFF_DDR) : 0;
	}
	if (keep_sh0 >= 0) {
		keep[keep_sh0].ib[HAKIOS_RPMH_USB] = vote >= 2 ? keep_mhz(keep_sh0, FLOOR_OFF_LLCC) : 0;
	}
	if (keep_acv >= 0) {
		keep[keep_acv].ib[HAKIOS_RPMH_USB] = vote >= 2 ? BCM_ACV_APPS : 0;
	}
	floor_usb_sleep = vote != 0;
	(void)keep_flush();
	lck_mtx_unlock(&keep_lock);
	floor_usb = in;
	floor_usb_known = true;
	floor_describe();
}

/* usb_net.c: a host configured the link (SET_CONFIGURATION 1), or it is gone (reset, disconnect, unconfigured).
 * From usb_net's thread; the votes follow at once, or at the processors' next look when interrupts are off. */
void hakios_usb_host_link(bool up);

void
hakios_usb_host_link(bool up)
{
	if (__atomic_exchange_n(&usb_host_link, up, __ATOMIC_ACQ_REL) != up && ml_get_interrupts_enabled()) {
		floor_usb_set();
	}
}

static int
sysctl_usb_sleep_vote SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = usb_sleep_vote, changed = 0, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error != 0 || !changed) {
		return error;
	}
	usb_sleep_vote = MAX(0, MIN(value, 2));
	floor_usb_set();
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_sleep_vote, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_usb_sleep_vote, "I", "USB's votes while the processors sleep and a host has the link: 2 its path and the least DDR, 1 its path, 0 none (boot-arg usb_sleep_vote)");

static bool
floor_pcie_set(void)
{
	bool ok = false, on;

	if (!keep_on) {
		return !__atomic_load_n(&pcie_bw_needed, __ATOMIC_ACQUIRE);
	}
	lck_mtx_lock(&keep_lock);
	on = __atomic_load_n(&pcie_bw_needed, __ATOMIC_ACQUIRE);
	if (on && pcie_bw_slot < 0) {
		pcie_bw_slot = keep_slot("SN0");
	}
	if (pcie_bw_slot >= 0) {
		keep[pcie_bw_slot].ab[HAKIOS_RPMH_PCIE] = on ? 1 : 0;
		keep[pcie_bw_slot].ib[HAKIOS_RPMH_PCIE] = on ? 1 : 0;
		ok = keep_flush();
	} else {
		ok = !on;
	}
	lck_mtx_unlock(&keep_lock);
	return ok;
}

bool
hakios_pcie_bandwidth(bool needed)
{
	__atomic_store_n(&pcie_bw_needed, needed, __ATOMIC_RELEASE);
	return !needed || floor_pcie_set();
}

static void
floor_set(uint32_t ddr_mhz, uint32_t llcc_mhz)
{
	if (!keep_on || (ddr_mhz == floor_want_ddr && llcc_mhz == floor_want_llcc)) {
		return;                 /* (one thread asks: the processors' speed) */
	}
	lck_mtx_lock(&keep_lock);
	floor_want_ddr = ddr_mhz;
	floor_want_llcc = llcc_mhz;
	floor_votes();
	(void)keep_flush();
	lck_mtx_unlock(&keep_lock);
	floor_changes++;
	floor_describe();
}

static int
sysctl_rpmh_sleep_drop SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = keep_drop, changed = 0, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error != 0 || !changed) {
		return error;
	}
	lck_mtx_lock(&keep_lock);
	keep_drop = value & (int)KEEP_ALL;
	keep_sets_write();
	lck_mtx_unlock(&keep_lock);
	floor_describe();
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rpmh_sleep_drop, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_rpmh_sleep_drop, "I", "diag: a bit per client (sys/board/input.h HAKIOS_RPMH_*) left out of the APSS sleep set");

void
hakios_soc_sleep_follow(const uint32_t *khz, uint32_t groups)
{
	uint32_t k0 = groups > 0 ? khz[0] : 0;
	uint32_t k1 = groups > 1 ? khz[1] : 0;
	uint32_t k2 = groups > 2 ? khz[2] : 0;
	uint32_t big = MAX(k1, k2);
	bool screen_off = hakios_screen_off != NULL && hakios_screen_off();
	unsigned r = 0;

	if (!keep_on) {
		return;
	}
	floor_display_set(!screen_off || __atomic_load_n(&floor_scanout, __ATOMIC_ACQUIRE));
	floor_usb_set();
	(void)floor_pcie_set();
	while (r < sizeof(floor_rows) / sizeof(floor_rows[0]) - 1u &&
	    (k0 > floor_rows[r].small_khz || big > floor_rows[r].big_khz)) {
		r++;
	}
	if (r == 0 && screen_off) {
		floor_set(FLOOR_OFF_DDR, FLOOR_OFF_LLCC);
	} else {
		floor_set(floor_rows[r].ddr_mhz, floor_rows[r].llcc_mhz);
	}
}

/* ---- HLOS ARC sleep & CX/MMCX collapse in TCS sets 4 and 6 ------------------------------------- */

static const struct {
	uint32_t offset;
	const char *name;
} gcc8450_gdscs[] = {
	{ 0x7b004, "pcie_0_gdsc" },
	{ 0x9d004, "pcie_1_gdsc" },
	{ 0x87004, "ufs_phy_gdsc" },
	{ 0x49004, "usb30_prim_gdsc" },
};
static const uint32_t arc_collapse_gdsc[] = { 0x49004, 0x7b004, 0x9d004, 0x87004 };
#define ARC_PCIE0_GDSC          0x7b004u
#define ARC_PCIE0_PIPE_CLK      0x7b03cu        /* gcc_pcie_0_pipe_clk's branch */
#define ARC_PCIE0_AXI_CLK       0x7b028u        /* gcc_pcie_0_mstr_axi_clk's */
#define ARC_COLLAPSE_GDSCS      (sizeof(arc_collapse_gdsc) / sizeof(arc_collapse_gdsc[0]))

static vm_offset_t arc_gcc, arc_dispcc, arc_camcc, arc_videocc[2];
static uint32_t arc_camcc_off, arc_videocc_off[2];
static bool arc_mm_readable;

static struct {
	char name[12];
	uint32_t address, sleep, wake;
	bool sleep_only;
} arc[ARC_MAX];
static uint32_t arc_n, arc_mask, arc_wake_mask, arc_live, arc_gate[ARC_GATES], arc_gates;
static bool arc_ready;
static struct {
	uint64_t asks, armed, screen, usb, pcie, changes, gate[ARC_GATES];
	uint64_t collapse, collapse_gdsc, collapse_raised, ufs_off, gdsc_held[4], display_held, mmcx_held;
	uint64_t pcie0_retained, pcie0_dsp_clock;
} arc_count;
static uint32_t arc_cx = UINT32_MAX, arc_mmcx = UINT32_MAX, arc_collapse_on;
static uint32_t arc_sleep_cfg[ARC_MAX], arc_floor[ARC_MAX];
static char arc_text[4096];

/*
 * MMCX and MXC, the multimedia rails, voted for whoever needs them, as Linux's rpmhpd votes them for the
 * power domains of the display, camera and video clock controllers (required-opps) and sends 0 once no
 * driver needs them: stock Android leaves both off with the screen off. The display claims them at the
 * boot loader's levels (what its clocks were set up for; read once) from the boot until it is powered
 * down (hakios_display_bandwidth(false): its GDSCs collapsed, its PLLs off) and again before it comes
 * back; a camera or video client claims NOM or more (hakios_cam_power_vote()). The vote is the larger
 * claim. The three clock controllers' registers are in MMCX's power domain: with MMCX at 0 nothing
 * reads them (mm_regs_powered()).
 */
enum { MM_MMCX, MM_MXC, MM_RAILS };
static const char *const mm_names[MM_RAILS] = { "mmcx.lvl", "mxc.lvl" };
static struct {
	uint32_t address, display, camera, sent;
} mm[MM_RAILS];
static bool mm_ready, mm_failed, mm_display = true;
static uint64_t mm_drops, mm_raises;

static bool
safe_rd32(vm_offset_t addr, uint32_t *out)
{
	unsigned v = 0;

	if (addr == 0) {
		return false;
	}
	if (hakios_mmio_try_read32 != NULL) {
		if (hakios_mmio_try_read32((const volatile void *)addr, &v) != 0) {
			return false;
		}
		*out = v;
		return true;
	}
#ifdef HAKIOS_MMIO_TEST
	*out = rd(addr);
	return true;
#else
	return false;
#endif
}

static bool mm_regs_powered(void);

static bool
arc_mm_off(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t bits = 0;

	if (!arc_mm_readable || hakios_display_off == NULL || !hakios_display_off()) {
		return false;
	}
	if (!mm_regs_powered()) {
		return true;            /* (nobody claims MMCX: the display, camera and video blocks are all off) */
	}
	if (arc_dispcc != 0 && board != NULL && board->clocks.dispcc_mdss_gdscr != 0) {
		bits |= rd(arc_dispcc + board->clocks.dispcc_mdss_gdscr);
		if (board->clocks.dispcc_mdss_gdscr == 0x9000u) {
			bits |= rd(arc_dispcc + DISPCC_MDSS_INT2_GDSCR);
		}
	}
	if (arc_camcc != 0) {
		bits |= rd(arc_camcc + arc_camcc_off);
	}
	for (unsigned i = 0; i < 2; i++) {
		if (arc_videocc[i] != 0) {
			bits |= rd(arc_videocc[i] + arc_videocc_off[i]);
		}
	}
	return (bits & (1u << 31)) == 0;
}

static bool
rpmh_read(uint32_t address, uint32_t *value, uint32_t *status)
{
	struct hakios_rpmh_layout l = RSC_MAJOR(rd(rsc_base + RSC_DRV_ID)) >= 3 ? RPMH_LAYOUT_V3 : RPMH_LAYOUT_V2;
	uint32_t irq_enable = rd(SET_REG(0, 0x00u));
	bool done = false;

	*value = 0;
	*status = 0;
	for (int i = 0; rd(SET_REG(0, l.status)) == 0; i++) {
		if (i > 2000) {
			return false;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	wr(SET_REG(0, l.control), rd(SET_REG(0, l.control)) & ~(1u << 24));
	wr(SET_REG(0, l.control), rd(SET_REG(0, l.control)) & ~(1u << 16));
	wr(SET_REG(0, 0x08u), 1u);
	wr(SET_REG(0, l.msgid), 8u | 0x100u);
	wr(SET_REG(0, l.msgid + 4u), address);
	wr(SET_REG(0, l.msgid + 8u), 0);
	wr(SET_REG(0, l.msgid + 0x10u), 0);
	wr(SET_REG(0, l.wait), 1u);
	wr(SET_REG(0, l.cmd_enable), 1u);
	wr(SET_REG(0, 0x00u), irq_enable | 1u);
	wr(SET_REG(0, l.control), 1u << 16);
	wr(SET_REG(0, l.control), (1u << 16) | (1u << 24));
	for (int i = 0; i < 200 && !done; i++) {
		done = (rd(SET_REG(0, 0x04u)) & 1u) != 0;
		if (!done) {
			delay_for_interval(100, NSEC_PER_USEC);
		}
	}
	*status = rd(SET_REG(0, l.msgid + 0x0cu));
	*value = rd(SET_REG(0, l.msgid + 0x10u));
	wr(SET_REG(0, l.control), rd(SET_REG(0, l.control)) & ~(1u << 24));
	wr(SET_REG(0, l.control), rd(SET_REG(0, l.control)) & ~(1u << 16));
	wr(SET_REG(0, l.cmd_enable), 0);
	wr(SET_REG(0, l.wait), 0);
	wr(SET_REG(0, 0x08u), 1u);
	wr(SET_REG(0, 0x00u), irq_enable);
	return done && (*status & 0x10100u) == 0x10100u;
}

static const char *const rpmh_vote_names[] = {
	"cx.lvl", "mx.lvl", "mxc.lvl", "mmcx.lvl", "ebi.lvl", "gfx.lvl", "lcx.lvl", "lmx.lvl", "mss.lvl", "nsp.lvl",
	"xo.lvl", "qphy.lvl", "lnbclka1", "lnbclka2", "lnbclka3", "rfclka1", "rfclka2", "rfclka3", "rfclka4", "rfclka5",
	"rfclkd1", "rfclkd2", "rfclkd3", "rfclkd4", "clka1", "clka2", "clka3", "clka4", "clka5",
};

static int
rpmh_votes_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	static char text[4096];
	int at = 0;

	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, text, sizeof(text));
	}
	if (rsc_base == 0) {
		return ENODEV;
	}
	at += snprintf(text + at, sizeof(text) - (size_t)at,
	    "this DRV's (APSS, 2) votes read back through TCS 0 (VRM clocks: +4, enable):\n");
	for (unsigned i = 0; i < sizeof(rpmh_vote_names) / sizeof(rpmh_vote_names[0]) && at < (int)sizeof(text) - 200; i++) {
		uint16_t levels[16];
		unsigned n, kind = 0;
		uint32_t address = rpmh_db_find(rpmh_vote_names[i], levels, &n, &kind), value, status;
		bool ok;

		if (address == 0) {
			at += snprintf(text + at, sizeof(text) - (size_t)at, "%s: not in cmd-db\n", rpmh_vote_names[i]);
			continue;
		}
		if (kind == CMD_DB_VRM) {
			address += 4u;
		}
		rsc_lock();
		ok = rpmh_read(address, &value, &status);
		rsc_unlock();
		at += snprintf(text + at, sizeof(text) - (size_t)at, "%s %#x (kind %u): %s %#x status %#x",
		    rpmh_vote_names[i], address, kind, ok ? "vote" : "NO ANSWER, read", value, status);
		for (unsigned l = 0; l < n && at < (int)sizeof(text) - 20; l++) {
			at += snprintf(text + at, sizeof(text) - (size_t)at, "%s%u", l ? " " : "; levels ", levels[l]);
		}
		at += snprintf(text + at, sizeof(text) - (size_t)at, "\n");
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rpmh_votes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, rpmh_votes_sysctl, "A",
    "diag: this DRV's ARC and RPMh clock votes read back from RPMh, and each ARC's levels");

/*
 * kern.hakios.rpmh_vrm_votes: this DRV's own vote on each PMIC rail RPMh manages (the stock device tree's
 * rpmh-regulator resources), read back: voltage, enable, mode. A rail on in the PMIC that no driver here
 * votes for, with our vote on, is the boot loader's vote left standing; with ours off, another subsystem's.
 * Over sweetd's 4 KB: read it with the phone's own sysctl.
 */
static const char *const rpmh_vrm_names[] = {
	"smpb10", "smpb11", "smpb12", "ldob1", "ldob2", "ldob3", "ldob5", "ldob6", "ldob7", "ldob9",
	"smpc1", "smpc10", "ldoc1", "ldoc2", "ldoc3", "ldoc4", "ldoc5", "ldoc6", "ldoc7", "ldoc8", "ldoc9",
	"ldoc10", "ldoc11", "ldoc12", "ldoc13", "bobc1", "ldod1", "smpe1", "smpe2", "smpe3", "ldoe1", "ldoe2",
	"ldoe3", "ldoe4", "ldoe5", "ldoe6", "ldoe7", "ldof1", "ldof2", "ldof4", "ldof5", "ldof6", "smph3", "ldoh2",
	"ldoh3", "ldoh4",
};

static int
rpmh_vrm_votes_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	static char text[6144];
	int at = 0;

	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, text, sizeof(text));
	}
	if (rsc_base == 0) {
		return ENODEV;
	}
	at += snprintf(text + at, sizeof(text) - (size_t)at, "this DRV's (APSS) votes on the PMIC rails, read back: mV, enable, mode\n");
	for (unsigned i = 0; i < sizeof(rpmh_vrm_names) / sizeof(rpmh_vrm_names[0]) && at < (int)sizeof(text) - 100; i++) {
		uint16_t levels[16];
		unsigned n = 0, kind = 0;
		uint32_t address = rpmh_db_find(rpmh_vrm_names[i], levels, &n, &kind), mv = 0, en = 0, mode = 0, status = 0;
		bool ok;

		if (address == 0 || kind != CMD_DB_VRM) {
			at += snprintf(text + at, sizeof(text) - (size_t)at, "%s: not a VRM in cmd-db\n", rpmh_vrm_names[i]);
			continue;
		}
		rsc_lock();
		ok = rpmh_read(address, &mv, &status) && rpmh_read(address + 4u, &en, &status) &&
		    rpmh_read(address + 8u, &mode, &status);
		rsc_unlock();
		at += snprintf(text + at, sizeof(text) - (size_t)at, "%-7s %#x: %s%u mV enable %u mode %u\n", rpmh_vrm_names[i],
		    address, ok ? "" : "(NO ANSWER) ", mv & 0x1fffu, en & 1u, mode & 7u);
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rpmh_vrm_votes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    rpmh_vrm_votes_sysctl, "A", "diag: this DRV's votes on the PMIC rails RPMh manages, read back (mV, enable, mode)");

static bool
gcc_map(void)
{
	const struct hakios_board *board = hakios_board();

	if (arc_gcc == 0 && board != NULL && board->clocks.gcc != 0) {
		arc_gcc = ml_io_map(board->clocks.gcc, GCC_SIZE_8450);
	}
	return arc_gcc != 0;
}

/*
 * The QUP clocks the boot firmware left voted on, given back at the end of the drivers' start, as Linux's clk_disable_unused()
 * does at late init for every clock no driver claimed. Each QUP branch is a voted one (BRANCH_HALT_VOTED): it runs while any
 * of the SoC's masters votes for it, and the application processor's votes are these words. Power round 12: QUP0's core,
 * core 2x and engines 0 and 7 (7 is the debug console's UART) ran with the touch bus's own votes let go, so the sleep set
 * found a running clock (ARC_DEFAULT_GATES) at every ask off the cable and never armed CX collapse. Rounds 8..11, with an
 * older boot image, had found core 2x stopped. Claimed: the bits the board gives the touch bus and Bluetooth; nothing else
 * of ours uses a QUP on these boards. Bits from gcc-sm8450.c: 0x62008 6..17 QUP0 (AHB 6/7, core 8, core 2x 9, engines
 * 10..17), 18..28 QUP1 (core 2x 18, core 19, AHB 20/21, engines 22..28); 0x62010 0..10 QUP2 (core 0, AHB 1/2, core 2x 3,
 * engines 4..10). The other bits of those words (PCIe's, ...) are not touched.
 */
#define GCC_VOTE_QUP01          0x62008u
#define GCC_VOTE_QUP2           0x62010u
#define QUP01_BITS              0x1fffffc0u     /* bits 6..28 */
#define QUP2_BITS               0x000007ffu     /* bits 0..10 */

static char qup_votes_line[200];

static void
qup_claim(uint32_t reg, const uint8_t *bits, unsigned n, uint32_t *claimed01, uint32_t *claimed2)
{
	for (unsigned i = 0; i < n; i++) {
		if (bits[i] < 32 && reg == GCC_VOTE_QUP01) {
			*claimed01 |= 1u << bits[i];
		} else if (bits[i] < 32 && reg == GCC_VOTE_QUP2) {
			*claimed2 |= 1u << bits[i];
		}
	}
}

void hakios_soc_qup_votes_unclaimed(void);
void
hakios_soc_qup_votes_unclaimed(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t claimed01 = 0, claimed2 = 0, found01, found2, freed01, freed2;
	bool held;

	if (!hakios_board_has(HAKIOS_HAS_SOC_SLEEP) || board == NULL || !gcc_map()) {
		return;
	}
	qup_claim(board->touch.vote_register, board->touch.vote, 5, &claimed01, &claimed2);
	qup_claim(board->touch_i2c.vote_register, board->touch_i2c.votes, 5, &claimed01, &claimed2);
	qup_claim(board->bluetooth.vote_register, board->bluetooth.votes, 5, &claimed01, &claimed2);
	held = hakios_gcc_vote_lock != NULL && hakios_gcc_vote_lock();
	found01 = rd(arc_gcc + GCC_VOTE_QUP01);
	found2 = rd(arc_gcc + GCC_VOTE_QUP2);
	freed01 = found01 & QUP01_BITS & ~claimed01;
	freed2 = found2 & QUP2_BITS & ~claimed2;
	if (freed01 != 0) {
		wr(arc_gcc + GCC_VOTE_QUP01, found01 & ~freed01);
	}
	if (freed2 != 0) {
		wr(arc_gcc + GCC_VOTE_QUP2, found2 & ~freed2);
	}
	ss_barrier();
	if (hakios_gcc_vote_unlock != NULL) {
		hakios_gcc_vote_unlock(held);
	}
	snprintf(qup_votes_line, sizeof(qup_votes_line), "QUP votes at the drivers' start: %#x %#x as found, claimed %#x %#x, "
	    "given back %#x %#x", found01, found2, claimed01, claimed2, freed01, freed2);
	tell("rpmh: %s (gcc 0x62008, 0x62010)\n", qup_votes_line);
}

static int
gcc_on_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	static char text[8192];
	const struct hakios_board *board = hakios_board();
	unsigned on = 0, off = 0, unread = 0;
	int at = 0;

	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, text, sizeof(text));
	}
	if (!gcc_map()) {
		return ENODEV;
	}
	if (qup_votes_line[0] != 0) {
		at += snprintf(text + at, sizeof(text) - (size_t)at, "%s\n", qup_votes_line);
	}
	/* (the application processor's vote words now: a voted branch that runs with its bit here clear is another master's) */
	at += snprintf(text + at, sizeof(text) - (size_t)at, "votes now: 0x62000 %#x, 0x62008 %#x, 0x62010 %#x\n",
	    rd(arc_gcc + 0x62000u), rd(arc_gcc + GCC_VOTE_QUP01), rd(arc_gcc + GCC_VOTE_QUP2));
	at += snprintf(text + at, sizeof(text) - (size_t)at, "GCC branches running (halt register bit 31 clear):\n");
	for (unsigned i = 0; i < sizeof(gcc8450_branches) / sizeof(gcc8450_branches[0]); i++) {
		uint32_t v = 0;

		if (!safe_rd32(arc_gcc + gcc8450_branches[i].offset, &v)) {
			unread++;
			continue;
		}
		if (v & (1u << 31)) {
			off++;
			continue;
		}
		on++;
		if (at < (int)sizeof(text) - 100) {
			at += snprintf(text + at, sizeof(text) - (size_t)at, "0x%05x %s %#x\n",
			    gcc8450_branches[i].offset, gcc8450_branches[i].name, v);
		}
	}
	at += snprintf(text + at, sizeof(text) - (size_t)at, "%u running, %u stopped, %u not readable\n", on, off, unread);
	for (unsigned i = 0; i < sizeof(gcc8450_gdscs) / sizeof(gcc8450_gdscs[0]); i++) {
		uint32_t v = rd(arc_gcc + gcc8450_gdscs[i].offset);

		at += snprintf(text + at, sizeof(text) - (size_t)at, "gdsc 0x%05x %s %s (%#x)\n", gcc8450_gdscs[i].offset,
		    gcc8450_gdscs[i].name, (v & (1u << 31)) ? "ON" : "off", v);
	}
	if (!mm_regs_powered()) {
		at += snprintf(text + at, sizeof(text) - (size_t)at, "dispcc, camcc, videocc: not read (MMCX at 0: off)\n");
	} else if (arc_dispcc != 0 && board != NULL && board->clocks.dispcc_mdss_gdscr != 0) {
		uint32_t v = rd(arc_dispcc + board->clocks.dispcc_mdss_gdscr);

		at += snprintf(text + at, sizeof(text) - (size_t)at, "gdsc dispcc %#x mdss_gdsc %s (%#x)\n",
		    board->clocks.dispcc_mdss_gdscr, (v & (1u << 31)) ? "ON" : "off", v);
		if (board->clocks.dispcc_mdss_gdscr == 0x9000u) {
			uint32_t w = rd(arc_dispcc + DISPCC_MDSS_INT2_GDSCR);
			at += snprintf(text + at, sizeof(text) - (size_t)at, "gdsc dispcc 0xb000 mdss_int2_gdsc %s (%#x)\n",
			    (w & (1u << 31)) ? "ON" : "off", w);
		}
	}
	if (arc_mm_readable && mm_regs_powered()) {
		if (arc_camcc != 0) {
			uint32_t c = rd(arc_camcc + arc_camcc_off);
			at += snprintf(text + at, sizeof(text) - (size_t)at, "gdsc camcc %#x titan_top_gdsc %s (%#x)\n",
			    board != NULL ? board->rpmh.camcc_gdsc : 0, (c & (1u << 31)) ? "ON" : "off", c);
		}
		for (unsigned i = 0; i < 2; i++) {
			if (arc_videocc[i] != 0) {
				uint32_t v = rd(arc_videocc[i] + arc_videocc_off[i]);
				at += snprintf(text + at, sizeof(text) - (size_t)at, "gdsc videocc[%u] %#x %s (%#x)\n",
				    i, board != NULL ? board->rpmh.videocc_gdsc[i] : 0, (v & (1u << 31)) ? "ON" : "off", v);
			}
		}
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gcc_on, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, gcc_on_sysctl, "A",
    "diag: the GCC's branch clocks that run now (gcc-sm8450.c's list)");

static void
arc_enable(uint32_t mask)
{
	wr(SET_REG(ARC_SLEEP_TCS, 0x1cu), mask);
	wr(SET_REG(ARC_WAKE_TCS, 0x1cu), mask & arc_wake_mask);
	ss_barrier();
	arc_live = mask;
}

void hakios_rpmh_llcc_down(void);

static bool arc_gate_voted(uint32_t cbcr, bool *held);

void
hakios_rpmh_llcc_down(void)
{
	uint32_t want = arc_mask;

	if (!__atomic_load_n(&arc_ready, __ATOMIC_ACQUIRE) || rsc_base == 0) {
		return;
	}
	arc_count.asks++;
	if (hakios_screen_off == NULL || !hakios_screen_off()) {
		want = 0;
		arc_count.screen++;
	} else if (floor_usb || !floor_usb_known) {
		want = 0;
		arc_count.usb++;
	} else if (__atomic_load_n(&pcie_bw_needed, __ATOMIC_RELAXED)) {
		want = 0;
		arc_count.pcie++;
	} else {
		for (uint32_t g = 0; g < arc_gates; g++) {
			/*
			 * PCIe0's clocks while its link is the audio DSP's (DRV sleep, handed over as pci-msm.c does): the DSP keeps
			 * them and votes for what they need through its own DRV, as on Android, where nothing of APSS's waits for
			 * them -- as PCIe0's power domain below (pcie0_retained). Power round 3: every sleep off the cable whose
			 * first ask found the pipe clock still running (the DSP not yet done with the link) had no AOSS sleep and
			 * no CX collapse at all, though every later ask armed them.
			 */
			if ((arc_gate[g] == ARC_PCIE0_PIPE_CLK || arc_gate[g] == ARC_PCIE0_AXI_CLK) &&
			    hakios_pcie_drv_cx_ready != NULL && hakios_pcie_drv_cx_ready()) {
				if (arc_gcc != 0 && !(rd(arc_gcc + arc_gate[g]) & (1u << 31))) {
					arc_count.pcie0_dsp_clock++;
				}
				continue;
			}
			bool held;

			if (!arc_gate_voted(arc_gate[g], &held)) {
				held = arc_gcc != 0 && !(rd(arc_gcc + arc_gate[g]) & (1u << 31));
			}
			if (held) {
				want = 0;
				arc_count.gate[g]++;
				break;
			}
		}
	}
	if (want != 0 && arc_collapse_on && arc_cx < arc_n) {
		uint32_t v = 0;
		vm_offset_t data_reg = SET_REG(ARC_SLEEP_TCS, 0x38u + 20u * arc_cx);

		if (arc[arc_cx].sleep != arc_sleep_cfg[arc_cx]) {
			v = arc[arc_cx].sleep;
			arc_count.collapse_raised++;
		} else if (arc_mmcx >= arc_n || (mm_ready ? mm[MM_MMCX].camera != 0 : (arc[arc_mmcx].wake == 0 ||
		    arc[arc_mmcx].wake != arc_floor[arc_mmcx] || arc[arc_mmcx].sleep != arc_sleep_cfg[arc_mmcx]))) {
			v = arc[arc_cx].sleep;
			arc_count.mmcx_held++;
		} else {
			if (!arc_mm_off()) {
				v = arc[arc_cx].sleep;
				arc_count.display_held++;
			} else if (hakios_ufs_power_down != NULL && hakios_ufs_power_down()) {
				arc_count.ufs_off++;
			}
			for (uint32_t g = 0; g < ARC_COLLAPSE_GDSCS && v == 0; g++) {
				if (arc_gcc != 0 && (rd(arc_gcc + arc_collapse_gdsc[g]) & (1u << 31))) {
					if (arc_collapse_gdsc[g] == ARC_PCIE0_GDSC &&
					    hakios_pcie_drv_cx_ready != NULL && hakios_pcie_drv_cx_ready()) {
						arc_count.pcie0_retained++;
						continue;
					}
					v = arc[arc_cx].sleep;
					arc_count.collapse_gdsc++;
					arc_count.gdsc_held[g]++;
					break;
				}
			}
		}
		if (v == 0) {
			arc_count.collapse++;
		}
		if (rd(data_reg) != v) {
			wr(data_reg, v);
			ss_barrier();
		}
		if (arc_mmcx < arc_n) {
			vm_offset_t mm_reg = SET_REG(ARC_SLEEP_TCS, 0x38u + 20u * arc_mmcx);
			uint32_t m = v == 0 ? 0 : arc[arc_mmcx].sleep;

			if (rd(mm_reg) != m) {
				wr(mm_reg, m);
				ss_barrier();
			}
		}
	}
	if (want != arc_live) {
		arc_enable(want);
		arc_count.changes++;
	}
	if (want != 0) {
		arc_count.armed++;
	}
}

/*
 * The system's sleep, before it begins (GenericARMPE::sleepKernel(), the radio dozing): PCIe0's link just handed to the
 * audio DSP, which takes it down once it has been idle in L1ss 5 ms (ENABLE_L1SS_SLEEP), its pipe and AXI clocks
 * stopping. Power round 4: every sleep off the cable that began before they stopped (4 of 9) had no AOSS sleep, no DDR
 * low power and no CX collapse at all, the DSP and the modem asleep 93..99 % of it; every one that began after had them
 * (5 of 9). On Android the hand-off is done in the devices' suspend, well before the last processor goes down.
 *
 * And until the DSP has had the link age_ms: the radio, asked to doze, wakes the link once more for some 30 ms, 80 to 960 ms
 * after the hand-off (its firmware done with going to sleep). When that came in a sleep whose SoC was not down yet, the AOSS
 * did not sleep until the system woke, 752 s in one case, with no CX or DDR vote of anyone's; looks and pauses of the
 * processor in between did not free it. 2026-12-27, sleeps begun right at the hand-off: 30 of 36 so; after 300 ms 2 of 4,
 * 600 ms 1 of 6, 1000 ms and more 0 of 14.
 *
 * Waits up to max_ms for the clocks and age_ms more, for a radio woken meanwhile too, which dozes again: the ms it took,
 * -1 not in time (the clocks still running, or a radio that woke again and again), -2 nothing to wait for (no hand-off, no GCC), -3 called_off() said so (NULL: never asked).
 */
int hakios_soc_pcie0_settle(unsigned max_ms, unsigned age_ms, bool (*called_off)(void));
int
hakios_soc_pcie0_settle(unsigned max_ms, unsigned age_ms, bool (*called_off)(void))
{
	uint64_t start = mach_absolute_time(), ns;

	if (arc_gcc == 0 || hakios_pcie_drv_cx_ready == NULL || !hakios_pcie_drv_cx_ready()) {
		return -2;
	}
	for (;;) {
		bool stopped = hakios_pcie_drv_cx_ready() && (rd(arc_gcc + ARC_PCIE0_PIPE_CLK) & (1u << 31)) &&
		    (rd(arc_gcc + ARC_PCIE0_AXI_CLK) & (1u << 31));
		bool aged = hakios_pcie_drv_age_ms == NULL || hakios_pcie_drv_age_ms() >= age_ms;
		unsigned ms;

		absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
		ms = (unsigned)(ns / NSEC_PER_MSEC);
		if ((stopped && aged) || ms >= max_ms + age_ms) {
			return stopped && aged ? (int)ms : -1;
		}
		if (called_off != NULL && called_off()) {
			return -3;
		}
		delay_for_interval(aged ? 2 : 10, NSEC_PER_MSEC);
	}
}

/*
 * The system's sleep (GenericARMPE::sleepKernel()): what the llcc-off asks found while it slept. start: the counts kept;
 * then (start false) the growth since, as a line, into buf. 0, or the line's length.
 */
size_t hakios_soc_sleep_arc_delta(bool start, char *buf, size_t size);
size_t
hakios_soc_sleep_arc_delta(bool start, char *buf, size_t size)
{
	static __typeof__(arc_count) at_start;
	uint64_t gates = 0;
	int n;

	if (start) {
		at_start = arc_count;
		return 0;
	}
	for (uint32_t g = 0; g < ARC_GATES; g++) {
		gates += arc_count.gate[g] - at_start.gate[g];
	}
	n = snprintf(buf, size, "sleep set: asks +%llu armed +%llu cx collapse +%llu; held by screen +%llu usb +%llu pcie +%llu "
	    "a running clock +%llu; cx held by a power domain +%llu (usb +%llu pcie0 +%llu pcie1 +%llu ufs +%llu), a driver's "
	    "vote +%llu, MMCX +%llu, display/camera/video +%llu; PCIe0's clock running, the DSP's +%llu; ready %u",
	    arc_count.asks - at_start.asks, arc_count.armed - at_start.armed, arc_count.collapse - at_start.collapse,
	    arc_count.screen - at_start.screen, arc_count.usb - at_start.usb, arc_count.pcie - at_start.pcie, gates,
	    arc_count.collapse_gdsc - at_start.collapse_gdsc, arc_count.gdsc_held[0] - at_start.gdsc_held[0],
	    arc_count.gdsc_held[1] - at_start.gdsc_held[1], arc_count.gdsc_held[2] - at_start.gdsc_held[2],
	    arc_count.gdsc_held[3] - at_start.gdsc_held[3], arc_count.collapse_raised - at_start.collapse_raised,
	    arc_count.mmcx_held - at_start.mmcx_held, arc_count.display_held - at_start.display_held,
	    arc_count.pcie0_dsp_clock - at_start.pcie0_dsp_clock, __atomic_load_n(&arc_ready, __ATOMIC_RELAXED));
	return n < 0 ? 0 : (size_t)n;
}

static void
arc_disarm(void)
{
	__atomic_store_n(&arc_ready, false, __ATOMIC_RELEASE);
	if (rsc_base != 0) {
		arc_enable(0);
	}
}

static uint32_t
arc_number(const char *s, const char **end)
{
	uint32_t v = 0, base = 10;

	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		s += 2;
	}
	for (;; s++) {
		uint32_t d = (*s >= '0' && *s <= '9') ? (uint32_t)(*s - '0') :
		    (*s >= 'a' && *s <= 'f') ? (uint32_t)(*s - 'a' + 10) :
		    (*s >= 'A' && *s <= 'F') ? (uint32_t)(*s - 'A' + 10) : 99u;

		if (d >= base) {
			break;
		}
		v = v * base + d;
	}
	*end = s;
	return v;
}

static void
arc_describe(void)
{
	int at = 0;

	at += snprintf(arc_text + at, sizeof(arc_text) - (size_t)at,
	    "ready %u entries %u live %#x (sleep TCS %u, wake TCS %u)\n",
	    arc_ready, arc_n, arc_live, ARC_SLEEP_TCS, ARC_WAKE_TCS);
	for (uint32_t i = 0; i < arc_n; i++) {
		at += snprintf(arc_text + at, sizeof(arc_text) - (size_t)at, "entry %s %#x sleep %#x wake %#x%s\n",
		    arc[i].name, arc[i].address, arc[i].sleep, arc[i].wake,
		    arc[i].sleep_only ? " (sleep only: not restored)" : "");
	}
	at += snprintf(arc_text + at, sizeof(arc_text) - (size_t)at,
	    "llcc-off asks %llu armed %llu changes %llu; held by screen %llu usb %llu pcie %llu\n",
	    arc_count.asks, arc_count.armed, arc_count.changes, arc_count.screen, arc_count.usb, arc_count.pcie);
	at += snprintf(arc_text + at, sizeof(arc_text) - (size_t)at,
	    "cx collapse %s: armed %llu; held by a power domain on %llu, a driver's vote %llu, MMCX not droppable %llu, "
	    "the display's/camera's/video's hardware on %llu; UFS's domain off %llu; held by usb %llu pcie0 %llu pcie1 %llu ufs %llu; "
	    "MMCX entry %s, its blocks readable %u\n",
	    (arc_collapse_on && arc_cx < arc_n) ? "on" : "off", arc_count.collapse, arc_count.collapse_gdsc,
	    arc_count.collapse_raised, arc_count.mmcx_held, arc_count.display_held, arc_count.ufs_off,
	    arc_count.gdsc_held[0], arc_count.gdsc_held[1], arc_count.gdsc_held[2], arc_count.gdsc_held[3],
	    arc_mmcx < arc_n ? "in the sleep set" : "NONE", arc_mm_readable);
	at += snprintf(arc_text + at, sizeof(arc_text) - (size_t)at, "pcie0 retained in DRV %llu\n",
	    arc_count.pcie0_retained);
	for (uint32_t g = 0; g < arc_gates && at < (int)sizeof(arc_text) - 120; g++) {
		const char *name = "?";

		for (unsigned i = 0; i < sizeof(gcc8450_branches) / sizeof(gcc8450_branches[0]); i++) {
			if (gcc8450_branches[i].offset == arc_gate[g]) {
				name = gcc8450_branches[i].name;
			}
		}
		bool voted = false, by_vote = arc_gate_voted(arc_gate[g], &voted);

		at += snprintf(arc_text + at, sizeof(arc_text) - (size_t)at, "gate 0x%05x %s: held %llu, now %s%s\n",
		    arc_gate[g], name, arc_count.gate[g],
		    (arc_gcc != 0 && !(rd(arc_gcc + arc_gate[g]) & (1u << 31))) ? "RUNNING" : "stopped",
		    !by_vote ? "" : voted ? " (our vote set: holds)" : " (our vote clear: does not hold)");
	}
}

static int
arc_input(struct sysctl_req *req, char *in, size_t size)
{
	size_t len = req->newlen;
	int error;

	if (len >= size) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, in, len);
	in[error == 0 ? len : 0] = 0;
	return error;
}

static int
arc_configure(const char *spec)
{
	const char *s = spec;
	uint32_t n = 0;
	int error = 0;

	if (rsc_base == 0 || !gcc_map()) {
		return ENODEV;
	}
	arc_disarm();
	rsc_lock();
	arc_cx = UINT32_MAX;
	arc_mmcx = UINT32_MAX;
	while (*s != 0 && error == 0) {
		char name[12] = { 0 };
		uint16_t levels[16];
		unsigned nlevels, kind = 0, k = 0;
		uint32_t address, value, status;

		while (*s == ',' || *s == ' ' || *s == '\n') {
			s++;
		}
		if (*s == 0) {
			break;
		}
		while (*s != '=' && *s != 0 && k < sizeof(name) - 1u) {
			name[k++] = *s++;
		}
		if (*s++ != '=' || n == ARC_MAX || (address = rpmh_db_find(name, levels, &nlevels, &kind)) == 0) {
			error = EINVAL;
			break;
		}
		if (kind == CMD_DB_VRM) {
			address += 4u;
		}
		if (*s == '@') {
			uint32_t corner = arc_number(s + 1, &s);
			unsigned l = 0;

			while (l < nlevels && levels[l] < corner) {
				l++;
			}
			if (l == nlevels) {
				error = ERANGE;
				break;
			}
			arc[n].sleep = l;
		} else {
			arc[n].sleep = arc_number(s, &s);
		}
		arc[n].sleep_only = *s == '!';
		if (*s == '!') {
			s++;
		}
		if (!rpmh_read(address, &value, &status)) {
			tell("rpmh: %s (%#x): its vote cannot be read back (status %#x): not put in the sleep set\n",
			    name, address, status);
			error = EIO;
			break;
		}
		strlcpy(arc[n].name, name, sizeof(arc[n].name));
		arc[n].address = address;
		arc[n].wake = value;
		arc_floor[n] = value;
		arc_sleep_cfg[n] = arc[n].sleep;
		if (strcmp(name, "cx.lvl") == 0 && !arc[n].sleep_only && arc[n].sleep != 0) {
			arc_cx = n;
		}
		if (strcmp(name, "mmcx.lvl") == 0 && !arc[n].sleep_only) {
			arc[n].sleep = arc_sleep_cfg[n] = value;
			arc_mmcx = n;
		}
		n++;
	}
	if (error == 0) {
		for (unsigned t = ARC_SLEEP_TCS; t <= ARC_WAKE_TCS; t += ARC_WAKE_TCS - ARC_SLEEP_TCS) {
			for (uint32_t i = 0; i < n; i++) {
				wr(SET_REG(t, 0x30u + 20u * i), 0x10008u | 0x100u);
				wr(SET_REG(t, 0x34u + 20u * i), arc[i].address);
				wr(SET_REG(t, 0x38u + 20u * i), t == ARC_SLEEP_TCS ? arc[i].sleep : arc[i].wake);
			}
		}
		arc_n = n;
		arc_mask = n ? (1u << n) - 1u : 0;
		arc_wake_mask = 0;
		for (uint32_t i = 0; i < n; i++) {
			arc_wake_mask |= arc[i].sleep_only ? 0 : (1u << i);
		}
		bzero(&arc_count, sizeof(arc_count));
	} else {
		arc_n = 0;
		arc_mask = 0;
	}
	rsc_unlock();
	if (error == 0 && n != 0) {
		__atomic_store_n(&arc_ready, true, __ATOMIC_RELEASE);
	}
	tell("rpmh: ARC sleep entries: %u (%s)\n", arc_n, error ? "refused" : n ? "armed at llcc-off" : "cleared");
	return error;
}

static int
rpmh_sleep_arc_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char in[256];
	int error;

	if (req->newptr != USER_ADDR_NULL) {
		if ((error = arc_input(req, in, sizeof(in))) != 0 || (error = arc_configure(in)) != 0) {
			return error;
		}
	}
	arc_describe();
	return SYSCTL_OUT(req, arc_text, strlen(arc_text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rpmh_sleep_arc, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    rpmh_sleep_arc_sysctl, "A",
    "diag: name=value,... ARC/clock commands in sleep TCS 4 (wake TCS 6: the vote read back), armed at llcc-off; \"\" clears");

static int
rpmh_sleep_gate_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char in[256];
	int error;

	if (req->newptr != USER_ADDR_NULL) {
		const char *s = in;
		uint32_t gates[ARC_GATES], n = 0;
		bool was = __atomic_load_n(&arc_ready, __ATOMIC_ACQUIRE);

		if ((error = arc_input(req, in, sizeof(in))) != 0) {
			return error;
		}
		if (!gcc_map()) {
			return ENODEV;
		}
		while (*s != 0) {
			uint32_t v = 0, off;

			while (*s == ',' || *s == ' ' || *s == '\n') {
				s++;
			}
			if (*s == 0) {
				break;
			}
			off = arc_number(s, &s);
			if (n == ARC_GATES || off >= GCC_SIZE_8450 || (off & 3u) != 0 || !safe_rd32(arc_gcc + off, &v)) {
				return EINVAL;
			}
			gates[n++] = off;
		}
		arc_disarm();
		memcpy(arc_gate, gates, sizeof(gates[0]) * n);
		arc_gates = n;
		bzero(arc_count.gate, sizeof(arc_count.gate));
		if (was && arc_n != 0) {
			__atomic_store_n(&arc_ready, true, __ATOMIC_RELEASE);
		}
	}
	arc_describe();
	return SYSCTL_OUT(req, arc_text, strlen(arc_text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rpmh_sleep_gate, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    rpmh_sleep_gate_sysctl, "A",
    "diag: GCC branch offsets that must be stopped for the ARC sleep entries to be armed");

void hakios_rpmh_arc_active(uint32_t address, uint32_t value);

void
hakios_rpmh_arc_active(uint32_t address, uint32_t value)
{
	for (uint32_t i = 0; i < arc_n; i++) {
		if (arc[i].address == address) {
			arc[i].wake = MAX(arc_floor[i], value);
			arc[i].sleep = (value > arc_floor[i]) ? value : arc_sleep_cfg[i];
			wr(SET_REG(ARC_WAKE_TCS, 0x38u + 20u * i), arc[i].wake);
			wr(SET_REG(ARC_SLEEP_TCS, 0x38u + 20u * i), arc[i].sleep);
			ss_barrier();
		}
	}
}

/*
 * mx.lvl=0: the boot loader's MX vote (index 4) stayed through every sleep, MX not in the sleep set; Android's processors
 * give it up asleep (screen off, awake: MX 792 mV there, 824 here, 2026-12-19). Awake it stays the floor.
 */
#define ARC_DEFAULT             "xo.lvl=0,mmcx.lvl=0,cx.lvl=@16,mx.lvl=0"
#define ARC_DEFAULT_NO_MMCX     "xo.lvl=0,cx.lvl=@16,mx.lvl=0"
#define ARC_DEFAULT_GATES       "0x87018,0x87064,0x870d4,0x49018,0x7b03c,0x7b028,0x24004,0x3300c,0x3314c,0x3328c"

/*
 * The QUP wrappers' core 2x branches are voted branches whose clock RPMh also runs while any QUP BCM is voted (all three
 * wrappers' at once). The BCM votes of ours are awake only (Bluetooth's QUP2, touch's QUP0), so at an ask, which comes
 * before the sleep set takes over, the branch runs for them and stops once it does. What holds it through a sleep is
 * our vote bit in the GCC's word (gcc-sm8450.c), which these gates read in place of the branch (power round 14: Bluetooth's
 * vote alone kept wrapper 0's running at 122 of the asks, every sleep without CX collapse).
 */
static bool
arc_gate_voted(uint32_t cbcr, bool *held)
{
	static const struct { uint32_t cbcr, word, bit; } voted[] = {
		{ 0x3300c, 0x62008, 9 },        /* qupv3_wrap0_core_2x_clk */
		{ 0x3314c, 0x62008, 18 },       /* qupv3_wrap1_core_2x_clk */
		{ 0x3328c, 0x62010, 3 },        /* qupv3_wrap2_core_2x_clk */
	};

	for (unsigned i = 0; i < sizeof(voted) / sizeof(voted[0]); i++) {
		if (voted[i].cbcr == cbcr) {
			*held = arc_gcc != 0 && (rd(arc_gcc + voted[i].word) & (1u << voted[i].bit)) != 0;
			return true;
		}
	}
	return false;
}

static void
arc_default_start(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on = 1;
	const char *s = ARC_DEFAULT_GATES;
	int error;

	PE_parse_boot_argn("rpmh_sleep_arc", &on, sizeof(on));
	arc_collapse_on = 1;
	PE_parse_boot_argn("rpmh_cx_collapse", &arc_collapse_on, sizeof(arc_collapse_on));
	if (arc_collapse_on && board != NULL) {
		uint32_t r = 0;
		bool ok = true;

		if (board->clocks.dispcc != 0) {
			arc_dispcc = ml_io_map(board->clocks.dispcc, DISPCC_SIZE);
		}
		if (board->rpmh.camcc_gdsc != 0) {
			arc_camcc = ml_io_map(board->rpmh.camcc_gdsc & ~0xfffu, 0x1000);
			arc_camcc_off = board->rpmh.camcc_gdsc & 0xfffu;
		}
		for (unsigned i = 0; i < 2; i++) {
			uint32_t g = board->rpmh.videocc_gdsc[i];

			if (g != 0) {
				if (i == 1 && (g & ~0xfffu) == (board->rpmh.videocc_gdsc[0] & ~0xfffu)) {
					arc_videocc[1] = arc_videocc[0];
				} else {
					arc_videocc[i] = ml_io_map(g & ~0xfffu, 0x1000);
				}
				arc_videocc_off[i] = g & 0xfffu;
			}
		}
		if (arc_dispcc == 0 || board->clocks.dispcc_mdss_gdscr == 0 ||
		    !safe_rd32(arc_dispcc + board->clocks.dispcc_mdss_gdscr, &r)) {
			ok = false;
		}
		if (board->rpmh.camcc_gdsc != 0 && (arc_camcc == 0 || !safe_rd32(arc_camcc + arc_camcc_off, &r))) {
			ok = false;
		}
		for (unsigned i = 0; i < 2; i++) {
			if (board->rpmh.videocc_gdsc[i] != 0 &&
			    (arc_videocc[i] == 0 || !safe_rd32(arc_videocc[i] + arc_videocc_off[i], &r))) {
				ok = false;
			}
		}
		arc_mm_readable = ok;
	}
	if (on == 0 || !gcc_map()) {
		tell("rpmh: ARC sleep entries: off (rpmh_sleep_arc=%u)\n", on);
		return;
	}
	arc_gates = 0;
	while (*s != 0 && arc_gates < ARC_GATES) {
		arc_gate[arc_gates++] = arc_number(s, &s);
		while (*s == ',') {
			s++;
		}
	}
	error = arc_configure(ARC_DEFAULT);
	if (error != 0) {
		tell("rpmh: ARC sleep entries with mmcx.lvl refused (%d): without it, and so no CX collapse\n", error);
		error = arc_configure(ARC_DEFAULT_NO_MMCX);
	}
	tell("rpmh: ARC sleep entries by default (%s, %u gates): %s; CX collapse with MMCX while the display's hardware is off: %s "
	    "(MMCX vote %#x; its blocks' domains readable %u)\n",
	    arc_mmcx < arc_n ? ARC_DEFAULT : ARC_DEFAULT_NO_MMCX, arc_gates,
	    error ? "REFUSED" : "on", (arc_collapse_on && arc_mmcx < arc_n) ? "on" : "off",
	    arc_mmcx < arc_n ? arc[arc_mmcx].wake : 0, arc_mm_readable);
}

/* ---- AOP sleep statistics, DDR statistics, CX monitor, and 30 s power log ---------------------- */

static const char *const vx_drv[VX_DRVS] = {
	"TZ", "HYP", "HLOS", "L3", "SECPROC", "AUDIO", "SENSOR", "AOP", "DEBUG", "GPU",
	"DISPLAY", "COMPUTE_DSP", "TME_SW", "TME_HW", "MDM_SW", "MDM_HW", "WLAN_RF", "WLAN_BB", "DDR_AUX", "ARC_CPRF",
};

static vm_offset_t ss_window, ss_vx;
static uint32_t ss_phys_base, ss_rec_off, ss_ddr_off, ss_ddr_n;
static bool ss_started, ss_vx_asked;
/* kern.hakios.lpm_mon: the AOP's lpm_mon monitors, a test's (hakios_soc_lpm_mon_raw() says why they are off) */
static uint32_t lpm_mon, lpm_mon_next, lpm_mon_now;
SYSCTL_UINT(_kern_hakios, OID_AUTO, lpm_mon, CTLFLAG_RW | CTLFLAG_LOCKED, &lpm_mon, 0,
    "a test's, the AOP's monitors (they keep it up): 0 none (the default), 1 the CX monitor each sleep, 2 each sleep the next type, raw");
static char ss_text[8192];
static int ss_at;

static struct ss_sample {
	uint32_t t;
	int32_t ma, mv, charger;
	uint32_t count[2];
	uint64_t ticks[2];
	uint64_t freq_ticks[LOG_FREQS];
} ss_log[LOG_SAMPLES];
static uint32_t ss_logged, ss_freq_mhz[LOG_FREQS], ss_freqs;
static char ss_log_text[LOG_SAMPLES * 96 + 512];

static bool
ss_rd(vm_offset_t base, uint32_t offset, uint32_t *value)
{
	return base != 0 && safe_rd32(base + offset, value);
}

static bool
ss_rd64(vm_offset_t base, uint32_t offset, uint64_t *value)
{
	uint32_t lo = 0, hi = 0;

	if (!ss_rd(base, offset, &lo) || !ss_rd(base, offset + 4u, &hi)) {
		return false;
	}
	*value = ((uint64_t)hi << 32) | lo;
	return true;
}

static void ss_say(const char *format, ...) __printflike(1, 2);

static void
ss_say(const char *format, ...)
{
	va_list list;

	if (ss_at >= (int)sizeof(ss_text) - 1) {
		return;
	}
	va_start(list, format);
	ss_at += vsnprintf(ss_text + ss_at, sizeof(ss_text) - (size_t)ss_at, format, list);
	va_end(list);
	if (ss_at > (int)sizeof(ss_text) - 1) {
		ss_at = (int)sizeof(ss_text) - 1;
	}
}

static uint32_t
ss_region(uint32_t word_at, uint32_t size)
{
	uint32_t word = 0;

	if (!ss_rd(ss_window, word_at, &word) || ss_phys_base == 0) {
		return 0;
	}
	word = (ss_phys_base | word) - ss_phys_base;
	if (word == 0 || (word & 3u) != 0 || word > SS_WINDOW - size) {
		return 0;
	}
	return word;
}

static void
ss_map(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t magic = 0, n = 0;

	if (ss_started || board == NULL) {
		return;
	}
	ss_started = true;
	ss_phys_base = board->rpmh.sleep_stats;
	if (ss_phys_base != 0) {
		ss_window = ml_io_map(ss_phys_base, SS_WINDOW);
	}
	if (board->rpmh.cx_monitor != 0) {
		ss_vx = ml_io_map(board->rpmh.cx_monitor, PAGE_SIZE);
	}
	if (rsc_base == 0 && board->rpmh.rsc != 0) {
		rsc_base = ml_io_map(board->rpmh.rsc, 0x10000);
		rsc_tcs_off = board->rpmh.tcs_offset;
	}
	ss_rec_off = ss_region(0x4u, SS_RECORDS * SS_RECORD);
	ss_ddr_off = ss_region(0x1cu, DDR_SIZE);
	if (ss_ddr_off != 0 && ss_rd(ss_window, ss_ddr_off, &magic) && ss_rd(ss_window, ss_ddr_off + 4u, &n) &&
	    magic == DDR_MAGIC && n > 0 && n <= DDR_MAX_MODES) {
		ss_ddr_n = n;
	} else {
		ss_ddr_off = 0;
	}
	tell("rpmh-stats: sleep records at %#x%s, DDR statistics at %#x%s (%u entries)\n",
	    ss_phys_base + ss_rec_off, ss_rec_off ? "" : " NOT READABLE",
	    ss_phys_base + ss_ddr_off, ss_ddr_off ? "" : " NOT READABLE", ss_ddr_n);
}

static void
ss_resource(uint32_t address, char *out, size_t size)
{
	uint32_t db_size = 0;
	const struct cmd_db_header *db = cmd_db_map(&db_size);

	out[0] = 0;
	if (db == NULL || !hakios_cmd_db_valid(db)) {
		return;
	}
	for (unsigned pass = 0; pass < 2; pass++) {
		uint32_t best = 0;
		const struct cmd_db_entry *best_entry = NULL;

		for (unsigned s = 0; s < CMD_DB_SLAVES; s++) {
			const struct cmd_db_entry *entry;

			for (unsigned i = 0; (entry = hakios_cmd_db_entry(db, db_size, s, i)) != NULL; i++) {
				uint32_t base = entry->address;

				if (pass == 0 ? (base == address) : (base < address && address - base < 0x10u && base > best)) {
					best = base;
					best_entry = entry;
					if (pass == 0) {
						break;
					}
				}
			}
			if (pass == 0 && best_entry != NULL) {
				break;
			}
		}
		if (best_entry != NULL) {
			char id[9] = { 0 };

			memcpy(id, best_entry->id, 8);
			if (address == best) {
				snprintf(out, size, "%s", id);
			} else {
				snprintf(out, size, "%s+%u", id, (unsigned)((address - best) & 0xfu));
			}
			return;
		}
	}
}

static bool
ss_record(int i, char name[5], uint32_t *count, uint64_t *ticks, bool *in)
{
	uint32_t b = ss_rec_off + (uint32_t)i * SS_RECORD, type = 0;
	uint64_t entered = 0, exited = 0;

	if (ss_rec_off == 0 || !ss_rd(ss_window, b, &type) || !ss_rd(ss_window, b + 4u, count) ||
	    !ss_rd64(ss_window, b + 0x8u, &entered) || !ss_rd64(ss_window, b + 0x10u, &exited) ||
	    !ss_rd64(ss_window, b + 0x18u, ticks)) {
		return false;
	}
	for (int k = 0; k < 4; k++) {
		char c = (char)(type >> (8 * k));
		name[k] = (c >= 0x20 && c < 0x7f) ? c : '.';
	}
	name[4] = 0;
	*in = entered > exited;
	return true;
}

static bool
ss_ddr_entry(uint32_t i, uint32_t *name, uint32_t *count, uint64_t *ticks)
{
	uint32_t b = ss_ddr_off + 8u + 16u * i;

	return ss_ddr_off != 0 && ss_rd(ss_window, b, name) && ss_rd(ss_window, b + 4u, count) &&
	       ss_rd64(ss_window, b + 8u, ticks);
}

static void
ss_aop_say(const char *text, uint32_t settle_ms)
{
	if (hakios_aop_message != NULL && hakios_aop_message(text)) {
		delay_for_interval(settle_ms, NSEC_PER_MSEC);
	} else {
		ss_say("(the AOP did not take \"%s\")\n", text);
	}
}

static void
ss_snapshot(void)
{
	uint64_t now_ns = 0, ticks = 0, total = 0;
	char name[5], res[16];
	uint32_t count = 0, word = 0, w0 = 0, w1 = 0;
	bool in = false;

	ss_at = 0;
	ss_text[0] = 0;
	ss_map();
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	ss_say("uptime %llu ms\n", now_ns / 1000000ull);

	for (int i = 0; i < SS_RECORDS; i++) {
		if (!ss_record(i, name, &count, &ticks, &in)) {
			ss_say("sleep record %d: not readable\n", i);
			continue;
		}
		ss_say("sleep %s: count %u, time %llu ms%s\n", name, count, ticks / AOP_TICKS_PER_MS, in ? " (in it now)" : "");
	}

	if (ss_ddr_off != 0) {
		ss_aop_say("{class: ddr, action: freqsync}", 20);
		for (uint32_t i = 0; i < ss_ddr_n; i++) {
			uint32_t n = 0;
			if (ss_ddr_entry(i, &n, &count, &ticks) && ((n >> 8) & 0xffu) == 1u) {
				total += ticks;
			}
		}
		for (uint32_t i = 0; i < ss_ddr_n; i++) {
			uint32_t n = 0;
			if (!ss_ddr_entry(i, &n, &count, &ticks)) {
				ss_say("ddr entry %u: not readable\n", i);
			} else if (ticks == 0 && ((n >> 8) & 0xffu) != 0) {
				continue;
			} else if (((n >> 8) & 0xffu) == 0) {
				ss_say("ddr lpm %#x: count %u, time %llu ms\n", n & 0xffu, count, ticks / AOP_TICKS_PER_MS);
			} else if (((n >> 8) & 0xffu) == 1u && (n >> 16) != 0) {
				ss_say("ddr freq %u MHz (cp %u): count %u, time %llu ms (%llu%%)\n",
				    n >> 16, n & 0x1fu, count, ticks / AOP_TICKS_PER_MS, total ? ticks * 100ull / total : 0ull);
			} else {
				ss_say("ddr entry %u: name %#x, count %u, time %llu ms\n", i, n, count, ticks / AOP_TICKS_PER_MS);
			}
		}
		ss_aop_say("{class: ddr, res: drvs_ddr_votes}", 20);
		ss_say("ddr votes by DRV (ab/ib; names as sys_pm_vx's [I]):");
		for (uint32_t i = 0; i < DDR_DRVS; i++) {
			if (!ss_rd(ss_window, ss_ddr_off + 8u + 16u * ss_ddr_n + 4u * i, &word)) {
				ss_say(" %u:?", i);
			} else if (word == 0xdeaddeadU) {
				ss_say(" %u(%s):absent", i, vx_drv[i]);
			} else if (word == 0xffffdeadU) {
				ss_say(" %u(%s):invalid", i, vx_drv[i]);
			} else {
				ss_say(" %u(%s):%u/%u", i, vx_drv[i], (word >> 14) & 0x3fffu, word & 0x3fffu);
			}
		}
		ss_say("\n");
	}

	if (lpm_mon == 0) {
		ss_say("cx monitor: off (kern.hakios.lpm_mon 0: it keeps the AOSS up)\n");
	} else if (!ss_vx_asked && ss_vx != 0) {
		ss_vx_asked = true;
		ss_aop_say("{class: lpm_mon, type: cxpc, dur: 1000, flush: 5, ts_adj: 1}", 20);
		ss_say("cx monitor: started now; read again later\n");
	}
	if (lpm_mon == 0) {
		/* (nothing more of it) */
	} else if (!ss_rd(ss_vx, 0, &w0) || !ss_rd(ss_vx, 4u, &w1)) {
		ss_say("cx monitor: not readable\n");
	} else {
		uint32_t logsize = (w0 >> 8) & 0xffu, shift = (w1 >> 16) & 0xffu, lines = 0, marks = 0;
		uint32_t held[VX_DRVS] = { 0 }, top[VX_DRVS] = { 0 }, at = 8u;

		ss_say("cx monitor: mode %#x, %u ms a line, time shift %u, flush %u, up to %u lines\n",
		    w0 & 0xffu, w1 & 0xffffu, shift, w1 >> 24, logsize);
		for (uint32_t l = 0; l < logsize && at + 4u * (1u + VX_WORDS) <= VX_SIZE; l++) {
			uint32_t ts = 0, v[VX_DRVS], any = 0;

			if (!ss_rd(ss_vx, at, &ts) || ts == 0) {
				break;
			}
			at += 4u;
			for (uint32_t k = 0; k < VX_WORDS; k++, at += 4u) {
				uint32_t word4 = 0;
				(void)ss_rd(ss_vx, at, &word4);
				for (uint32_t j = 0; j < 4u && 4u * k + j < VX_DRVS; j++) {
					v[4u * k + j] = (word4 >> (8u * j)) & 0xffu;
					any |= v[4u * k + j];
				}
			}
			lines++;
			if (!any) {
				marks++;
			}
			for (uint32_t j = 0; j < VX_DRVS; j++) {
				held[j] += v[j] != 0;
				top[j] = MAX(top[j], v[j]);
			}
			if (l < 6u) {
				ss_say("cx line %u at %#x:", l, ts << shift);
				for (uint32_t j = 0; j < VX_DRVS; j++) {
					if (v[j]) {
						ss_say(" %s=%u", vx_drv[j], v[j]);
					}
				}
				ss_say(any ? "\n" : " (collapse entry/exit)\n");
			}
		}
		ss_say("cx monitor: %u lines, %u all-zero; held CX in (lines, most):", lines, marks);
		for (uint32_t j = 0; j < VX_DRVS; j++) {
			if (held[j]) {
				ss_say(" %s %u/%u%s", vx_drv[j], held[j], top[j], held[j] == lines ? " (every line)" : "");
			}
		}
		ss_say("\n");
	}

	ss_say("floor: %s\n", floor_line);
	lck_mtx_lock(&keep_lock);
	for (unsigned k = 0; k < keep_n; k++) {
		static const char *const owners[KEEP_CLIENTS] = { "cpu", "touch", "display", "usb", "pcie" };

		ss_say("keep %.8s %#x (unit %u width %u): sent %#x;",
		    keep[k].name, keep[k].address, keep[k].unit, keep[k].width, keep[k].sent);
		for (unsigned c = 0; c < KEEP_CLIENTS; c++) {
			if (keep[k].ab[c] || keep[k].ib[c]) {
				ss_say(" client %u(%s) %u/%u", c, owners[c], keep[k].ab[c], keep[k].ib[c]);
			}
		}
		ss_say("\n");
	}
	lck_mtx_unlock(&keep_lock);

	ss_say("rsc descriptors (not live votes; active may be stale):\n");
	for (unsigned t = 0; rsc_base != 0 && t < RSC_TCS_COUNT; t++) {
		uint32_t enabled = rd(SET_REG(t, 0x1cu));

		for (unsigned c = 0; c < RSC_CMDS; c++) {
			uint32_t msgid = rd(SET_REG(t, 0x30u + 20u * c));
			uint32_t address = rd(SET_REG(t, 0x34u + 20u * c));
			uint32_t data = rd(SET_REG(t, 0x38u + 20u * c));

			if ((address == 0 && data == 0) || (t < 3u && !(enabled & (1u << c)))) {
				continue;
			}
			ss_resource(address, res, sizeof(res));
			if (msgid == 0x10108u && t >= 3u) {
				ss_say("rsc tcs %u (%s) cmd %u%s: %s %#x = %#x\n",
				    t, t < 5u ? "sleep" : t < 7u ? "wake" : "fast", c,
				    (enabled & (1u << c)) ? " on" : "", res[0] ? res : "?", address, data);
				continue;
			}
			ss_say("rsc tcs %u (%s) cmd %u%s: %s %#x = %#x (msg %#x)\n", t,
			    t < 3u ? "active" : t < 5u ? "sleep" : t < 7u ? "wake" : "fast", c,
			    (enabled & (1u << c)) ? " on" : "", res[0] ? res : "?", address, data, msgid);
		}
	}
	ss_say("rsc: end (slots not listed are empty)\n");
}

static void
ss_sample(void)
{
	struct ss_sample *s = &ss_log[ss_logged % LOG_SAMPLES];
	uint64_t now_ns = 0;
	char name[5];
	bool in = false;

	ss_map();
	bzero(s, sizeof(*s));
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	s->t = (uint32_t)(now_ns / NSEC_PER_SEC);
	if (hakios_battery_power != NULL) {
		(void)hakios_battery_power(&s->ma, &s->mv, &s->charger);
	}
	for (int i = 0; i < 2; i++) {
		(void)ss_record(i, name, &s->count[i], &s->ticks[i], &in);
	}
	if (ss_ddr_off != 0 && hakios_aop_message != NULL && hakios_aop_message("{class: ddr, action: freqsync}")) {
		delay_for_interval(20, NSEC_PER_MSEC);
		for (uint32_t i = 0; i < ss_ddr_n; i++) {
			uint32_t n = 0, count = 0, f;
			uint64_t ticks = 0;

			if (!ss_ddr_entry(i, &n, &count, &ticks) || ((n >> 8) & 0xffu) != 1u || (n >> 16) == 0) {
				continue;
			}
			for (f = 0; f < ss_freqs && ss_freq_mhz[f] != (n >> 16); f++) {
			}
			if (f == ss_freqs && ss_freqs < LOG_FREQS) {
				ss_freq_mhz[ss_freqs++] = n >> 16;
			}
			if (f < LOG_FREQS) {
				s->freq_ticks[f] = ticks;
			}
		}
	}
	ss_logged++;
}

/*
 * The system's sleep (GenericARMPE::sleepKernel()): the AOP's records as they are, before and after it. count/ms: aosd,
 * cxsd, then DDR's low-power modes (self-refresh among them) summed. false when the records cannot be read.
 */
bool hakios_soc_sleep_records(uint32_t count[3], uint64_t ms[3]);
bool
hakios_soc_sleep_records(uint32_t count[3], uint64_t ms[3])
{
	char name[5];
	bool in = false, ok = true;

	lck_mtx_lock(&ss_lock);
	ss_map();
	for (int i = 0; i < 3; i++) {
		count[i] = 0;
		ms[i] = 0;
	}
	for (int i = 0; i < 2; i++) {
		uint64_t ticks = 0;

		ok = ss_record(i, name, &count[i], &ticks, &in) && ok;
		ms[i] = ticks / AOP_TICKS_PER_MS;
	}
	for (uint32_t i = 0; ss_ddr_off != 0 && i < ss_ddr_n; i++) {
		uint32_t n = 0, c = 0;
		uint64_t ticks = 0;

		if (ss_ddr_entry(i, &n, &c, &ticks) && ((n >> 8) & 0xffu) == 0) {
			count[2] += c;
			ms[2] += ticks / AOP_TICKS_PER_MS;
		}
	}
	lck_mtx_unlock(&ss_lock);
	return ok;
}

/*
 * Whether the SoC goes on going down, span by span, while the system sleeps. The watchdog's pets wake our processor every 5 s
 * (psci_idle.c's hakios_sleep_wait()), and each is a sleep begun anew: a link in the audio DSP's use right then may leave the
 * AOSS up from there on, as one just handed over does at a sleep's start (hakios_soc_pcie0_settle(), below).
 * 2026-12-27, unplugged: a sleep of 588 s had CX down for 269 s, the link's clock found running at 4 of its asks, at none of any
 * other sleep's; those had it down 92 % of their time. CX goes down some 3 times a second, the modem and the DSPs waking for
 * themselves, so a span in which its count stands still had none.
 *
 * _begin(): before a sleep, threads still running; limit: so many spans in a row without end it (0: never).
 * hakios_soc_sleep_span(): at a pet, interrupts off, no other processor up: true when the sleep is to end.
 * hakios_soc_sleep_spans(): afterwards, the spans in their order as a line, into buf (D: CX went down, H: it did not, C: nor
 * did it and the DSP had the link's clock running at the pet, d: it did, the clock running), and how many it did in.
 */
#define SPAN_RUNS       16
static struct {
	bool on;
	uint32_t limit, count, in_a_row, down, n;
	struct {
		char kind;
		uint32_t n;
	} run[SPAN_RUNS];
} span;

void hakios_soc_sleep_spans_begin(uint32_t limit);
void
hakios_soc_sleep_spans_begin(uint32_t limit)
{
	char name[5];
	uint64_t ticks = 0;
	bool in = false;

	lck_mtx_lock(&ss_lock);
	ss_map();
	bzero(&span, sizeof(span));
	span.limit = limit;
	span.on = ss_record(1, name, &span.count, &ticks, &in);
	lck_mtx_unlock(&ss_lock);
}

bool hakios_soc_sleep_span(void);
bool
hakios_soc_sleep_span(void)
{
	char name[5], kind;
	uint32_t count = 0;
	uint64_t ticks = 0;
	bool in = false, clock;

	if (!span.on || !ss_record(1, name, &count, &ticks, &in)) {
		return false;
	}
	clock = arc_gcc != 0 && hakios_pcie_drv_cx_ready != NULL && hakios_pcie_drv_cx_ready() &&
	    !(rd(arc_gcc + ARC_PCIE0_PIPE_CLK) & (1u << 31));
	if (count != span.count) {
		kind = clock ? 'd' : 'D';
		span.down++;
		span.in_a_row = 0;
	} else {
		kind = clock ? 'C' : 'H';
		span.in_a_row++;
	}
	span.count = count;
	if (span.n == 0 || (span.run[span.n - 1].kind != kind && span.n < SPAN_RUNS)) {
		span.run[span.n++].kind = kind;
	}
	span.run[span.n - 1].n++;               /* (more runs than there is room for: counted with the last) */
	return span.limit != 0 && span.in_a_row >= span.limit;
}

uint32_t hakios_soc_sleep_spans(char *buf, size_t size);
uint32_t
hakios_soc_sleep_spans(char *buf, size_t size)
{
	int n = 0;

	buf[0] = 0;
	for (uint32_t i = 0; i < span.n && n >= 0 && (size_t)n < size; i++) {
		n += snprintf(buf + n, size - (size_t)n, "%s%c%u", i ? " " : "", span.run[i].kind, span.run[i].n);
	}
	return span.down;
}

/*
 * Who kept CX up while the system slept (GenericARMPE::sleepKernel()), as Linux's sys_pm_vx.c does around a suspend.
 * start: the AOP's CX monitor (the dt's sys-pm-vx) asked for again, its log starting over (a line a second, as many as
 * its log holds); then (start false) its lines read: each DRV (sequencer) that voted for CX, in how many of them and at
 * what level at most, as a line into buf. Power round 1: sleeps with the sleep set armed every time and no CX collapse
 * (and on 27 November, after the first good sleeps): someone besides this processor's DRV held CX. 0, or the line's
 * length; 0 also when the monitor cannot be asked or read.
 */
/*
 * The DSPs' own sleep records, as Linux's qcom_stats.c reads them (SMEM item, host): the audio DSP (606, 2), the
 * compute DSP (607, 5) and the sensor DSP (608, 3) -- a count, when it last went to sleep and woke, and the time asleep in all, in ticks of the
 * always-on counter (19.2 MHz); entered after exited: asleep now. Round 3 of the power work: every sleep off the cable whose
 * first ask found the Wi-Fi link's pipe clock running (the link just handed to the audio DSP) had no AOSS sleep, no DDR
 * low power and no CX collapse, with no DRV voting CX for most of it. Did the audio DSP stay awake? Read at the system
 * sleep's start and end (GenericARMPE.cpp). The modem's record is mpss.c's.
 */
static const struct {
	const char *name;
	uint32_t item;
	uint16_t host;
} ss_subsys[] = {
	{ "the audio DSP", 606, 2 },
	{ "the compute DSP", 607, 5 },
	{ "the sensor DSP", 608, 3 },
};
#define SS_SUBSYS (sizeof(ss_subsys) / sizeof(ss_subsys[0]))

struct ss_subsys_record {
	uint32_t version, count;
	uint64_t entered, exited, accumulated;
};

static const volatile uint8_t *ss_smem;
static uint32_t ss_subsys_at[SS_SUBSYS], ss_subsys_looks;
static struct {
	bool known, asleep;
	uint32_t count;
	uint64_t ticks;
} ss_subsys_start[SS_SUBSYS];

static uint64_t ss_subsys_woke[SS_SUBSYS], ss_subsys_began;     /* as read last: when it woke; when the system's sleep began */

static bool
ss_subsys_read(unsigned i, uint32_t *count, uint64_t *ticks, bool *asleep)
{
	const struct hakios_board *board = hakios_board();
	struct hakios_smem area = { ss_smem, board != NULL ? board->ipc.smem_size : 0 };
	struct ss_subsys_record r, again;

	if (ss_subsys_at[i] == 0) {
		return false;
	}
	/* (twice until both agree: the DSP may write it meanwhile, and the copy is byte by byte) */
	for (unsigned tries = 0;; tries++) {
		if (!hakios_smem_peek(&area, ss_subsys_at[i], &r, sizeof(r)) ||
		    !hakios_smem_peek(&area, ss_subsys_at[i], &again, sizeof(again))) {
			return false;
		}
		if (memcmp(&r, &again, sizeof(r)) == 0) {
			break;
		}
		if (tries == 3) {
			return false;
		}
	}
	*count = r.count;
	ss_subsys_woke[i] = r.exited;
	*asleep = r.entered > r.exited;
	*ticks = r.accumulated + (*asleep ? __builtin_arm_rsr64("CNTVCT_EL0") - r.entered : 0);
	return true;
}

/* start: the records kept (found first, while they are not); then the growth since, as a line, into buf. 0, or its length. */
size_t hakios_soc_subsys_sleep(bool start, char *buf, size_t size);
size_t
hakios_soc_subsys_sleep(bool start, char *buf, size_t size)
{
	const struct hakios_board *board = hakios_board();
	int n = 0;

	if (board == NULL || board->ipc.smem == 0 || board->ipc.smem_size == 0) {
		return 0;
	}
	if (start) {
		bool missing = false;

		if (ss_smem == NULL) {
			ss_smem = (const volatile uint8_t *)ml_io_map_unmappable(board->ipc.smem, board->ipc.smem_size, VM_WIMG_WCOMB);
		}
		for (unsigned i = 0; i < SS_SUBSYS; i++) {
			missing |= ss_subsys_at[i] == 0;
		}
		if (missing && ss_subsys_looks < 20) {
			struct hakios_smem area = { ss_smem, board->ipc.smem_size };

			ss_subsys_looks++;
			for (unsigned i = 0; i < SS_SUBSYS; i++) {
				uint32_t item_size = 0, at;

				if (ss_subsys_at[i] == 0 && (at = hakios_smem_item(&area, 0, ss_subsys[i].host, ss_subsys[i].item,
				    &item_size)) != 0 && item_size >= sizeof(struct ss_subsys_record)) {
					ss_subsys_at[i] = at;
				}
			}
		}
		for (unsigned i = 0; i < SS_SUBSYS; i++) {
			ss_subsys_start[i].known = ss_subsys_read(i, &ss_subsys_start[i].count, &ss_subsys_start[i].ticks,
			    &ss_subsys_start[i].asleep);
		}
		ss_subsys_began = __builtin_arm_rsr64("CNTVCT_EL0");
		return 0;
	}
	for (unsigned i = 0; i < SS_SUBSYS && n >= 0 && (size_t)n < size; i++) {
		uint32_t count = 0;
		uint64_t ticks = 0;
		bool asleep = false;

		if (!ss_subsys_start[i].known || !ss_subsys_read(i, &count, &ticks, &asleep)) {
			n += snprintf(buf + n, size - (size_t)n, "%s%s: no record", n ? "; " : "", ss_subsys[i].name);
			continue;
		}
		/* (last woke, in ms from the sleep's begin: the Wi-Fi link wanted by its radio; hakios_soc_pcie0_settle()) */
		n += snprintf(buf + n, size - (size_t)n, "%s%s slept %llu ms (%u times; asleep at the start %u, at the end %u; last "
		    "woke at %lld ms)", n ? "; " : "", ss_subsys[i].name, (ticks - ss_subsys_start[i].ticks) / 19200,
		    count - ss_subsys_start[i].count, ss_subsys_start[i].asleep, asleep,
		    (int64_t)(ss_subsys_woke[i] - ss_subsys_began) / 19200);
	}
	return n < 0 ? 0 : MIN((size_t)n, size - 1);
}

/*
 * The DDR votes of each DRV (the AOP's, as rpmh_stats shows them: ab/ib), asked for now: called at the system sleep's end
 * before the radio's doze ends, so that what the audio DSP holds for the Wi-Fi link is still held. Only the DRVs voting.
 */
size_t hakios_soc_ddr_votes(char *buf, size_t size);
size_t
hakios_soc_ddr_votes(char *buf, size_t size)
{
	int n;

	lck_mtx_lock(&ss_lock);
	ss_map();
	if (ss_ddr_off == 0 || hakios_aop_message == NULL || !hakios_aop_message("{class: ddr, res: drvs_ddr_votes}")) {
		lck_mtx_unlock(&ss_lock);
		return 0;
	}
	delay_for_interval(20, NSEC_PER_MSEC);
	n = snprintf(buf, size, "DDR votes at the wake (ab/ib):");
	for (uint32_t i = 0; i < DDR_DRVS && n > 0 && (size_t)n < size; i++) {
		uint32_t word = 0;

		if (!ss_rd(ss_window, ss_ddr_off + 8u + 16u * ss_ddr_n + 4u * i, &word) || word == 0xdeaddeadU ||
		    word == 0xffffdeadU || word == 0) {
			continue;
		}
		n += snprintf(buf + n, size - (size_t)n, " %s %u/%u", vx_drv[i], (word >> 14) & 0x3fffu, word & 0x3fffu);
	}
	lck_mtx_unlock(&ss_lock);
	return n < 0 ? 0 : MIN((size_t)n, size - 1);
}

size_t hakios_soc_cx_watch(bool start, char *buf, size_t size);
/*
 * The AOP's lpm_mon monitors are a test's, off by default (kern.hakios.lpm_mon: 0 none, 1 the CX monitor each sleep, 2 each
 * sleep the next type, logged raw). Asked each sleep they keep the AOSS up: power rounds 2..5, the CX monitor in every
 * sleep, 26..47 % of the time off the cable with CX collapsed, sleeps without any AOSS sleep 4 of 6 .. 18 of 28; round 6,
 * it in 2 of 13, 77 % and 2 of 13 (one of them its). Linux's sys_pm_vx asks it only when its debugfs file is read.
 * The other monitors (kern.hakios.lpm_mon 2). Power round 5: 19 of 28 sleeps off the cable had no
 * AOSS sleep at all, our sleep set armed alike, the modem and the DSPs asleep 93..99 % of it, and the CX monitor's lines
 * mostly without a vote: what holds the AOSS is not a CX vote. The AOP's image (aop_a, the stock one) names its lpm_mon
 * types next to cxpc: rbsc, rdsyst, rpmh_sys, arc_resc, bcm_resc_low, bcm_resc_high. Their layouts are not known: each
 * sleep asks the next, and its window's first words are logged raw, a collapsed sleep's and a held one's alike.
 */
static const char *const lpm_mon_types[] = { "cxpc", "rpmh_sys", "arc_resc", "rdsyst", "rbsc", "bcm_resc_low", "bcm_resc_high" };
#define LPM_MON_TYPES (sizeof(lpm_mon_types) / sizeof(lpm_mon_types[0]))

size_t hakios_soc_lpm_mon_raw(char *buf, size_t size);
size_t
hakios_soc_lpm_mon_raw(char *buf, size_t size)
{
	int n;

	if (lpm_mon != 2 || ss_vx == 0 || !ss_vx_asked) {
		return 0;
	}
	lck_mtx_lock(&ss_lock);
	n = snprintf(buf, size, "lpm_mon %s:", lpm_mon_types[lpm_mon_now]);
	for (uint32_t at = 0; at < 0x90u && n > 0 && (size_t)n < size; at += 4u) {
		uint32_t w = 0;

		(void)ss_rd(ss_vx, at, &w);
		n += snprintf(buf + n, size - (size_t)n, " %x", w);
	}
	lck_mtx_unlock(&ss_lock);
	return n < 0 ? 0 : MIN((size_t)n, size - 1);
}

size_t
hakios_soc_cx_watch(bool start, char *buf, size_t size)
{
	uint32_t w0 = 0, w1 = 0, logsize, lines = 0, zero = 0, at = 8u;
	uint32_t held[VX_DRVS] = { 0 }, top[VX_DRVS] = { 0 };
	int n;

	lck_mtx_lock(&ss_lock);
	ss_map();
	if (ss_vx == 0 || hakios_aop_message == NULL) {
		lck_mtx_unlock(&ss_lock);
		return 0;
	}
	if (start) {
		char ask[96];

		if (lpm_mon == 0) {
			ss_vx_asked = false;
			lck_mtx_unlock(&ss_lock);
			return 0;
		}
		ss_vx_asked = true;
		lpm_mon_now = lpm_mon == 2 ? lpm_mon_next++ % LPM_MON_TYPES : 0;
		(void)snprintf(ask, sizeof(ask), "{class: lpm_mon, type: %s, dur: 1000, flush: 5, ts_adj: 1}", lpm_mon_types[lpm_mon_now]);
		(void)hakios_aop_message(ask);
		lck_mtx_unlock(&ss_lock);
		return 0;
	}
	if (!ss_vx_asked || lpm_mon_now != 0) {
		lck_mtx_unlock(&ss_lock);
		return 0;	/* (none asked, or another monitor's window: hakios_soc_lpm_mon_raw()) */
	}
	if (!ss_rd(ss_vx, 0, &w0) || !ss_rd(ss_vx, 4u, &w1)) {
		lck_mtx_unlock(&ss_lock);
		return 0;
	}
	logsize = (w0 >> 8) & 0xffu;
	for (uint32_t l = 0; l < logsize && at + 4u * (1u + VX_WORDS) <= VX_SIZE; l++) {
		uint32_t ts = 0, any = 0;

		if (!ss_rd(ss_vx, at, &ts) || ts == 0) {
			break;
		}
		at += 4u;
		for (uint32_t k = 0; k < VX_WORDS; k++, at += 4u) {
			uint32_t word4 = 0;

			(void)ss_rd(ss_vx, at, &word4);
			for (uint32_t j = 0; j < 4u && 4u * k + j < VX_DRVS; j++) {
				uint32_t v = (word4 >> (8u * j)) & 0xffu;

				any |= v;
				held[4u * k + j] += v != 0;
				top[4u * k + j] = MAX(top[4u * k + j], v);
			}
		}
		lines++;
		zero += any == 0;
	}
	lck_mtx_unlock(&ss_lock);
	n = snprintf(buf, size, "CX held while asleep (the AOP's monitor: %u lines of %u ms, %u with no vote):", lines,
	    w1 & 0xffffu, zero);
	for (uint32_t j = 0; j < VX_DRVS && n > 0 && (size_t)n < size; j++) {
		if (held[j]) {
			n += snprintf(buf + n, size - (size_t)n, " %s %u/%u", vx_drv[j], held[j], top[j]);
		}
	}
	if (n > 0 && (size_t)n < size && zero == lines) {
		n += snprintf(buf + n, size - (size_t)n, " none");
	}
	return n < 0 ? 0 : MIN((size_t)n, size - 1);
}

static void
ss_thread(__unused void *arg, __unused wait_result_t wr)
{
	thread_set_thread_name(current_thread(), "rpmh-stats");
	for (;;) {
		lck_mtx_lock(&ss_lock);
		ss_sample();
		lck_mtx_unlock(&ss_lock);
		assert_wait_timeout((event_t)&ss_logged, THREAD_UNINT, LOG_SECONDS, NSEC_PER_SEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static int
rpmh_stats_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int error;

	if (!hakios_board_has(HAKIOS_HAS_SOC_SLEEP)) {
		return ENODEV;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, ss_text, sizeof(ss_text));
	}
	lck_mtx_lock(&ss_lock);
	ss_snapshot();
	error = SYSCTL_OUT(req, ss_text, strlen(ss_text) + 1);
	lck_mtx_unlock(&ss_lock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rpmh_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, rpmh_stats_sysctl, "A",
    "the AOP's sleep records (aosd, cxsd), DDR's time per frequency and votes per DRV, who held CX, the APSS RSC's slots");

static void
ss_log_describe(void)
{
	uint32_t first = ss_logged > LOG_SAMPLES ? ss_logged - LOG_SAMPLES : 0;
	int at = 0;
	int64_t off_ma = 0;
	uint32_t off_n = 0;

	at += snprintf(ss_log_text + at, sizeof(ss_log_text) - (size_t)at,
	    "every %u s: t(s) mA mV charger | aosd +n +ms | cxsd +n +ms | ddr: MHz of most time (%% of it)\n", LOG_SECONDS);
	for (uint32_t k = first + 1; k < ss_logged && at < (int)sizeof(ss_log_text) - 100; k++) {
		const struct ss_sample *a = &ss_log[(k - 1u) % LOG_SAMPLES], *b = &ss_log[k % LOG_SAMPLES];
		uint64_t grew = 0, best = 0;
		uint32_t best_mhz = 0;

		for (uint32_t f = 0; f < ss_freqs; f++) {
			uint64_t d = b->freq_ticks[f] >= a->freq_ticks[f] ? b->freq_ticks[f] - a->freq_ticks[f] : 0;
			grew += d;
			if (d > best) {
				best = d;
				best_mhz = ss_freq_mhz[f];
			}
		}
		at += snprintf(ss_log_text + at, sizeof(ss_log_text) - (size_t)at,
		    "%u %d %d %d | %u %llu | %u %llu | %u (%llu%%)\n",
		    b->t, b->ma, b->mv, b->charger, b->count[0] - a->count[0], (b->ticks[0] - a->ticks[0]) / AOP_TICKS_PER_MS,
		    b->count[1] - a->count[1], (b->ticks[1] - a->ticks[1]) / AOP_TICKS_PER_MS, best_mhz,
		    grew ? best * 100ull / grew : 0ull);
		if (!b->charger) {
			off_ma += b->ma;
			off_n++;
		}
	}
	if (at < (int)sizeof(ss_log_text) - 100) {
		snprintf(ss_log_text + at, sizeof(ss_log_text) - (size_t)at,
		    "%u samples; without a charger: %u, mean %lld mA\n",
		    ss_logged > first ? ss_logged - first : 0u, off_n, off_n ? off_ma / (int64_t)off_n : 0ll);
	}
}

static int
rpmh_log_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int error;

	if (!hakios_board_has(HAKIOS_HAS_SOC_SLEEP)) {
		return ENODEV;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, ss_log_text, sizeof(ss_log_text));
	}
	lck_mtx_lock(&ss_lock);
	ss_log_describe();
	error = SYSCTL_OUT(req, ss_log_text, strlen(ss_log_text) + 1);
	lck_mtx_unlock(&ss_lock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rpmh_log, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, rpmh_log_sysctl, "A",
    "every 30 s: battery mA/mV/charger, aosd and cxsd growth, the DDR frequency the time went to");

static void
ss_start(void)
{
	thread_t thread;

	if (kernel_thread_start(ss_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
keep_start(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on = 1, sets = 1;

	PE_parse_boot_argn("ddr_floor", &on, sizeof(on));
	PE_parse_boot_argn("rpmh_sets", &sets, sizeof(sets));
	PE_parse_boot_argn("rpmh_sleep_probe", &keep_probe_mhz, sizeof(keep_probe_mhz));
	/* usb_sleep_vote=0: USB's votes active-only, as before; 1 (default) the USB path's alone; 2 with the least DDR */
	PE_parse_boot_argn("usb_sleep_vote", &usb_sleep_vote, sizeof(usb_sleep_vote));
	keep_probe_mhz = MIN(keep_probe_mhz, 3196u);
	rsc_base = ml_io_map(board->rpmh.rsc, 0x10000);
	rsc_tcs_off = board->rpmh.tcs_offset;
	if (rsc_base == 0) {
		return;
	}
	lck_mtx_lock(&keep_lock);
	keep_mc0 = keep_slot("MC0");
	keep_sh0 = keep_slot("SH0");
	keep_acv = keep_slot("ACV");
	for (unsigned i = 0; i < KEEP_LOADER; i++) {
		keep_loader_slot[i] = keep_slot(keep_loader[i].bcm);
	}
	lck_mtx_unlock(&keep_lock);
	tell("ddr: rsc drv 2 config %#x (tcs %u, cmds %u), solver %#x\n",
	    rd(rsc_base + 0x0cu), (rd(rsc_base + 0x0cu) >> 12) & 0x3fu,
	    (rd(rsc_base + 0x0cu) >> 27) & 0x1fu, rd(rsc_base + 0x04u));
	tell("ddr: MC0 unit %u width %u, SH0 unit %u width %u: DDR 547/2092/3196 MHz = %u/%u/%u, LLCC 300/806 = %u/%u\n",
	    keep_mc0 >= 0 ? keep[keep_mc0].unit : 0, keep_mc0 >= 0 ? keep[keep_mc0].width : 0,
	    keep_sh0 >= 0 ? keep[keep_sh0].unit : 0, keep_sh0 >= 0 ? keep[keep_sh0].width : 0,
	    keep_mhz(keep_mc0, 547), keep_mhz(keep_mc0, 2092), keep_mhz(keep_mc0, 3196),
	    keep_mhz(keep_sh0, 300), keep_mhz(keep_sh0, 806));
	if (!on || keep_mc0 < 0 || keep_sh0 < 0 || keep[keep_mc0].unit == 0 || keep[keep_sh0].unit == 0) {
		floor_describe();
		tell("ddr: no floor (ddr_floor=%u, MC0 %d, SH0 %d): the boot loader's votes stay\n", on, keep_mc0, keep_sh0);
		return;
	}
	keep_on = true;
	keep_sets = sets != 0;
	(void)hakios_rpmh_bw(HAKIOS_RPMH_CPU, "ACV", 0, BCM_ACV_APPS);
	(void)hakios_rpmh_bw(HAKIOS_RPMH_CPU, "SN0", 1, 1);
	(void)hakios_rpmh_bw(HAKIOS_RPMH_CPU, "SH1", 0, 1);
	lck_mtx_lock(&keep_lock);
	keep_loader_set(HAKIOS_RPMH_CPU, true);
	(void)keep_flush();
	lck_mtx_unlock(&keep_lock);
	floor_display_set(true);
	floor_usb_set();
	floor_set(2092, 806);
	tell("ddr: floor %s\n", floor_line);
	if (keep_sets) {
		arc_default_start();
	}
}

bool
hakios_soc_sleep_quiesce(void)
{
	uint32_t a[2 + KEEP_LOADER], v[2 + KEEP_LOADER];
	unsigned n = 2;
	const char *problem;

	if (!keep_on && !__atomic_load_n(&arc_ready, __ATOMIC_ACQUIRE)) {
		return false;
	}
	arc_disarm();
	if (!keep_on || rsc_base == 0 || keep_mc0 < 0 || keep_sh0 < 0) {
		return false;
	}
	a[0] = keep[keep_mc0].address;
	v[0] = BCM_VOTE(210, 9936);
	a[1] = keep[keep_sh0].address;
	v[1] = BCM_VOTE(160, 7570);
	for (unsigned i = 0; i < KEEP_LOADER; i++) {
		if (keep_loader_slot[i] >= 0) {
			a[n] = keep[keep_loader_slot[i]].address;
			v[n++] = BCM_VOTE(keep_loader[i].ab, keep_loader[i].ib);
		}
	}
	keep_on = false;
	if (keep_sets) {
		wr(SET_REG(KEEP_SLEEP_TCS, 0x1cu), 0);
		wr(SET_REG(KEEP_WAKE_TCS, 0x1cu), 0);
		keep_sets = false;
	}
	problem = hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, a, v, n);
	tell("ddr: the boot loader's memory and NoC votes back for the loader (%u): %s\n", n,
	    problem == NULL ? "done" : problem);
	return true;
}

void
hakios_soc_sleep_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t sleep_on = 1;

	if (!hakios_board_has(HAKIOS_HAS_SOC_SLEEP) || board == NULL ||
	    board->rpmh.rsc == 0 || board->rpmh.cmd_db == 0 || board->rpmh.cmd_db_size == 0) {
		return;
	}
	PE_parse_boot_argn("rpmh_sleep", &sleep_on, sizeof(sleep_on));
	if (sleep_on != 0) {
		keep_start();
	} else {
		floor_describe();
		tell("rpmh: soc-sleep disabled (rpmh_sleep=0)\n");
	}
	if (board->rpmh.sleep_stats != 0) {
		ss_start();
	}
}

/* ---- MMCX and MXC: the display's and the cameras' claims (above, at mm[]) ------------------------------------ */

/* the clock controllers in MMCX's power domain may be read: MMCX voted above 0 (or not managed here) */
static bool
mm_regs_powered(void)
{
	return !mm_ready || __atomic_load_n(&mm[MM_MMCX].sent, __ATOMIC_ACQUIRE) != 0;
}

/* the addresses and the boot loader's levels, once (under rsc_lock()); false: not managed, the votes as they are */
static bool
mm_init_locked(void)
{
	if (mm_ready || mm_failed) {
		return mm_ready;
	}
	for (unsigned i = 0; i < MM_RAILS; i++) {
		uint16_t levels[16];
		unsigned count = 0, kind = 0;
		uint32_t status;

		mm[i].address = rpmh_db_find(mm_names[i], levels, &count, &kind);
		if (mm[i].address == 0 || kind != CMD_DB_ARC || !rpmh_read(mm[i].address, &mm[i].display, &status) ||
		    mm[i].display >= count) {
			tell("rpmh: %s cannot be read: MMCX and MXC left as the boot loader voted them\n", mm_names[i]);
			mm_failed = true;
			return false;
		}
		mm[i].sent = mm[i].display;
	}
	tell("rpmh: MMCX and MXC voted for their users: the display's levels %u and %u (the boot loader's)\n",
	    mm[MM_MMCX].display, mm[MM_MXC].display);
	mm_ready = true;
	return true;
}

/*
 * Send rail i's vote, the larger claim, where it changed (under rsc_lock(), or on the way out with the other
 * cores stopped), and have the sleep driver's wake and sleep entries follow it. MMCX goes up before the
 * display or a camera powers anything, and down only after.
 */
static bool
mm_send_locked(unsigned i)
{
	uint32_t vote = MAX(mm_display ? mm[i].display : 0, mm[i].camera);

	if (vote == mm[i].sent) {
		return true;
	}
	if (hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, &mm[i].address, &vote, 1) != NULL) {
		return false;
	}
	__atomic_store_n(&mm[i].sent, vote, __ATOMIC_RELEASE);
	for (uint32_t n = 0; n < arc_n; n++) {
		if (arc[n].address == mm[i].address) {
			arc_floor[n] = arc_sleep_cfg[n] = arc[n].wake = arc[n].sleep = vote;
			wr(SET_REG(ARC_WAKE_TCS, 0x38u + 20u * n), vote);
			wr(SET_REG(ARC_SLEEP_TCS, 0x38u + 20u * n), vote);
			ss_barrier();
		}
	}
	return true;
}

/* the display's claim: on before it is powered up, off once it is powered down */
static void
mm_display_set(bool on)
{
	bool ok = true;

	if (rsc_base == 0) {
		return;
	}
	rsc_lock();
	if (mm_init_locked() && mm_display != on) {
		mm_display = on;
		/* up: MXC first (the PLLs' rail), then MMCX; down the other way round */
		for (unsigned k = 0; k < MM_RAILS; k++) {
			ok = mm_send_locked(on ? MM_RAILS - 1u - k : k) && ok;
		}
		if (on) {
			mm_raises++;
		} else {
			mm_drops++;
		}
		if (!ok) {
			tell("rpmh: the display's MMCX/MXC claim %s: a vote not sent\n", on ? "raised" : "dropped");
		}
	}
	rsc_unlock();
}

/*
 * On the way back to the loader or out of a panic (one core, interrupts off), before the display is put
 * back on for the loader: the display's claim again, without the lock (whoever held it may never let it go).
 */
void hakios_display_rails_leaving(void);

void
hakios_display_rails_leaving(void)
{
	if (!mm_ready || mm_display || rsc_base == 0) {
		return;
	}
	mm_display = true;
	(void)mm_send_locked(MM_MXC);
	(void)mm_send_locked(MM_MMCX);
}

/* kern.hakios.mm_rails: the claims and what is sent */
static int
mm_rails_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char text[320];
	int at = 0;

	if (!mm_ready) {
		at = snprintf(text, sizeof(text), "not managed (%s)\n", mm_failed ? "a rail could not be read" :
		    "the display has not powered down yet");
	} else {
		for (unsigned i = 0; i < MM_RAILS; i++) {
			at += snprintf(text + at, sizeof(text) - (size_t)at, "%s: sent %u; display %s (%u), camera/video %u\n",
			    mm_names[i], mm[i].sent, mm_display ? "claims" : "gave up", mm[i].display, mm[i].camera);
		}
		at += snprintf(text + at, sizeof(text) - (size_t)at, "display drops %llu, raises %llu\n",
		    (unsigned long long)mm_drops, (unsigned long long)mm_raises);
	}
	return SYSCTL_OUT(req, text, (size_t)at + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, mm_rails, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, mm_rails_sysctl, "A",
    "MMCX and MXC: the display's and the cameras' claims, and the vote sent");

/* ---- the cameras' votes (camera-sm8450, video-iris2: board/camera_sm8450.c, camera_icp.c, iris.c) ---------- */

static LCK_MTX_DECLARE(cam_power_lock, &soc_sleep_lck_grp);
static unsigned cam_power_clients;
static bool cam_power_ready;
static struct cam_arc_vote {
	uint32_t address, saved;
	bool changed;
} cam_mmcx, cam_mxc;

bool
hakios_cam_rails_ready(void)
{
	return rsc_base != 0;
}

/*
 * AVERAGE bytes a second for CLIENT, 0 for none any more, and 3 GB/s at the peak (the live tree's camnoc-axi-min-ib-bw): in
 * the shared BCM slots, so a camera client's release keeps the display's and DDR's votes.
 */
#define CAM_BANDWIDTH           1000000000ull   /* before a session says what it writes, and the video codec's */
static bool
cam_bandwidth(unsigned client, uint64_t average)
{
	const bool on = average != 0;
	static const struct {
		const char *name;
		uint32_t buswidth, channels;
	} paths[] = {
		{ "CN0", 0, 0 }, { "MM1", 0, 0 }, { "MM0", 32, 2 },
		{ "SH0", 16, 4 }, { "MC0", 4, 4 },
	};
	bool ok = true;

	lck_mtx_lock(&keep_lock);
	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		int slot = keep_slot(paths[i].name);
		uint32_t ab = 0, ib = 0;

		if (slot < 0 || (on && paths[i].buswidth && (!keep[slot].unit || !keep[slot].width))) {
			ok = false;
			break;
		}
		if (on && paths[i].buswidth) {
			/* bytes a second, scaled by the node's width and the command database's units */
			uint64_t unit = (uint64_t)paths[i].buswidth * keep[slot].unit;

			ab = (uint32_t)MIN(average * keep[slot].width / (unit * paths[i].channels), 0x3fffull);
			ib = (uint32_t)MIN(3000000000ull * keep[slot].width / unit, 0x3fffull);
		} else if (on) {
			ib = 1;
		}
		keep[slot].ab[client] = ab;
		keep[slot].ib[client] = ib;
	}
	ok = keep_flush() && ok;
	lck_mtx_unlock(&keep_lock);
	return ok;
}

/* An ARC resource raised to NOM (level 256) or more, never lowered; given back as it was read. */
static bool
cam_arc(const char *name, struct cam_arc_vote *saved, bool on)
{
	bool ok = false;
	uint32_t vote = saved->saved;

	if (!on && !saved->changed) {
		return true;
	}
	rsc_lock();
	if (mm_init_locked()) {
		/* the claim (mm[]): NOM or more while a client has it, the display's claim kept apart */
		unsigned i = strcmp(name, mm_names[MM_MMCX]) == 0 ? MM_MMCX : MM_MXC;
		uint16_t levels[16];
		unsigned count = 0, kind = 0, level = 0;

		if (on) {
			(void)rpmh_db_find(name, levels, &count, &kind);
			while (level < count && levels[level] < 256) {
				level++;
			}
			if (level == count) {
				goto out;
			}
		}
		mm[i].camera = on ? level : 0;
		saved->changed = true;
		ok = mm_send_locked(i);
		if (ok) {
			saved->changed = on;
		}
		goto out;
	}
	if (on) {
		uint16_t levels[16];
		unsigned count = 0, kind = 0, level = 0;
		uint32_t status;

		saved->address = rpmh_db_find(name, levels, &count, &kind);
		while (level < count && levels[level] < 256) {
			level++;
		}
		if (!saved->address || kind != CMD_DB_ARC || level == count ||
		    !rpmh_read(saved->address, &saved->saved, &status) || saved->saved >= count) {
			goto out;
		}
		vote = MAX(level, saved->saved);
	}
	saved->changed = true;          /* (a command that timed out is still given back) */
	ok = hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, &saved->address, &vote, 1) == NULL;
	if (ok) {
		hakios_rpmh_arc_active(saved->address, vote);
		saved->changed = on;
	}
out:
	rsc_unlock();
	return ok;
}

/*
 * MMCX feeds the Titan GDSCs, MXC the camera clock controller's PLLs (camcc-waipio.c has cam_cc_pll0 at
 * 1200 MHz above VDD_LOW's 1066 MHz: SVS_L1 or more). The first client takes them, the last gives them back.
 */
bool
hakios_cam_power_vote(struct hakios_cam_power *saved, unsigned client, bool on)
{
	const unsigned bit = 1u << client;
	bool ok = true;

	if (client != HAKIOS_RPMH_CAMERA && client != HAKIOS_RPMH_IRIS && client != HAKIOS_RPMH_ICP) {
		return false;
	}
	lck_mtx_lock(&cam_power_lock);
	if (on) {
		if ((cam_power_clients & bit) || (cam_power_clients && !cam_power_ready)) {
			ok = false;
			goto out;
		}
		saved->claimed = true;
		if (cam_power_clients == 0) {
			cam_power_ready = cam_arc("mmcx.lvl", &cam_mmcx, true) && cam_arc("mxc.lvl", &cam_mxc, true);
		}
		cam_power_clients |= bit;
		ok = cam_power_ready;
		if (ok) {
			saved->bandwidth_attempted = true;
			ok = cam_bandwidth(client, CAM_BANDWIDTH);
		}
	} else if (saved->claimed) {
		ok = !saved->bandwidth_attempted || cam_bandwidth(client, 0);
		saved->bandwidth_attempted = !ok;
		if (cam_power_clients == bit) {
			/* no new client after a restore that did not finish, until a cleanup retries it */
			bool mxc_ok;

			cam_power_ready = false;
			mxc_ok = cam_arc("mxc.lvl", &cam_mxc, false);
			ok = cam_arc("mmcx.lvl", &cam_mmcx, false) && mxc_ok && ok;
		}
		if (ok) {
			cam_power_clients &= ~bit;
			saved->claimed = false;
		}
	}
out:
	lck_mtx_unlock(&cam_power_lock);
	return ok;
}

/* The bandwidth of a client that has its power: AVERAGE bytes a second (the peak's stays). */
bool
hakios_cam_bandwidth_vote(const struct hakios_cam_power *saved, unsigned client, uint64_t average)
{
	bool ok;

	lck_mtx_lock(&cam_power_lock);
	ok = saved->claimed && saved->bandwidth_attempted && cam_bandwidth(client, MAX(average, CAM_BANDWIDTH));
	lck_mtx_unlock(&cam_power_lock);
	return ok;
}

/* A VRM's active request: voltage, enable and mode at +0, +4 and +8 (the reply words carry other bits too). */
static bool
cam_rail_read(uint32_t address, int mode, struct hakios_cam_rail *rail)
{
	uint32_t status;
	bool ok = rpmh_read(address, &rail->voltage, &status) && rpmh_read(address + 4, &rail->enable, &status) &&
	    (mode < 0 || rpmh_read(address + 8, &rail->mode, &status));

	rail->voltage &= 0x1fffu;
	rail->enable &= 1u;
	rail->mode &= 7u;
	return ok;
}

/* A sensor supply switched on at mv (and mode, unless < 0), or given back as it was read: 0 or an errno. */
int
hakios_cam_rail_vote(const char *name, uint32_t mv, int mode, struct hakios_cam_rail *saved, bool on)
{
	struct hakios_cam_rail actual = { 0 };
	int error = EIO;

	if (!hakios_cam_rails_ready()) {
		return ENODEV;
	}
	if (!on && !saved->changed) {
		return 0;
	}
	rsc_lock();
	if (on) {
		uint16_t levels[16];
		unsigned count = 0, kind = 0;

		saved->address = rpmh_db_find(name, levels, &count, &kind);
		if (kind != CMD_DB_VRM || saved->address == 0 || (saved->address & 15)) {
			error = ENODEV;
			goto out;
		}
		if (!cam_rail_read(saved->address, mode, saved) || saved->voltage > 6000) {
			goto out;
		}
		if (saved->enable) {
			/* switched on already: kept, with what it was set to */
			error = saved->voltage == mv && (mode < 0 || saved->mode == (uint32_t)mode) ? 0 : EBUSY;
			goto out;
		}
	}
	{
		uint32_t address = saved->address;
		uint32_t settings[] = { address, address + 8 };
		uint32_t values[] = { on ? mv : saved->voltage, on ? (uint32_t)mode : saved->mode };
		uint32_t enable_address = address + 4, enable = on ? 1 : saved->enable;
		unsigned settings_count = mode < 0 ? 1 : 2;
		bool written;

		if (on) {
			saved->changed = true;  /* (a request that timed out may still have been taken) */
			written = hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, settings, values, settings_count) == NULL &&
			    hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, &enable_address, &enable, 1) == NULL;
		} else {
			written = hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, &enable_address, &enable, 1) == NULL &&
			    hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, settings, values, settings_count) == NULL;
		}
		/* a VRM switched off may still report its last settings: the enable read back has to agree */
		if (written && cam_rail_read(address, mode, &actual) && actual.enable == enable &&
		    (!on || (actual.voltage == mv && (mode < 0 || actual.mode == (uint32_t)mode)))) {
			saved->changed = on;
			error = 0;
		} else {
			tell("cam: RPMh %s %s failed (read %u mV, enable %u, mode %u)\n", name, on ? "acquire" : "restore",
			    actual.voltage, actual.enable, actual.mode);
		}
	}
out:
	rsc_unlock();
	return error;
}

/*
 * The panel's own supplies (board: backlight { panel-supplies }), switched with the panel's power by board/backlight.c as
 * Android's dsi_panel_power_on/off: on at their set point (and mode, unless 0xff) before the panel's reset and
 * on-commands, off after its sleep commands and reset. leaving: on the run's or a panic's way out (one core, interrupts
 * off), without the lock. True: RPMh took the request and reads it back so.
 */
bool hakios_panel_supply(const char *name, uint32_t mv, uint32_t mode, bool on, bool leaving);

bool
hakios_panel_supply(const char *name, uint32_t mv, uint32_t mode, bool on, bool leaving)
{
	struct hakios_cam_rail actual = { 0 };
	uint16_t levels[16];
	unsigned count = 0, kind = 0;
	uint32_t address, enable = on ? 1 : 0;
	bool ok = false;

	if (rsc_base == 0) {
		return false;
	}
	if (!leaving) {
		rsc_lock();
	}
	address = rpmh_db_find(name, levels, &count, &kind);
	if (kind == CMD_DB_VRM && address != 0 && (address & 15) == 0) {
		uint32_t settings[] = { address, address + 8 }, values[] = { mv, mode }, enable_address = address + 4;
		int read_mode = mode == 0xff ? -1 : (int)mode;

		ok = (!on || hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, settings, values, mode == 0xff ? 1 : 2) == NULL) &&
		    hakios_rpmh_send_rsc(rsc_base, rsc_tcs_off, &enable_address, &enable, 1) == NULL &&
		    cam_rail_read(address, read_mode, &actual) && actual.enable == enable &&
		    (!on || (actual.voltage == mv && (read_mode < 0 || actual.mode == mode)));
	}
	if (!leaving) {
		rsc_unlock();
	}
	return ok;
}
