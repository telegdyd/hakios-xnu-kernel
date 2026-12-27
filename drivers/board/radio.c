/*
 * SM8450 shared WLAN/BT power for the QCA6490, R4 coexistence contract.
 *
 * The QCA6490's RPMh rails are retained for the whole boot: this file never
 * votes any of them off, including on failure, down or the terminal panic
 * path. One logical owner exists for each of WLAN (PCIe) and BT (QUP2 UART).
 * Normal transitions share one sleepable transition mutex; each RPMh
 * transaction takes the shared bounded RSC lock and releases it before any
 * discharge/settle wait. Register accesses go through the guarded SEA-safe
 * accessors and no register is mapped until a caller asks for a transition.
 *
 * GPIOs (QCA6490 wiring): WLAN_EN 80, BT_EN 81, SW_CTRL 82, XO_CLK 204.
 * TLMM and the RPMh RSC/cmd-db addresses come from hakios_board().
 *
 * Lock order: transition_lock -> hakios_rsc_lock (one transaction only).
 * Panic quiesce is a separate terminal path and never takes either lock.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/board/radio.h>

#include "board.h"
#include "time.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern lck_mtx_t hakios_rsc_lock;
extern int hakios_mmio_try_read32(const volatile void *, unsigned *) __attribute__((weak));
extern int hakios_mmio_try_write32(volatile void *, unsigned) __attribute__((weak));
extern void loader_log_putc(char) __attribute__((weak));

#define MAP_IO(pa, size) ml_io_map_unmappable((pa), (size), VM_WIMG_IO)
#define MAP_IO_WCOMB(pa, size) ml_io_map_unmappable((pa), (size), VM_WIMG_WCOMB)

/* Board data fills these from wifi { pins } and bluetooth { enable-gpio, sw-ctrl, xo-clk } at first use; the
 * QCA6490 defaults let the cached panic path work before any normal transition mapped TLMM. */
static unsigned wlan_en_pin = 80u, bt_en_pin = 81u, sw_ctrl_pin = 82u, xo_clk_pin = 204u;
#define WLAN_EN_PIN     wlan_en_pin
#define BT_EN_PIN       bt_en_pin
#define SW_CTRL_PIN     sw_ctrl_pin
#define XO_CLK_PIN      xo_clk_pin
#define IN_PIN(n)       ((n) * 0x1000u)
#define TLMM_SIZE       0x100000u
#define RSC_SIZE        0x10000u

#define TCS_STRIDE      0x2a0u
#define TCS_OWN_SLOT    2u
#define TCS_SHARED_SLOT 0u

#define CHECK(call) do { int e_ = (call); if (e_) return e_; } while (0)

static vm_offset_t tlmm, db, rsc;
static unsigned db_size, tcs_base, ncpt;
static unsigned tcs_slot = TCS_OWN_SLOT;
#define TCS_SLOT tcs_slot
#define TCS_BIT (1u << tcs_slot)
#define TCS(reg) (tcs_base + tcs_slot * TCS_STRIDE + (reg))

/*
 * Per-boot state. `owners` is the logical owner bits; `uncertain` records a
 * half whose enable pin could not be confirmed low after a failed transition.
 * `tcs_poisoned` and a rail's `uncertain` quarantine an RPMh state whose
 * transaction may not have completed; `xo_uncertain` records a failed XO
 * cleanup. A normal down clears only a half's confirmed owner/uncertain bits.
 */
static unsigned owners, uncertain;
static bool tcs_owned, tcs_poisoned, xo_uncertain;
static bool terminal;

static struct {
	const char *name;
	unsigned mv, address;
	bool held, uncertain;
} rails[] = {
	{ "smpe2", 1012, 0, false, false },
	{ "smpb11", 966, 0, false, false },
	{ "smpb10", 1800, 0, false, false },
	{ "smpc1", 1900, 0, false, false },
	{ "smpb12", 1350, 0, false, false },
	{ "ldoe7", 2800, 0, false, false },
};
#define RAIL_COUNT (sizeof(rails) / sizeof(rails[0]))

static LCK_GRP_DECLARE(radio_group, "hakios-radio");
static LCK_MTX_DECLARE(transition_lock, &radio_group);

static bool
radio_terminal(void)
{
	return __atomic_load_n(&terminal, __ATOMIC_ACQUIRE);
}

static void say(const char *format, ...) __printflike(1, 2);
static void
say(const char *format, ...)
{
	char line[320];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	printf("%s", line);
	if (loader_log_putc) for (const char *p = line; *p; p++) loader_log_putc(*p);
}

static int
rd(vm_offset_t a, unsigned *v)
{
	if (!a || !v || (a & 3)) return EINVAL;
	if (!hakios_mmio_try_read32) return ENOTSUP;
	return hakios_mmio_try_read32((const volatile void *)a, v);
}

static int
wr(vm_offset_t a, unsigned v)
{
	if (!a || (a & 3)) return EINVAL;
	if (!hakios_mmio_try_write32) return ENOTSUP;
	return hakios_mmio_try_write32((volatile void *)a, v);
}

static int
gpio(unsigned pin, bool high)
{
	unsigned config, io;

	CHECK(rd(tlmm + IN_PIN(pin), &config));
	CHECK(rd(tlmm + IN_PIN(pin) + 4, &io));
	/* Preserve other bits; Gunyah requires STR Wn rather than STR WZR. */
	CHECK(wr(tlmm + IN_PIN(pin) + 4, (io & ~2u) | (high ? 2u : 0)));
	return wr(tlmm + IN_PIN(pin), (7u << 6) | (1u << 9) |
	    ((config & (1u << 11)) ? (1u << 12) : 0));
}

/* The pin's input level, the same bit pcie.c reads for its wake lines. */
static int
gpio_level(unsigned pin, bool *high)
{
	unsigned io;

	CHECK(rd(tlmm + IN_PIN(pin) + 4, &io));
	*high = (io & 1u) != 0;
	return 0;
}

static int
db16(unsigned off, unsigned *v)
{
	unsigned word;

	if (db_size < 4 || (off & 1) || off > db_size - 2 || (off & ~3u) > db_size - 4) return EINVAL;
	CHECK(rd(db + (off & ~3u), &word));
	*v = (word >> (8 * (off & 2))) & 0xffff;
	return 0;
}

static int
resource(const char *name, unsigned *address)
{
	unsigned key[2] = { 0 }, magic;

	if (db_size < 144) return ENODEV;
	for (unsigned i = 0; name[i] && i < 8; i++)
		key[i / 4] |= (unsigned)(unsigned char)name[i] << (8 * (i % 4));
	CHECK(rd(db + 4, &magic));
	if (magic != 0x0c0330db) return ENODEV;
	for (unsigned s = 0; s < 8; s++) {
		unsigned id, header, count, a, b, addr;

		CHECK(db16(8 + 16 * s, &id));
		CHECK(db16(10 + 16 * s, &header));
		CHECK(db16(14 + 16 * s, &count));
		if (id != 4) continue; /* VRM, not ARC or BCM */
		if (count > 1024 || header > db_size - 144 || count > (db_size - 144 - header) / 24) return EINVAL;
		for (unsigned j = 0; j < count; j++) {
			unsigned e = 144 + header + 24 * j;

			CHECK(rd(db + e, &a));
			CHECK(rd(db + e + 4, &b));
			if (a != key[0] || b != key[1]) continue;
			CHECK(rd(db + e + 16, &addr));
			if (!addr || (addr & 15)) return EINVAL;
			*address = addr;
			return 0;
		}
	}
	return ENOENT;
}

static int
tcs_idle(unsigned slot)
{
	unsigned base = tcs_base + slot * TCS_STRIDE, idle, control, enabled, waited;

	CHECK(rd(rsc + base + 0x18, &idle));
	CHECK(rd(rsc + base + 0x14, &control));
	CHECK(rd(rsc + base + 0x1c, &enabled));
	CHECK(rd(rsc + base + 0x10, &waited));
	/* ABL leaves completed ACTIVE requests triggered (idle=1). Unwaited
	 * commands have status 0x101, not the waited response's 0x10101. The
	 * no-delay boot reaches this before touch/audio have recycled TCS0.
	 * Keep refusing armed sleep/wake requests and incomplete responses. */
	if (!idle || idle == ~0u || ((control & (1u << 24)) && !(control & (1u << 16))) || (enabled >> ncpt)) return EBUSY;
	for (unsigned c = 0; c < ncpt; c++) if (enabled & (1u << c)) {
		unsigned status;

		CHECK(rd(rsc + base + 0x3c + 20 * c, &status));
		unsigned complete = waited & (1u << c) ? 0x10100u : 0x100u;
		if (status == ~0u || (status & complete) != complete) return EBUSY;
	}
	return 0;
}

static int
claim_tcs(void)
{
	unsigned id, config;

	CHECK(rd(rsc, &id));
	CHECK(rd(rsc + 0x0c, &config));
	ncpt = (config >> 27) & 31;
	if (((id >> 16) & 255) < 1 || ((id >> 16) & 255) > 2 || config == ~0u ||
	    ((config >> 12) & 63) < 7 || ncpt < 3 || ncpt > 16) return ENODEV;
	/* Other in-tree SM8450 clients use slot 0. Never steal an armed sleep/wake
	 * slot, nor an outstanding ACTIVE request matching one of our rails. */
	for (unsigned s = 0; s < 3; s++) {
		unsigned enabled;
		int idle_error;

		CHECK(rd(rsc + tcs_base + s * TCS_STRIDE + 0x1c, &enabled));
		idle_error = tcs_idle(s);
		if (!idle_error) continue;
		if (idle_error != EBUSY) return idle_error;
		for (unsigned c = 0; c < ncpt; c++) if (enabled & (1u << c)) {
			unsigned a;

			CHECK(rd(rsc + tcs_base + s * TCS_STRIDE + 0x34 + 20 * c, &a));
			for (unsigned i = 0; i < RAIL_COUNT; i++)
				if ((a & ~15u) == rails[i].address) return EBUSY;
		}
	}
	CHECK(tcs_idle(TCS_SLOT));
	tcs_owned = true;
	return 0;
}

static int
tcs_sync(unsigned off, unsigned v)
{
	unsigned old, actual;

	CHECK(rd(rsc + off, &old));
	CHECK(wr(rsc + off, v));
	for (unsigned i = 0; i < 1000; i++) {
		CHECK(rd(rsc + off, &actual));
		if (actual == v) return 0;
		sleep_us(1);
	}
	return ETIMEDOUT;
}

static int vote_slot(unsigned index);

/* Bounded transaction lock shared with touch/audio; released before any wait outside the transaction. */
static int
vote(unsigned index)
{
	int error;

	for (unsigned tries = 0; !lck_mtx_try_lock(&hakios_rsc_lock); tries++) {
		if (tries == 1000) {
			say("radio: RSC sequencer lock busy for 100 ms\n");
			return EBUSY;
		}
		sleep_us(100);
	}
	error = vote_slot(index);
	lck_mtx_unlock(&hakios_rsc_lock);
	return error;
}

/* What the sequencer shows for the slot, on a vote that did not finish (all reads). */
static void
tcs_dump(const char *why)
{
	unsigned v[9] = { 0 };

	(void)rd(rsc + tcs_base + 0, &v[0]); (void)rd(rsc + tcs_base + 4, &v[1]);
	(void)rd(rsc + TCS(0x10), &v[2]); (void)rd(rsc + TCS(0x14), &v[3]); (void)rd(rsc + TCS(0x18), &v[4]);
	(void)rd(rsc + TCS(0x1c), &v[5]); (void)rd(rsc + TCS(0x30), &v[6]); (void)rd(rsc + TCS(0x3c), &v[7]);
	(void)rd(rsc + TCS(0x3c + 20), &v[8]);
	say("radio: TCS %u %s: irq enable %#x status %#x; wait %#x control %#x idle %#x enabled %#x; cmd0 msgid %#x status %#x, cmd1 status %#x\n",
	    tcs_slot, why, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]);
}

/* ON only: voltage at resource+0, then enable=1 at resource+4. Never votes a rail off.
 * Called with the slot's IRQ_ENABLE bit set (vote_slot). */
static int
vote_send(unsigned index)
{
	unsigned address = rails[index].address, count = 2;
	unsigned offsets[2] = { 0, 4 }, values[2] = { rails[index].mv, 1 };
	unsigned irq, idle, status, mask = (1u << count) - 1;

	CHECK(rd(rsc + tcs_base + 4, &irq));
	if (irq & TCS_BIT) return EIO;
	for (unsigned c = 0; c < count; c++) {
		CHECK(tcs_sync(TCS(0x30 + 20 * c), 0x10108));
		CHECK(tcs_sync(TCS(0x34 + 20 * c), address + offsets[c]));
		CHECK(tcs_sync(TCS(0x38 + 20 * c), values[c]));
	}
	CHECK(tcs_sync(TCS(0x10), mask));
	CHECK(tcs_sync(TCS(0x1c), mask));
	CHECK(tcs_sync(TCS(0x14), 1u << 16));
	/* Completion is polled in IRQ_STATUS, which latches only for this slot's IRQ_ENABLE bit. */
	CHECK(wr(rsc + TCS(0x14), (1u << 16) | (1u << 24)));
	bool done = false;
	for (unsigned us = 0; us < 100000; us += 50) {
		CHECK(rd(rsc + tcs_base + 4, &irq));
		CHECK(rd(rsc + TCS(0x18), &idle));
		done = (irq & TCS_BIT) && idle && idle != ~0u;
		for (unsigned c = 0; c < count; c++) {
			CHECK(rd(rsc + TCS(0x3c + 20 * c), &status));
			done &= status != ~0u && (status & 0x10100) == 0x10100;
		}
		if (done) break;
		sleep_us(50);
	}
	if (!done) { tcs_dump("timed out"); return ETIMEDOUT; }
	CHECK(tcs_sync(TCS(0x14), 0));
	CHECK(tcs_sync(TCS(0x1c), 0));
	CHECK(tcs_sync(TCS(0x10), 0));
	CHECK(wr(rsc + tcs_base + 8, TCS_BIT));
	tcs_poisoned = false;
	return 0;
}

/*
 * One rail's vote through the owned slot, under hakios_rsc_lock. The sequencer latches a slot's
 * IRQ_STATUS bit only while its IRQ_ENABLE bit is set (Linux rpmh-rsc enable_tcs_irq() for an
 * active TCS; board/rpmh.h does the same for TCS 0); without it a finished vote looks unfinished.
 * The bit is set for the transaction and the shared word put back as found; the GIC line stays
 * masked, as for rpmh.h's TCS 0.
 */
static int
vote_slot(unsigned index)
{
	unsigned irq_enable;
	int error;

	if (!tcs_owned || tcs_poisoned) return EBUSY;
	/* Quarantine even if the reuse check below refuses the slot: the rail vote this caller asked
	 * for must not be tried again through a later transition after an uncertain transaction. */
	tcs_poisoned = true;
	int ready = tcs_idle(TCS_SLOT);
	if (ready) { tcs_dump("not reusable"); return ready; }
	CHECK(tcs_sync(TCS(0x14), 0));
	CHECK(tcs_sync(TCS(0x1c), 0));
	CHECK(tcs_sync(TCS(0x10), 0));
	CHECK(wr(rsc + tcs_base + 8, TCS_BIT));
	CHECK(rd(rsc + tcs_base + 0, &irq_enable));
	CHECK(wr(rsc + tcs_base + 0, irq_enable | TCS_BIT));
	error = vote_send(index);
	if (wr(rsc + tcs_base + 0, irq_enable) && !error) error = EIO;
	return error;
}

static bool
rails_uncertain(void)
{
	for (unsigned i = 0; i < RAIL_COUNT; i++)
		if (rails[i].uncertain) return true;
	return false;
}

static int
map_blocks(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || board->pins.tlmm == 0 || board->rpmh.rsc == 0 ||
	    board->rpmh.cmd_db == 0 || board->rpmh.cmd_db_size < 144 || board->rpmh.tcs_offset == 0) return ENODEV;
	if (board->wifi.pin[0] >= 0) wlan_en_pin = (unsigned)board->wifi.pin[0];
	if (board->bluetooth.enable_gpio >= 0) bt_en_pin = (unsigned)board->bluetooth.enable_gpio;
	if (board->bluetooth.sw_ctrl != 0) sw_ctrl_pin = board->bluetooth.sw_ctrl;
	if (board->bluetooth.xo_clk >= 0) xo_clk_pin = (unsigned)board->bluetooth.xo_clk;
	if (!tlmm) tlmm = MAP_IO(board->pins.tlmm, TLMM_SIZE);
	if (!rsc) rsc = MAP_IO(board->rpmh.rsc, RSC_SIZE);
	if (!db) db = MAP_IO_WCOMB(board->rpmh.cmd_db, board->rpmh.cmd_db_size);
	if (!tlmm || !rsc || !db) return ENOMEM;
	db_size = board->rpmh.cmd_db_size;
	tcs_base = board->rpmh.tcs_offset;
	return 0;
}

/* Resolve all six names (even for BT-only, for conflict detection), claim the
 * dedicated slot once, and vote the requested half's missing rails ON. */
static int
hold_rails(unsigned half)
{
	for (unsigned i = 0; i < RAIL_COUNT; i++)
		if (!rails[i].address) CHECK(resource(rails[i].name, &rails[i].address));
	if (!tcs_owned) {
		bool locked = false;

		for (unsigned tries = 0; tries < 1000; tries++) {
			if (lck_mtx_try_lock(&hakios_rsc_lock)) { locked = true; break; }
			sleep_us(100);
		}
		if (!locked) return EBUSY;
		int error = claim_tcs();
		lck_mtx_unlock(&hakios_rsc_lock);
		if (error) return error;
	}
	for (unsigned i = 0; i < RAIL_COUNT; i++) {
		if (half == HAKIOS_RADIO_BT && (i == 0 || i == 2)) continue; /* BT uses the four shared rails */
		if (rails[i].held) continue;
		if (tcs_poisoned) return EBUSY;
		rails[i].uncertain = true;
		int error = vote(i);
		if (error == ETIMEDOUT && tcs_slot == TCS_OWN_SLOT) {
			say("radio: TCS %u did not finish the vote: TCS %u from here on, under the sequencer lock\n",
			    TCS_OWN_SLOT, TCS_SHARED_SLOT);
			tcs_slot = TCS_SHARED_SLOT;
			tcs_poisoned = false;
			/* Slot 2 stays abandoned; slot 0's idle/response check runs before the ON retry. */
			error = vote(i);
		}
		if (error) return error;
		rails[i].held = true;
		rails[i].uncertain = false;
	}
	return 0;
}

static int
enable_half(unsigned half, int (*prepare)(void))
{
	bool level = false, active = false;

	if (radio_terminal()) return ESHUTDOWN;
	if (half == HAKIOS_RADIO_WLAN) {
		/* Never write BT_EN if BT owns it or its pin is already high. */
		CHECK(gpio_level(BT_EN_PIN, &level));
		active = level || (owners & HAKIOS_RADIO_BT) != 0;
		/* Cold WLAN write order: WLAN_EN low, then unowned-low BT_EN low. */
		CHECK(gpio(WLAN_EN_PIN, false));
		if (!active) CHECK(gpio(BT_EN_PIN, false));
		/* PCIe owns/journals CLKREQ: after enable-low and before rail votes. */
		if (radio_terminal()) return ESHUTDOWN;
		if (prepare) CHECK(prepare());
		if (radio_terminal()) return ESHUTDOWN;
		CHECK(hold_rails(HAKIOS_RADIO_WLAN));
		if (!active) sleep_ms(100); /* fresh BT-off-to-WLAN_EN spacing */
		if (radio_terminal()) return ESHUTDOWN;
		CHECK(gpio(XO_CLK_PIN, false));
		sleep_ms(10);
		if (radio_terminal()) return ESHUTDOWN;
		CHECK(gpio(XO_CLK_PIN, true));
		sleep_us(200);
		/* Check as late as possible before the enable-high store. */
		if (radio_terminal()) return ESHUTDOWN;
		CHECK(gpio(WLAN_EN_PIN, true));
		sleep_ms(6);
		CHECK(gpio(XO_CLK_PIN, false));
		sleep_ms(50);
		return 0;
	}
	/* BT: drive only BT_EN low, never WLAN_EN. */
	if (radio_terminal()) return ESHUTDOWN;
	CHECK(gpio_level(WLAN_EN_PIN, &level));
	active = level || (owners & HAKIOS_RADIO_WLAN) != 0;
	CHECK(gpio(BT_EN_PIN, false));
	if (radio_terminal()) return ESHUTDOWN;
	CHECK(hold_rails(HAKIOS_RADIO_BT));
	sleep_ms(50);
	if (!active) sleep_ms(500); /* temperature unknown: FACTS R4 conservative choice */
	if (radio_terminal()) return ESHUTDOWN;
	CHECK(gpio(XO_CLK_PIN, true));
	sleep_us(200);
	/* Check as late as possible before the enable-high store. */
	if (radio_terminal()) return ESHUTDOWN;
	CHECK(gpio(BT_EN_PIN, true));
	sleep_ms(6);
	CHECK(gpio(XO_CLK_PIN, false));
	sleep_ms(50);
	unsigned sw;

	CHECK(rd(tlmm + IN_PIN(SW_CTRL_PIN) + 4, &sw));
	if (!(sw & 1u)) return EIO;
	return 0;
}

/*
 * radio_watch=SECONDS, from the chip's first power-up on: how much of each second its SW_CTRL line ("I need power and clock") is high,
 * said when that changes, beside the log's lines of what the radios' drivers do meanwhile. Stock Android: 6 to 15 % with a network
 * joined and idle, nothing with both radios off.
 */
static void
watch_line(void *parameter, __unused wait_result_t result)
{
	unsigned seconds = (unsigned)(uintptr_t)parameter, said = ~0u;

	for (unsigned s = 0; s < seconds; s++) {
		unsigned high = 0, changes = 0, last = 0, kind;

		for (unsigned i = 0; i < 1000; i++) {
			unsigned v = 0;

			if (rd(tlmm + IN_PIN(SW_CTRL_PIN) + 4, &v)) return;
			high += v & 1u;
			changes += i != 0 && (v & 1u) != last;
			last = v & 1u;
			assert_wait_timeout((event_t)&owners, THREAD_UNINT, 1, NSEC_PER_MSEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
		kind = high == 0 ? 0 : high == 1000 ? 5 : 1 + high / 251;
		if (kind != said) say("radio: SW_CTRL high in %u of 1000 looks, %u changes (second %u)\n", high, changes, s);
		said = kind;
	}
	say("radio: SW_CTRL no longer watched\n");
}

static void
watch_start(void)
{
	static bool started;
	unsigned seconds = 0;
	thread_t thread;

	if (started || !PE_parse_boot_argn("radio_watch", &seconds, sizeof(seconds)) || seconds == 0) return;
	started = true;
	if (kernel_thread_start(watch_line, (void *)(uintptr_t)seconds, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

static int
up(unsigned mask, int (*prepare)(void))
{
	int error = 0;
	bool needed = false;

	if (!mask || (mask & ~HAKIOS_RADIO_ALL)) return EINVAL;
	if (radio_terminal()) return ESHUTDOWN;
	lck_mtx_lock(&transition_lock);
	if (radio_terminal()) { error = ESHUTDOWN; goto out; }
	if (uncertain || xo_uncertain || tcs_poisoned || rails_uncertain()) { error = EBUSY; goto out; }
	for (unsigned half = HAKIOS_RADIO_WLAN; half <= HAKIOS_RADIO_BT; half <<= 1) {
		if ((mask & half) && !(owners & half)) needed = true;
	}
	if (!needed) goto out; /* idempotent repeated request: no mappings or writes */
	if ((error = map_blocks())) goto out;
	watch_start();
	for (unsigned half = HAKIOS_RADIO_WLAN; half <= HAKIOS_RADIO_BT; half <<= 1) {
		if (!(mask & half) || (owners & half)) continue;
		error = enable_half(half, half == HAKIOS_RADIO_WLAN ? prepare : NULL);
		if (error) {
			/* The failed half is not an owner; preserve any earlier half. A
			 * refused enable-low leaves its ownership uncertain. */
			if (gpio(half == HAKIOS_RADIO_WLAN ? WLAN_EN_PIN : BT_EN_PIN, false)) uncertain |= half;
			if (half == HAKIOS_RADIO_BT) sleep_ms(100);
			/* End our failed pulse before another normal transition. */
			if (gpio(XO_CLK_PIN, false)) xo_uncertain = true;
			break;
		}
		owners |= half;
	}
out:
	lck_mtx_unlock(&transition_lock);
	return error;
}

int
hakios_radio_up(unsigned mask)
{
	return up(mask, NULL);
}

int
hakios_radio_wlan_up(int (*prepare)(void))
{
	return up(HAKIOS_RADIO_WLAN, prepare);
}

int
hakios_radio_down(unsigned mask)
{
	int error = 0;

	if (!mask || (mask & ~HAKIOS_RADIO_ALL)) return EINVAL;
	if (radio_terminal()) return ESHUTDOWN;
	lck_mtx_lock(&transition_lock);
	if (radio_terminal()) { error = ESHUTDOWN; goto out; }
	for (unsigned half = HAKIOS_RADIO_WLAN; half <= HAKIOS_RADIO_BT; half <<= 1) {
		if (!(mask & half) || !((owners | uncertain) & half)) continue;
		int result = gpio(half == HAKIOS_RADIO_WLAN ? WLAN_EN_PIN : BT_EN_PIN, false);

		if (result) {
			uncertain |= half;
			if (!error) error = result;
		} else {
			owners &= ~half;
			uncertain &= ~half;
		}
		if (half == HAKIOS_RADIO_BT) sleep_ms(100); /* BT_EN low to next assertion spacing */
	}
out:
	lck_mtx_unlock(&transition_lock);
	return error;
}

/* Under the transition lock: a transition in flight (the other half's up) marks its vote's
 * slot and rail uncertain until RPMh answers; only a finished transition's state is reported. */
int
hakios_radio_down_status(unsigned mask)
{
	int error = 0;

	if (!mask || (mask & ~HAKIOS_RADIO_ALL)) return EINVAL;
	if (radio_terminal()) return 0; /* quiesce forced both enables low; normal use is refused */
	lck_mtx_lock(&transition_lock);
	if (radio_terminal()) goto out;
	if (uncertain || xo_uncertain || tcs_poisoned || rails_uncertain()) error = EIO;
	else if (owners & mask) error = EBUSY;
out:
	lck_mtx_unlock(&transition_lock);
	return error;
}

void
hakios_radio_panic_quiesce(void)
{
	/* The terminal flag is published first, before any pin write. The loader
	 * disables local interrupts and confirms all other CPUs have stopped, so
	 * no in-flight normal transition can still resume; the normal paths also
	 * test this flag immediately before every enable-high store. */
	__atomic_store_n(&terminal, true, __ATOMIC_RELEASE);
	if (!tlmm) return;
	/* Output-low only: IO register bit 1, no config, XO or rail write. */
	unsigned io;

	if (!rd(tlmm + IN_PIN(WLAN_EN_PIN) + 4, &io)) (void)wr(tlmm + IN_PIN(WLAN_EN_PIN) + 4, io & ~2u);
	if (!rd(tlmm + IN_PIN(BT_EN_PIN) + 4, &io)) (void)wr(tlmm + IN_PIN(BT_EN_PIN) + 4, io & ~2u);
}
