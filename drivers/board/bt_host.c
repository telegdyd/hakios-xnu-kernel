/*
 * Bluetooth: the side bluetoothd talks to, for a controller a driver of ours has brought up (include/board/bt.h).
 *
 * What bluetoothd opens, without BT_HCI_TRANSPORT in its environment (Darwin 27's as 16.7's):
 *   - the IORegistry service "bluetooth" (iokit/Kernel/BoardBluetooth.cpp): the address, and transport-encoding 3,
 *     "H4BC";
 *   - for H4BC, the kernel control com.apple.uart.sk.bluetooth (PF_SYSTEM, SOCK_STREAM). On it: getsockopt
 *     0x40105412 gives the UUID of a Skywalk channel, which it opens (os_channel_create) and through which the
 *     packets go, whole H4 packets a slot each; then the UART's settings on the same socket, as if it were one
 *     (TIOCGETA, cfmakeraw, a speed, TIOCSETA: kept and given back);
 *   - /dev/btwake, /dev/btreset and /dev/btpoweroff, which it opens and writes to.
 * A thread of ours carries the packets: what bluetoothd writes, a whole H4 packet at a time, to the controller --
 * or answered here instead (board/bt_hci.h: what a controller that is not Broadcom's or Apple's does not answer as
 * bluetoothd wants) -- and what the controller says, as bluetoothd is to see it, into the channel.
 *
 * After HakiOS's MediaTek port (hakios-mt6768: redwood_btsk.c, redwood_mtkbt_skel.c) and the OnePlus Nord 2 port of
 * iOS built on it (frxncyyy/ios-denniz, piece 0721), both Apple Public Source License 2.0, as is this file.
 *
 * bt_quirks=BITS: what is answered or changed (board/bt_hci.h, default BT_Q_DEFAULT).
 * The shim's legacy-LE translations (bt_hci.h's bt_le_*) run on the carry thread under the same I/O lock; a new
 * control/channel session, a power transition or a reset forgets that state.
 *
 * Access (Step 5.3): Darwin's bluetoothd and BlueTool run as "mobile" (uid/gid 501), while the nodes used to be
 * 0666 and the kernel control accepted any process. The three nodes are now owned by mobile and mode 0600, and
 * the kernel control is open only to root or a process named bluetoothd/BlueTool/hcitest (the last two for the
 * diagnostics that already use the same transport). Everything else gets EPERM, and only the caller's name/pid is
 * logged -- never, as everywhere in this file, the controller's address or pairing material. The name check is a
 * daemon policy (XNU's process name), not a cryptographic authentication; root is deliberately always allowed.
 *
 * Power follows the session (Step 7.1): a kernel control connection or an open Skywalk channel is a client. The
 * last one going away starts a timer (bt_off_ms, 3000 ms default); if nobody returns, the power worker calls the
 * driver's power_off -- which drops only BT_EN through the shared radio, never Wi-Fi. A control/channel open,
 * a /dev/btwake write or a /dev/btreset write brings it back through power_on/reset (firmware reload included).
 * /dev/btpoweroff takes it down at once. Host packets written while it is off are queued and handed over when it
 * is back (a never-off-controller send would be a UART write to an unpowered block); queues and HCI translation
 * state are cleared across transitions so bluetoothd can attach to a fresh session. IBS itself is the driver's:
 * this file never puts bytes 0xfd/0xfe/0xfc into the protocol, and only consults the optional asleep()/wake()
 * pair on /dev/btwake.
 *
 * Crash recovery (Step 9.1): every controller packet is inspected before bt_rewrite's vendor filtering. An HCI
 * Hardware Error event (0x10) is forwarded to bluetoothd and a Qualcomm memory-dump vendor event (0xff with payload
 * 0x0108) is dropped; both ask the power worker for a bounded reset (reset() power-cycles BT_EN and reloads the
 * firmware, leaving Wi-Fi alone), with a cool-down and at most BT_RECOVERY_MAX attempts per boot. Repeated events
 * coalesce into the one pending reset. If no reset callback exists or the reset fails, the controller is marked
 * dead. A dead controller answers host HCI commands here with status 0x03 (Hardware Failure) -- Command Complete
 * normally, Command Status for the commands that expect that event (as in iOSPlus10 patches 0335/0337) -- and
 * drops every other host packet, so bluetoothd ends its stack initialisation instead of waiting forever. A later
 * client connect retries power_on (unless bt_dead=2 refuses clients; bt_dead=0 makes writes fail with EIO).
 *
 * Why the controller callbacks are serialized: a UART's send, receive, power sequencing and firmware reload share
 * one piece of hardware. All of them are made under bt_io_lock, and only there; the state/queue lock
 * (bt_host_lock) is never held across a callback or a sleep. The worker calls kick() first to get a receive that
 * is sleeping on the UART's interrupt to return, then waits for the I/O lock, so no callback is ever entered
 * twice at once and bluetoothd's writes are never sent to a controller that is off. The carry thread is the only
 * caller of send/receive; the power worker is the only caller of the power callbacks. The driver may therefore
 * take its own sleepable lock inside its callbacks, as long as it does not call back into this file.
 *
 * Queue sizing (Step 8.2): host-encoded A2DP and ACL at 3 Mbit/s arrive in bursts. The two static queues are 64 KiB
 * each (one max-size ACL packet is about 1 KiB, so about sixty can wait in each direction); the Skywalk pipe keeps
 * 96 TX and 192 RX slots of 4 KiB each (a packet plus room, a couple of hundred milliseconds of burst) and the
 * kernel control buffers are 128 KiB send / 256 KiB receive. The static footprint is the two 64 KiB arrays;
 * the slots are the nexus's own packet pool.
 *
 * The carry thread waits in the controller's receive -- on its UART's interrupt -- for as long as nothing comes from
 * either side, and is woken (the controller's kick, and an internal wakeup) when bluetoothd writes or the power
 * state changes: no polling while Bluetooth is idle. While the controller is off, paused for a power transition or
 * dead, the carry thread sleeps on that internal event instead of calling receive. A controller without kick
 * (board/bt_uart.c) is looked at every 5 ms, as before.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <sys/kauth.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/ttycom.h>
#include <sys/uio.h>
#include <sys/board/bt.h>
#include <skywalk/os_skywalk_private.h>

#include "bt_hci.h"
#include "bt_queue.h"
#include "log.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

extern kern_return_t thread_terminate(thread_t thread);

static const struct board_bt_controller *controller;
static uint32_t quirks = BT_Q_DEFAULT;
static uint32_t trace;          /* bt_trace=N: the first N packets each way said in the log (their heads) */
static uint32_t said;           /* (how many have been) */

/*
 * sysctl kern.hakios.bt_trace=N: the next N packets said, from now -- what happens as a device is paired, without a
 * boot's worth of packets before it. Advertising reports (LE Advertising Report, LE Extended Advertising Report) are
 * left out of those: in a busy place they are most of what the controller says. Read: how many are still to be said.
 */
static uint32_t trace_some;

static int
trace_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	uint32_t left = trace > said ? trace - said : 0;
	int error = sysctl_handle_int(oidp, &left, 0, req);

	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		trace_some = 1;
		said = 0;
		trace = left;
	}
	return error;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, bt_trace, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, trace_sysctl, "I",
    "Bluetooth: the next N packets between bluetoothd and the controller said in the log (advertising reports left out)");

/*
 * sysctl kern.hakios.bt_state, what the Bluetooth driver has done with the controller: 0 nothing (bt=0, or another
 * board), 1 its bring-up under way, 2 it is Darwin's (bluetoothd may open it), 3 identified only (bt=1), -1 its
 * bring-up failed. One definition serves both controller drivers (bt_wcn6750.c and bt_qca6490.c) and BlueTool's
 * stand-in (darwin/userland/inject_bluetool.c), which answers bluetoothd's "boot" and "init" by it.
 */
int hakios_bt_state;
SYSCTL_INT(_kern_hakios, OID_AUTO, bt_state, CTLFLAG_RD | CTLFLAG_LOCKED, &hakios_bt_state, 0,
    "the Bluetooth controller: 0 none, 1 coming up, 2 Darwin's, 3 identified only, -1 failed");

/* a packet's head in the log, while bt_trace lasts: > to the controller, < from it, = answered here, ~ sent in its place */
static void
trace_packet(char way, const uint8_t *p, unsigned n)
{
	char line[3 * 24 + 1];
	unsigned at = 0;

	if (said >= trace) {
		return;
	}
	if (trace_some && n >= 4 && p[0] == BT_H4_EVENT && p[1] == 0x3e && (p[3] == 0x02 || p[3] == 0x0d)) {
		return;
	}
	said++;
	for (unsigned i = 0; i < n && i < 24; i++) {
		at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", p[i]);
	}
	say("bt: %c#%u %u bytes: %s%s\n", way, said, n, line, n > 24 ? "..." : "");
}

static LCK_GRP_DECLARE(bt_host_lck_grp, "board-bt");
static LCK_MTX_DECLARE(bt_host_lock, &bt_host_lck_grp);
/*
 * Serializes every controller callback: send/receive from the carry thread, power_off/power_on/reset/asleep/wake
 * from the power worker. bt_host_lock (state and queues) is never held across a callback or a sleep. The order,
 * where both are needed, is bt_io_lock then bt_host_lock.
 */
static LCK_MTX_DECLARE(bt_io_lock, &bt_host_lck_grp);

#define BT_TX_BYTES             (64u << 10)     /* what bluetoothd wrote and the controller has not been given yet */
#define BT_RX_BYTES             (64u << 10)     /* whole packets from the controller not yet in the Skywalk RX ring */
#define BT_SLOT_BYTES           4096u           /* one H4 packet a slot (max ACL is about 1 KiB; room to spare) */
#define BT_TX_SLOTS             96u
#define BT_RX_SLOTS             192u
#define BT_CTL_SENDSIZE         (128u << 10)
#define BT_CTL_RECVSIZE         (256u << 10)

/* Darwin's mobile user: bluetoothd/BlueTool, which alone may use the transport (see the top of this file) */
#define BT_MOBILE_UID           501
#define BT_MOBILE_GID           501

#define BT_OFF_MS_DEFAULT       3000u
#define BT_OFF_MS_MIN           100u
#define BT_OFF_MS_MAX           600000u
#define BT_RECOVERY_MAX         4u              /* reset attempts per boot for a crashed controller */
#define BT_RECOVERY_COOLDOWN_MS 5000u

/* what bluetoothd wrote, not sent yet (a line: whole packets, perhaps the start of one more), and the whole packets for
 * bluetoothd not in the channel yet (a ring): board/bt_queue.h, under bt_host_lock */
static uint8_t tx_bytes[BT_TX_BYTES], rx_bytes[BT_RX_BYTES];
static struct bt_line tx_line = { tx_bytes, sizeof(tx_bytes), 0 };
static struct bt_ring rx_ring_queue = { rx_bytes, sizeof(rx_bytes), 0, 0 };
static uint32_t tx_dropped, rx_dropped, answered_here, sent, received;

/* HCI commands sent in place of bluetoothd's vendor ones (bt_translate), whose answers go back under the vendor opcode */
#define PENDING 4
static struct { uint16_t sent, asked; } pending[PENDING];
static uint32_t translations;

/* advertising sets' addresses given late (bt_adv_*), and the answer kept back meanwhile */
static struct bt_adv adv;
static uint8_t adv_command[16], adv_held[64];
static unsigned adv_held_length;

/*
 * Legacy LE commands bluetoothd sends on a controller that took only the extended LE set (bt_hci.h, bt_le_*): the
 * state is the carry thread's, changed only while it holds bt_io_lock; a worker transition clears it with the rest
 * of the session in session_flush_locked(). A new control socket/channel sets le_reset, which the carry thread
 * consumes under bt_io_lock before the next packet.
 */
static struct bt_le le;
static bool le_reset;
/* The controller's crash indication, held until the recovery worker has cycled and reloaded it, then handed to
 * bluetoothd as an HCI Hardware Error so its stack resets against a live controller. Under bt_host_lock. */
static uint8_t crash_event[300];
static unsigned crash_len;

/*
 * Power and session state, all under bt_host_lock. "powered" is what the controller is known to be (power_on/reset
 * returned 0, or the driver handed it to us at start); "desired" is what the session wants (a client, a wake/reset
 * write, or the timer after the last client left keeping it on for bt_off_ms). "powering" is set by the worker while
 * a callback is in progress, and is the pause that keeps the carry thread out of send/receive. "dead" is the
 * failed-controller state (0x03 answers). None of these is changed while a controller callback is running except
 * under bt_io_lock as documented at the worker.
 */
static bool powered, desired, powering, dead;
static bool reset_pending, wake_requested, recovery_pending, shutdown;
static bool worker_running;
static uint32_t dead_mode = 1;          /* bt_dead=0 EIO, 1 local 0x03, 2 refuse clients */
static uint32_t off_ms = BT_OFF_MS_DEFAULT;
static uint64_t last_client_gone;
static uint32_t recovery_attempts;
static uint64_t recovery_not_before;
static uint32_t power_offs, power_ons, power_on_failed, resets_ok, resets_failed;
static uint32_t recoveries_ok, recoveries_failed, crashes, dead_replies, wakes_sent;

/* wait channels: the worker's requests, the carry thread's wakeup, and the worker's exit on a failed start */
static int power_event, carry_event, worker_exit;

/* ---- the Skywalk pipe -------------------------------------------------------------------------------------- */

static nexus_controller_t pipe_controller;
static uuid_t pipe_domain, pipe_provider, pipe_instance;
static bool pipe_ready;
static uintptr_t pipe_context;
static kern_channel_ring_t tx_ring, rx_ring;
static kern_pbufpool_t tx_pool, rx_pool;
static bool channel_open;                       /* bluetoothd has the channel: what the controller says is queued for it */
static bool tx_waiting;                         /* a packet of bluetoothd's is left in the TX ring for want of room */
/* the one kernel-control socket that is connected (defined here so the early Skywalk disconnect callback sees it) */
static bool client_connected;
static u_int32_t client_unit;

/* milliseconds since SINCE (mach_absolute_time), 0 if it is not in the past */
static uint64_t
elapsed_ms(uint64_t since)
{
	uint64_t now = mach_absolute_time(), ns = 0;

	if (since == 0 || now <= since) {
		return 0;
	}
	absolutetime_to_nanoseconds(now - since, &ns);
	return ns / NSEC_PER_MSEC;
}

/* microseconds of the monotonic clock, what bt_le_tx()/bt_le_rx() measure a stale chain with */
static uint64_t
now_us(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* mach_absolute_time at which MS more milliseconds have passed */
static uint64_t
deadline_after_ms(uint64_t ms)
{
	uint64_t delta = 0;

	nanoseconds_to_absolutetime(ms * NSEC_PER_MSEC, &delta);
	return mach_absolute_time() + delta;
}

/*
 * A session's translation state: answers promised by translations, and advertising addresses kept back for sets
 * that do not exist yet. Only the carry thread uses these while it holds bt_io_lock; a worker transition clears
 * them under bt_io_lock too, so no half-carried session survives a power cycle or a reset.
 */
/*
 * Advertising reports while the system sleeps. An iPhone's controller sorts them itself and wakes the phone for the ones bluetoothd
 * waits for; this one has no such filter, and each report of its scan (30 ms every 3 s with the screen off) would wake the phone. So
 * they are taken out of the LE event mask for the sleep and put back after it; connections, their data and everything else still wake
 * it. Our commands' answers are not bluetoothd's: they are swallowed.
 */
#define LE_MASK_REPORTS_0       0x02u   /* byte 0: LE Advertising Report */
#define LE_MASK_REPORTS_1       0x14u   /* byte 1: LE Directed Advertising Report, LE Extended Advertising Report */
static uint8_t le_mask[8];              /* bluetoothd's, as it went out */
static bool le_mask_known, quiet_wanted, quiet_is;
static unsigned quiet_answers;          /* ours, still to come */
static uint32_t quiets;
static char quiet_event;
static void host_kick(void);

/* what bluetoothd sends, looked at for the mask (carry thread, bt_io_lock held) */
static void
quiet_look(const uint8_t *packet, unsigned length)
{
	if (length == 12 && packet[0] == BT_H4_COMMAND && packet[1] == 0x01 && packet[2] == 0x20) {
		memcpy(le_mask, packet + 4, sizeof(le_mask));
		le_mask_known = true;
		quiet_is = false;
	} else if (length >= 4 && packet[0] == BT_H4_COMMAND && packet[1] == 0x03 && packet[2] == 0x0c) {
		le_mask_known = false;
		quiet_is = false;
	}
}

/* the mask made what is wanted now (carry thread, bt_io_lock held) */
static void
quiet_carry(void)
{
	uint8_t command[12] = { BT_H4_COMMAND, 0x01, 0x20, 8 };
	bool wanted = quiet_wanted;

	if (wanted == quiet_is || !le_mask_known || controller->send == NULL) {
		return;
	}
	memcpy(command + 4, le_mask, sizeof(le_mask));
	if (wanted) {
		command[4] &= (uint8_t)~LE_MASK_REPORTS_0;
		command[5] &= (uint8_t)~LE_MASK_REPORTS_1;
	}
	if (controller->send(command, sizeof(command)) == 0) {
		trace_packet('~', command, sizeof(command));
		sent++;
		quiet_is = wanted;
		quiet_answers++;
		quiets += wanted;
	}
}

/* true for the answer to a mask of ours */
static bool
quiet_answer(const uint8_t *packet, unsigned length)
{
	if (quiet_answers == 0 || length != 7 || packet[0] != BT_H4_EVENT || packet[1] != 0x0e || packet[4] != 0x01 || packet[5] != 0x20) {
		return false;
	}
	quiet_answers--;
	wakeup(&quiet_event);
	return true;
}

void
board_bt_quiet(bool quiet)
{
	if (controller == NULL || controller->kick == NULL) {
		return;
	}
	quiet_wanted = quiet;
	host_kick();
	for (unsigned i = 0; quiet && i < 12 && le_mask_known && (!quiet_is || quiet_answers != 0); i++) {
		assert_wait_timeout((event_t)&quiet_event, THREAD_UNINT, 5, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
session_forget_locked(void)
{
	memset(pending, 0, sizeof(pending));
	le_mask_known = quiet_is = false;
	quiet_answers = 0;
	memset(&adv, 0, sizeof(adv));
	adv_held_length = 0;
	bt_le_session(&le);
	le_reset = false;
}

/*
 * Clear a finished transition (bt_io_lock held, then bt_host_lock): what the controller said for the old session
 * (stale packets, translation answers, advertising addresses). DROP_TX also throws away what bluetoothd wrote for
 * that session (reset, recovery); a plain power-on keeps host writes that waited while the controller was off, so
 * they go out as soon as it is back. DROP_RX is false only for recovery, where the Hardware Error event already
 * sitting in the RX ring (stale packets were cleared when it arrived) is what tells bluetoothd to reset its stack.
 */
static void
session_flush_locked(bool drop_tx, bool drop_rx)
{
	if (drop_rx) {
		rx_ring_queue.head = rx_ring_queue.count = 0;
	}
	session_forget_locked();
	if (drop_tx) {
		tx_line.count = 0;
		if (tx_waiting) {
			tx_waiting = false;
			if (tx_ring != NULL) {
				(void)kern_channel_notify(tx_ring, 0);
			}
		}
		tx_waiting = false;
	}
}

/* wake the carry thread, and the controller's receive if it is sleeping on its interrupt */
static void
host_kick(void)
{
	if (controller != NULL && controller->kick != NULL) {
		controller->kick();
	}
	wakeup(&carry_event);
}

/* the send function bt_le_tx()/bt_le_rx() give their translated commands (carry thread, under bt_io_lock) */
static int
le_send(__unused void *context, const uint8_t *packet, unsigned length)
{
	if (controller == NULL || controller->send == NULL || controller->send(packet, length) != 0) {
		return EIO;
	}
	trace_packet('~', packet, length);
	sent++;
	return 0;
}

/*
 * May the carry thread use the controller right now (bt_host_lock held)? A live session needs the controller on and
 * wanted, with no transition or recovery pending. A dead controller is still "usable" for local 0x03 answers,
 * which never touch the driver. A powered-off controller is never used.
 */
static bool
controller_talk_locked(void)
{
	return powered && desired && !dead && !powering && !recovery_pending && !reset_pending;
}

static bool
carry_tx_ready_locked(void)
{
	return controller_talk_locked() || (dead && !powering);
}

/* HCI Hardware Error event (04 10 ...) */
static bool
is_hardware_error(const uint8_t *p, unsigned n)
{
	return n >= 3 && p[0] == BT_H4_EVENT && p[1] == 0x10;
}

/*
 * Qualcomm's controller dump: a vendor event (04 ff <len> ...) whose payload begins with the big-endian dump subtype
 * 0x0108. Only when the event length is valid and covers those two bytes.
 */
static bool
is_qualcomm_dump(const uint8_t *p, unsigned n)
{
	return n >= 5 && p[0] == BT_H4_EVENT && p[1] == 0xff && p[2] >= 2 && n == 3u + (unsigned)p[2] && p[3] == 0x01 &&
	    p[4] == 0x08;
}

/*
 * Commands whose controller answer is a Command Status event (Core spec Vol 4 Part E 7.x "Command Status event shall
 * be generated"), so the dead-controller answer has the event type bluetoothd is waiting for. Same list as the
 * reference (iOSPlus10 patches 0335/0337: 0x0408 answers with Command Complete and is not in it).
 */
static bool
uses_command_status(uint16_t op)
{
	static const uint16_t ops[] = {
		0x0401, 0x0405, 0x0406, 0x0409, 0x040a, 0x040f, 0x0411, 0x0413, 0x0415, 0x0417, 0x0419, 0x041b,
		0x041c, 0x041d, 0x041f, 0x0428, 0x0429, 0x042a, 0x043d, 0x043e, 0x0801, 0x0803, 0x0804, 0x0807,
		0x080b, 0x0810, 0x200d, 0x2013, 0x2016, 0x2019, 0x2025, 0x2026, 0x2032, 0x2043, 0x2044, 0x205e,
		0x2064, 0x2068, 0x206b, 0x206d,
	};

	for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		if (ops[i] == op) {
			return true;
		}
	}
	return false;
}

/*
 * The answer a dead controller gives locally to a host command: Command Complete 04 0e 04 01 op_lo op_hi 03, or
 * Command Status 04 0f 04 03 01 op_lo op_hi for the commands that expect one. Any other host packet is dropped.
 */
static unsigned
dead_answer(uint8_t *event, unsigned room, const uint8_t *command, unsigned n)
{
	uint16_t op;

	if (room < 7 || n < 4 || command[0] != BT_H4_COMMAND) {
		return 0;
	}
	op = (uint16_t)(command[1] | command[2] << 8);
	if (uses_command_status(op)) {
		event[0] = BT_H4_EVENT;
		event[1] = 0x0f;
		event[2] = 4;
		event[3] = 0x03;
		event[4] = 1;
		event[5] = command[1];
		event[6] = command[2];
	} else {
		event[0] = BT_H4_EVENT;
		event[1] = 0x0e;
		event[2] = 4;
		event[3] = 1;
		event[4] = command[1];
		event[5] = command[2];
		event[6] = 0x03;
	}
	return 7;
}

static errno_t pipe_domain_init(__unused kern_nexus_domain_provider_t d) { return 0; }
static void pipe_domain_fini(__unused kern_nexus_domain_provider_t d) { }

static errno_t
pipe_pre_connect(__unused kern_nexus_provider_t p, proc_t who, kern_nexus_t nexus, __unused nexus_port_t port, kern_channel_t channel,
    void **context)
{
	errno_t error = kern_nexus_get_pbufpool(nexus, &tx_pool, &rx_pool);
	bool refused;

	*context = channel;
	say("bt: the channel opened by pid %d (%d)\n", proc_pid(who), error);
	lck_mtx_lock(&bt_host_lock);
	refused = dead && dead_mode == 2;
	lck_mtx_unlock(&bt_host_lock);
	if (refused) {
		/* (bt_dead=2: the same refusal the kernel control gave the daemon that asked for the channel) */
		return ECONNREFUSED;
	}
	/* (without its pools a TX packet could not be given back, nor an RX one made: the channel is refused) */
	return error != 0 ? error : (tx_pool == NULL || rx_pool == NULL) ? ENOMEM : 0;
}

/* a channel opened: a session of bluetoothd's begins, with nothing of the last one's (what the controller said for it, the
 * start of a packet it did not finish) */
static errno_t
pipe_connected(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_t c)
{
	bool retry;

	lck_mtx_lock(&bt_host_lock);
	rx_ring_queue.head = rx_ring_queue.count = 0;
	tx_line.count = 0;
	tx_waiting = false;
	channel_open = true;
	desired = true;
	le_reset = true;                /* (the carry thread forgets the last session's LE state before its next packet) */
	retry = dead && dead_mode != 2 && controller != NULL && controller->power_on != NULL;
	if (retry) {
		dead = false;           /* a later client connect tries power_on again */
	}
	lck_mtx_unlock(&bt_host_lock);
	wakeup(&power_event);
	return 0;
}
static void pipe_pre_disconnect(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_t c) { }

static void
pipe_disconnected(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_t c)
{
	lck_mtx_lock(&bt_host_lock);
	channel_open = false;
	if (!client_connected) {
		last_client_gone = mach_absolute_time();
	}
	lck_mtx_unlock(&bt_host_lock);
	wakeup(&power_event);
	say("bt: the channel closed\n");
}

static errno_t
pipe_ring_init(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_t c, kern_channel_ring_t ring,
    boolean_t is_tx, void **context)
{
	lck_mtx_lock(&bt_host_lock);
	if (is_tx) {
		tx_ring = ring;
	} else {
		rx_ring = ring;
	}
	lck_mtx_unlock(&bt_host_lock);
	*context = ring;
	return 0;
}

static void
pipe_ring_fini(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, kern_channel_ring_t ring)
{
	lck_mtx_lock(&bt_host_lock);
	if (ring == tx_ring) {
		tx_ring = NULL;
	} else if (ring == rx_ring) {
		rx_ring = NULL;
	}
	lck_mtx_unlock(&bt_host_lock);
}

static errno_t
pipe_slot_init(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_ring_t r, channel_slot_t slot,
    __unused uint32_t index, struct kern_slot_prop **properties, void **context)
{
	*properties = NULL;
	*context = slot;
	return 0;
}

static void pipe_slot_fini(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_ring_t r,
    __unused channel_slot_t s, __unused uint32_t index) { }

/* bytes bluetoothd wrote into the line for the controller; false when there is no room for them (they are dropped) */
static bool
tx_put_locked(const uint8_t *bytes, size_t length)
{
	if (length > tx_line.size || !bt_line_put(&tx_line, bytes, (unsigned)length)) {
		tx_dropped += (uint32_t)length;
		return false;
	}
	return true;
}

/*
 * kern.hakios.bt_send="01 42 20 06 ...", for a test: one H4 packet for the controller, in hexadecimal, as if bluetoothd had written it
 * (its answer goes to bluetoothd too).
 */
static int
send_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	char text[160] = "";
	uint8_t packet[52];
	unsigned length = 0, digit = 0;
	bool put;
	int error = sysctl_handle_string(oidp, text, sizeof(text), req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	for (const char *c = text; *c != 0; c++) {
		int value = *c >= '0' && *c <= '9' ? *c - '0' : *c >= 'a' && *c <= 'f' ? *c - 'a' + 10 : -1;

		if (value < 0) {
			if (*c != ' ' || (digit & 1)) return EINVAL;
			continue;
		}
		if (length == sizeof(packet)) return EINVAL;
		packet[length] = (uint8_t)((digit & 1) ? packet[length] | value : value << 4);
		if (digit++ & 1) length++;
	}
	if ((digit & 1) || length < 4 || packet[0] != BT_H4_COMMAND || packet[3] != length - 4) {
		return EINVAL;
	}
	lck_mtx_lock(&bt_host_lock);
	put = tx_put_locked(packet, length);
	lck_mtx_unlock(&bt_host_lock);
	host_kick();
	return put ? 0 : ENOBUFS;
}
SYSCTL_UINT(_kern_hakios, OID_AUTO, bt_quiets, CTLFLAG_RD | CTLFLAG_LOCKED, &quiets, 0,
    "system sleeps for which the Bluetooth controller kept its advertising reports to itself");
SYSCTL_PROC(_kern_hakios, OID_AUTO, bt_send, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, send_sysctl, "A",
    "diag: one HCI command for the Bluetooth controller, in hexadecimal with its H4 01, as if from bluetoothd");

/*
 * What bluetoothd put into the channel's TX ring: into the line, its slots given back -- as far as the line has room. A
 * packet it has no room for yet is left in its slot, and those after it, in their order: the channel is told once the
 * line has drained (carry), and bluetoothd's next sync takes them. (One longer than the whole line could never go: it is
 * dropped.) A command or an ACL packet thrown away instead would leave bluetoothd waiting for an answer, or for the
 * credit of a packet, that never comes.
 */
static errno_t
pipe_sync_tx(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, kern_channel_ring_t ring, __unused uint32_t flags)
{
	kern_channel_slot_t slot = kern_channel_get_next_slot(ring, NULL, NULL), last = NULL;
	bool dead_drop = false;

	while (slot != NULL) {
		kern_packet_t packet = kern_channel_slot_get_packet(ring, slot);

		if (packet != 0) {
			kern_buflet_t buflet = kern_packet_get_next_buflet(packet, NULL);
			uint8_t *base = buflet != NULL ? kern_buflet_get_data_address(buflet) : NULL;
			uint32_t length = base != NULL ? kern_buflet_get_data_length(buflet) : 0;
			bool room = true;

			if (length > 0) {
				lck_mtx_lock(&bt_host_lock);
				if (dead && dead_mode == 0) {
					tx_dropped += length;   /* (bt_dead=0: a failed controller takes no writes) */
					dead_drop = true;
				} else if (length <= tx_line.size && length > tx_line.size - tx_line.count) {
					room = false;
					tx_waiting = true;
				} else {
					(void)tx_put_locked(base + kern_buflet_get_data_offset(buflet), length);
				}
				lck_mtx_unlock(&bt_host_lock);
			}
			if (!room) {
				break;
			}
			(void)kern_channel_slot_detach_packet(ring, slot, packet);
			if (tx_pool != NULL) {
				kern_pbufpool_free(tx_pool, packet);
			}
		}
		last = slot;
		slot = kern_channel_get_next_slot(ring, slot, NULL);
	}
	if (last != NULL) {
		kern_channel_advance_slot(ring, last);
	}
	(void)kern_channel_reclaim(ring);
	if (last != NULL) {
		host_kick();            /* (the thread, waiting for the controller, takes what came) */
	}
	return dead_drop ? EIO : 0;
}

/* the packets for bluetoothd into the RX ring's free slots, a packet a slot */
static errno_t
pipe_sync_rx(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, kern_channel_ring_t ring, __unused uint32_t flags)
{
	kern_channel_slot_t slot, last = NULL;

	(void)kern_channel_reclaim(ring);
	slot = kern_channel_get_next_slot(ring, NULL, NULL);
	lck_mtx_lock(&bt_host_lock);
	while (slot != NULL && rx_ring_queue.count > 0 && rx_pool != NULL) {
		kern_packet_t packet = 0;
		kern_buflet_t buflet;
		uint8_t *base;
		unsigned length = bt_ring_next(&rx_ring_queue);

		if (length == 0) {
			(void)bt_ring_take(&rx_ring_queue, NULL);      /* (cannot be: only whole packets are queued) */
			break;
		}
		if (kern_pbufpool_alloc_nosleep(rx_pool, 1, &packet) != 0 || packet == 0) {
			break;
		}
		buflet = kern_packet_get_next_buflet(packet, NULL);
		base = buflet != NULL ? kern_buflet_get_data_address(buflet) : NULL;
		if (base == NULL || kern_buflet_get_data_limit(buflet) < length) {
			kern_pbufpool_free(rx_pool, packet);
			(void)bt_ring_take(&rx_ring_queue, NULL);      /* (one that does not fit a slot: dropped) */
			rx_dropped++;
			continue;
		}
		(void)bt_ring_take(&rx_ring_queue, base);
		(void)kern_buflet_set_data_offset(buflet, 0);
		(void)kern_buflet_set_data_length(buflet, (uint16_t)length);
		(void)kern_packet_finalize(packet);
		if (kern_channel_slot_attach_packet(ring, slot, packet) != 0) {
			kern_pbufpool_free(rx_pool, packet);
			break;
		}
		last = slot;
		slot = kern_channel_get_next_slot(ring, slot, NULL);
	}
	lck_mtx_unlock(&bt_host_lock);
	if (last != NULL) {
		kern_channel_advance_slot(ring, last);
	}
	return 0;
}

/*
 * A whole packet for bluetoothd: queued while it has the channel (else dropped: a session that has not begun is not to
 * get it), and the channel told. Told under the lock: pipe_ring_fini takes it before the ring goes away, so the ring is
 * not one a closing channel has freed; and telling only wakes whoever waits on the channel (na_notify), never coming
 * back into pipe_sync_rx.
 */
static void
deliver(const uint8_t *packet, unsigned length)
{
	lck_mtx_lock(&bt_host_lock);
	if (!channel_open || !bt_ring_put(&rx_ring_queue, packet, length)) {
		rx_dropped++;
	} else if (rx_ring != NULL) {
		(void)kern_channel_notify(rx_ring, 0);
	}
	lck_mtx_unlock(&bt_host_lock);
}

/* what pipe_make made, taken away again, the last first (what it did not get to is null) */
static void
pipe_unmake(void)
{
	lck_mtx_lock(&bt_host_lock);
	pipe_ready = false;
	lck_mtx_unlock(&bt_host_lock);
	if (pipe_controller != NULL) {
		if (!uuid_is_null(pipe_instance)) {
			(void)kern_nexus_controller_free_provider_instance(pipe_controller, pipe_instance);
			uuid_clear(pipe_instance);
		}
		if (!uuid_is_null(pipe_provider)) {
			(void)kern_nexus_controller_deregister_provider(pipe_controller, pipe_provider);
			uuid_clear(pipe_provider);
		}
		kern_nexus_controller_destroy(pipe_controller);
		pipe_controller = NULL;
	}
	if (!uuid_is_null(pipe_domain)) {
		(void)kern_nexus_deregister_domain_provider(pipe_domain);
		uuid_clear(pipe_domain);
	}
}

static int
pipe_make(void)
{
	nexus_attr_t attributes = NULL;
	errno_t error;
	struct kern_nexus_domain_provider_init domain = {
		.nxdpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION, .nxdpi_flags = 0,
		.nxdpi_init = pipe_domain_init, .nxdpi_fini = pipe_domain_fini,
	};
	struct kern_nexus_provider_init provider = {
		.nxpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION, .nxpi_flags = NXPIF_VIRTUAL_DEVICE,
		.nxpi_pre_connect = pipe_pre_connect, .nxpi_connected = pipe_connected, .nxpi_pre_disconnect = pipe_pre_disconnect,
		.nxpi_disconnected = pipe_disconnected, .nxpi_ring_init = pipe_ring_init, .nxpi_ring_fini = pipe_ring_fini,
		.nxpi_slot_init = pipe_slot_init, .nxpi_slot_fini = pipe_slot_fini, .nxpi_sync_tx = pipe_sync_tx,
		.nxpi_sync_rx = pipe_sync_rx, .nxpi_tx_doorbell = NULL,
	};
	struct kern_nexus_init instance = { .nxi_version = KERN_NEXUS_CURRENT_VERSION, .nxi_flags = 0 };

	read_random(&pipe_context, sizeof(pipe_context));
	if ((error = kern_nexus_register_domain_provider(NEXUS_TYPE_KERNEL_PIPE, (const uint8_t *)"board_bt", &domain, sizeof(domain),
	    &pipe_domain)) != 0 || (error = kern_nexus_controller_create(&pipe_controller)) != 0 ||
	    (error = kern_nexus_attr_create(&attributes)) != 0) {
		say("bt: the Skywalk pipe cannot be made (%d)\n", error);
		pipe_unmake();
		return error;
	}
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_ANONYMOUS, 1);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_TX_RINGS, 1);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_RX_RINGS, 1);
	/* (see the top of the file: A2DP/ACL at 3 Mbit/s; a slot holds one H4 packet, more slots a burst) */
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_TX_SLOTS, BT_TX_SLOTS);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_RX_SLOTS, BT_RX_SLOTS);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_SLOT_BUF_SIZE, BT_SLOT_BYTES);
	error = kern_nexus_controller_register_provider(pipe_controller, pipe_domain, (const uint8_t *)"com.apple.nexus.board_bt",
	    &provider, sizeof(provider), attributes, &pipe_provider);
	kern_nexus_attr_destroy(attributes);
	if (error == 0) {
		error = kern_nexus_controller_alloc_provider_instance(pipe_controller, pipe_provider, (const void *)pipe_context, NULL,
		    &pipe_instance, &instance);
	}
	if (error != 0) {
		say("bt: the Skywalk pipe cannot be made (%d)\n", error);
		pipe_unmake();
		return error;
	}
	lck_mtx_lock(&bt_host_lock);
	pipe_ready = true;
	lck_mtx_unlock(&bt_host_lock);
	return 0;
}

/* ---- the kernel control ------------------------------------------------------------------------------------ */

/* struct termios of an arm64 program: its flags and speeds 64 bits each, 20 control characters */
struct program_termios {
	uint64_t c_iflag, c_oflag, c_cflag, c_lflag;
	uint8_t c_cc[20];
	uint8_t padding[4];
	uint64_t c_ispeed, c_ospeed;
};
_Static_assert(sizeof(struct program_termios) == 72, "an arm64 program's termios");

#define OPTION_CHANNEL_UUID     0x40105412u     /* getsockopt: the Skywalk channel's UUID */
#define OPTION_TIOCGETA         0x40487413u
#define OPTION_TIOCSETA         0x80487414u
#define OPTION_TIOCSETAW        0x80487415u
#define OPTION_TIOCSETAF        0x80487416u

static struct program_termios termios = { .c_cflag = CS8 | CREAD | CLOCAL, .c_ispeed = 3000000, .c_ospeed = 3000000 };
static kern_ctl_ref control;

/*
 * One socket at a time, the unit of the one connected (under bt_host_lock): there is one line, one UART's settings, and a
 * second socket's connect would have emptied the line under the first one's half-written packet, its writes run into
 * the first one's, its settings taken for the UART's. Another is refused while one is connected (EBUSY), and what is
 * not the connected one's is refused too.
 */
/* (under bt_host_lock) */
static bool
is_client_locked(u_int32_t unit)
{
	return client_connected && client_unit == unit;
}

/* the daemons that own the transport; the process name is the policy, root is always allowed (see the top) */
static bool
control_name_allowed(const char *name)
{
	return strcmp(name, "bluetoothd") == 0 || strcmp(name, "BlueTool") == 0 || strcmp(name, "hcitest") == 0;
}

static errno_t
control_connect(__unused kern_ctl_ref r, struct sockaddr_ctl *address, __unused void **context)
{
	char name[32] = "";
	u_int32_t had = 0;
	bool busy, refused_dead = false, retry = false;

	proc_selfname(name, sizeof(name));
	if (suser(kauth_cred_get(), NULL) != 0 && !control_name_allowed(name)) {
		say("bt: com.apple.uart.sk.bluetooth: %s (pid %d) refused: EPERM (not root or bluetoothd)\n", name,
		    proc_selfpid());
		return EPERM;
	}
	lck_mtx_lock(&bt_host_lock);
	busy = client_connected || channel_open;        /* one session: not a second control while a channel is open */
	if (!busy && dead && dead_mode == 2) {
		refused_dead = true;
	} else if (!busy) {
		client_connected = true;
		client_unit = address->sc_unit;
		tx_line.count = 0;              /* (nothing of a socket before this one's) */
		desired = true;                 /* a client's return asks for the controller */
		le_reset = true;
		retry = dead && dead_mode != 2 && controller != NULL && controller->power_on != NULL;
		if (retry) {
			dead = false;           /* a later client connect tries power_on again */
		}
	} else {
		had = client_unit;
	}
	lck_mtx_unlock(&bt_host_lock);
	if (refused_dead) {
		say("bt: com.apple.uart.sk.bluetooth: %s (pid %d) refused: controller is dead (bt_dead=2)\n", name,
		    proc_selfpid());
		return ECONNREFUSED;
	}
	if (busy) {
		say("bt: com.apple.uart.sk.bluetooth: %s (pid %d, unit %u) refused: unit %u has it\n", name, proc_selfpid(),
		    address->sc_unit, had);
		return EBUSY;
	}
	wakeup(&power_event);
	say("bt: com.apple.uart.sk.bluetooth connected by %s (pid %d, unit %u)\n", name, proc_selfpid(), address->sc_unit);
	return 0;
}

/* (also called for a socket whose connect was refused, with its own unit: the connected one is let go only by its own) */
static errno_t
control_disconnect(__unused kern_ctl_ref r, u_int32_t unit, __unused void *context)
{
	bool was;

	lck_mtx_lock(&bt_host_lock);
	if ((was = is_client_locked(unit))) {
		client_connected = false;
		if (!channel_open) {
			last_client_gone = mach_absolute_time();
		}
	}
	lck_mtx_unlock(&bt_host_lock);
	if (was) {
		wakeup(&power_event);
		say("bt: com.apple.uart.sk.bluetooth unit %u disconnected (%u sent, %u received, %u answered here)\n", unit, sent,
		    received, answered_here);
	}
	return 0;
}

/* (written to the socket itself: the same as into the channel) -- all of a write or none of it: the start of a packet
 * left in the line would have the next one's bytes taken for the rest of it */
static errno_t
control_send(__unused kern_ctl_ref r, u_int32_t unit, __unused void *context, mbuf_t m, __unused int flags)
{
	errno_t error = 0;
	size_t total = 0;

	for (mbuf_t part = m; part != NULL; part = mbuf_next(part)) {
		total += mbuf_len(part);
	}
	lck_mtx_lock(&bt_host_lock);
	if (!is_client_locked(unit)) {
		error = ENOTCONN;
	} else if (dead && dead_mode == 0) {
		error = EIO;                    /* (bt_dead=0: a failed controller takes no writes) */
	} else if (total > tx_line.size - tx_line.count) {
		tx_dropped += (uint32_t)total;
		error = ENOBUFS;
	} else {
		for (mbuf_t part = m; part != NULL; part = mbuf_next(part)) {
			(void)bt_line_put(&tx_line, mbuf_data(part), (unsigned)mbuf_len(part));
		}
	}
	lck_mtx_unlock(&bt_host_lock);
	mbuf_freem(m);
	if (error == 0) {
		host_kick();
	}
	return error;
}

static errno_t
control_setopt(__unused kern_ctl_ref r, u_int32_t unit, __unused void *context, int option, void *data, size_t length)
{
	uint32_t o = (uint32_t)option;
	errno_t error = 0;

	lck_mtx_lock(&bt_host_lock);
	if (!is_client_locked(unit)) {
		error = ENOTCONN;
	} else if ((o == OPTION_TIOCSETA || o == OPTION_TIOCSETAW || o == OPTION_TIOCSETAF) && data != NULL &&
	    length == sizeof(termios)) {
		memcpy(&termios, data, sizeof(termios));        /* (kept, and given back by TIOCGETA) */
	}
	lck_mtx_unlock(&bt_host_lock);
	return error;
}

static errno_t
control_getopt(__unused kern_ctl_ref r, u_int32_t unit, __unused void *context, int option, void *data, size_t *length)
{
	uint32_t o = (uint32_t)option;
	errno_t error = 0;

	lck_mtx_lock(&bt_host_lock);
	if (!is_client_locked(unit)) {
		error = ENOTCONN;
		*length = 0;
	} else if (o == OPTION_CHANNEL_UUID && data != NULL && *length >= sizeof(uuid_t) && pipe_ready) {
		memcpy(data, pipe_instance, sizeof(uuid_t));
		*length = sizeof(uuid_t);
	} else if (o == OPTION_TIOCGETA && data != NULL && *length >= sizeof(termios)) {
		memcpy(data, &termios, sizeof(termios));
		*length = sizeof(termios);
	} else {
		*length = 0;
	}
	lck_mtx_unlock(&bt_host_lock);
	return error;
}

static int
control_register(void)
{
	struct kern_ctl_reg reg;
	errno_t error;

	bzero(&reg, sizeof(reg));
	strlcpy(reg.ctl_name, "com.apple.uart.sk.bluetooth", sizeof(reg.ctl_name));
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
	reg.ctl_sendsize = BT_CTL_SENDSIZE;
	reg.ctl_recvsize = BT_CTL_RECVSIZE;
	reg.ctl_connect = control_connect;
	reg.ctl_disconnect = control_disconnect;
	reg.ctl_send = control_send;
	reg.ctl_setopt = control_setopt;
	reg.ctl_getopt = control_getopt;
	if ((error = ctl_register(&reg, &control)) != 0) {
		say("bt: the kernel control com.apple.uart.sk.bluetooth cannot be registered (%d)\n", error);
		control = NULL;
	}
	return error;
}

/* ---- /dev/btwake, /dev/btreset, /dev/btpoweroff: owned by mobile, 0600; a write asks the power worker ----------- */

static int node_open(__unused dev_t d, __unused int f, __unused int t, __unused struct proc *p) { return 0; }
static int node_close(__unused dev_t d, __unused int f, __unused int t, __unused struct proc *p) { return 0; }
static int node_read(__unused dev_t d, __unused struct uio *u, __unused int f) { return 0; }
static const char *const node_names[] = { "btwake", "btreset", "btpoweroff" };

/*
 * A write only notes what the daemon asks and wakes the power worker; it never blocks on a controller callback. The
 * first bytes are said the first few times so the log shows what bluetoothd asked of these nodes (never the
 * controller address). 0 btwake, 1 btreset, 2 btpoweroff, as node_names.
 */
static int
node_write(dev_t dev, struct uio *uio, __unused int f)
{
	static unsigned said;
	uint8_t bytes[8];
	user_ssize_t length = uio_resid(uio);
	unsigned which = minor(dev);
	int error = 0;

	if (length > 0) {
		size_t n = length < (user_ssize_t)sizeof(bytes) ? (size_t)length : sizeof(bytes);
		char name[32] = "";

		if ((error = uiomove((caddr_t)bytes, (int)n, uio)) != 0) {
			return error;
		}
		if (which < 3) {
			lck_mtx_lock(&bt_host_lock);
			switch (which) {
			case 0:                 /* btwake: wake from IBS, or power on if off */
				desired = true;
				wake_requested = true;
				if (!client_connected && !channel_open) {
					last_client_gone = mach_absolute_time();
				}
				break;
			case 1:                 /* btreset: power cycle and firmware reload */
				reset_pending = true;
				desired = true;
				break;
			case 2:                 /* btpoweroff: down at once, even with a client still connected */
				if (controller != NULL && controller->power_off != NULL) {
					desired = false;
				}
				break;
			}
			lck_mtx_unlock(&bt_host_lock);
			wakeup(&power_event);
		}
		if (said < 40) {
			proc_selfname(name, sizeof(name));
			said++;
			say("bt: %s (pid %d) wrote %lld bytes to /dev/%s, the first %02x\n", name, proc_selfpid(),
			    (long long)length, which < 3 ? node_names[which] : "?", bytes[0]);
		}
	}
	uio_setresid(uio, 0);
	return error;
}
static int node_select(__unused dev_t d, __unused int w, __unused void *wql, __unused struct proc *p) { return 1; }

static int
node_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flag, __unused struct proc *p)
{
	switch (command) {
	case TIOCGETA: {
		struct termios *t = (struct termios *)(void *)data;

		bzero(t, sizeof(*t));
		t->c_cflag = CS8 | CREAD | CLOCAL | HUPCL;
		t->c_ispeed = t->c_ospeed = 3000000;
		return 0;
	}
	case TIOCSETA: case TIOCSETAW: case TIOCSETAF: case TIOCEXCL: case TIOCNXCL: case TIOCSDTR: case TIOCCDTR:
	case TIOCMBIS: case TIOCMBIC: case TIOCMSET: case TIOCFLUSH: case TIOCSBRK: case TIOCCBRK: case TIOCDRAIN:
	case FIONBIO: case FIOASYNC:
		return 0;
	case TIOCMGET:
		*(int *)(void *)data = TIOCM_CTS | TIOCM_DSR | TIOCM_CAR | TIOCM_RTS | TIOCM_DTR;
		return 0;
	case FIONREAD:
		*(int *)(void *)data = 0;
		return 0;
	default:
		return ENOTTY;
	}
}

static const struct cdevsw node_cdevsw = {
	.d_open = node_open, .d_close = node_close, .d_read = node_read, .d_write = node_write, .d_ioctl = node_ioctl,
	.d_stop = eno_stop, .d_reset = eno_reset, .d_select = node_select, .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static int node_major = -1;
static void *node_handles[3];

static void
nodes_remove(void)
{
	for (unsigned i = 0; i < 3; i++) {
		if (node_handles[i] != NULL) {
			devfs_remove(node_handles[i]);
			node_handles[i] = NULL;
		}
	}
	if (node_major >= 0) {
		(void)cdevsw_remove(node_major, &node_cdevsw);
		node_major = -1;
	}
}

static int
nodes_make(void)
{
	if ((node_major = cdevsw_add(-1, &node_cdevsw)) < 0) {
		say("bt: /dev/btwake and its fellows cannot be made\n");
		return ENXIO;
	}
	for (unsigned i = 0; i < 3; i++) {
		/* (mobile, 0600: bluetoothd/BlueTool run as mobile; other apps must not open the transport's power nodes) */
		node_handles[i] = devfs_make_node(makedev(node_major, i), DEVFS_CHAR, BT_MOBILE_UID, BT_MOBILE_GID, 0600, "%s",
		    node_names[i]);
		if (node_handles[i] == NULL) {
			say("bt: /dev/%s cannot be made\n", node_names[i]);
			nodes_remove();
			return ENXIO;
		}
	}
	return 0;
}

/* ---- the thread that carries the packets --------------------------------------------------------------------- */

static uint8_t to_controller[BT_H4_MOST], from_controller[BT_H4_MOST], answer[300], translated[300];

/*
 * Power and crash recovery worker. Every controller callback it makes is under bt_io_lock, with bt_host_lock
 * released around the callback; the power state is changed under bt_host_lock while bt_io_lock is still held, so
 * the carry thread can never see half a transition. Actions, in priority order:
 *   1. a crash recovery reset (recovery_pending, reset callback, cool-down passed, attempts left)
 *   2. a reset asked for by /dev/btreset
 *   3. power_on (desired and off and not dead) or wake from IBS (desired, on, btwake asked, asleep true)
 *   4. power_off (not desired, or the last client gone for bt_off_ms)
 * Repeated crash events only set recovery_pending again (coalesced). A failed recovery keeps the dead-controller
 * answers in place while the next attempt waits out the cool-down, up to BT_RECOVERY_MAX per boot.
 */
static void
power_worker(__unused void *arg, __unused wait_result_t result)
{
	for (;;) {
		int action = 0;         /* 0 none, 1 recovery reset, 2 requested reset, 3 power_on, 4 power_off, 5 wake */
		int no_callback = 0;    /* 1 recovery without reset, 2 recovery attempts spent, 3 reset without reset */
		uint32_t attempt = 0;
		int action_error = 0;
		bool clients, wake_was_asleep = false, wait_off, wait_recovery;
		uint64_t now;
		struct timespec ts = { 0, 0 };
		struct timespec *wait = NULL;

		lck_mtx_lock(&bt_host_lock);
		if (shutdown) {
			worker_running = false;
			wakeup(&worker_exit);
			lck_mtx_unlock(&bt_host_lock);
			thread_terminate(current_thread());
			return;
		}
		clients = client_connected || channel_open;
		now = mach_absolute_time();

		if (!powering && recovery_pending) {
			if (controller->reset == NULL) {
				dead = true;
				powered = false;
				recovery_pending = false;
				no_callback = 1;
				action = 6;
				powering = true;
			} else if (recovery_attempts >= BT_RECOVERY_MAX) {
				dead = true;
				powered = false;
				recovery_pending = false;
				no_callback = 2;
				action = 6;
				powering = true;
			} else if (recovery_not_before == 0 || now >= recovery_not_before) {
				action = 1;
				attempt = recovery_attempts + 1;
				recovery_attempts++;
				recovery_pending = false;
				desired = true;
				powering = true;
				powered = false;
			}
		}
		if (action == 0 && !powering && no_callback == 0 && reset_pending) {
			if (controller->reset == NULL) {
				reset_pending = false;
				no_callback = 3;
			} else {
				action = 2;
				reset_pending = false;
				desired = true;
				powering = true;
				powered = false;
			}
		}
		if (action == 0 && !powering && no_callback == 0) {
			if (!desired) {
				if (powered && controller->power_off != NULL && !recovery_pending) {
					action = 4;
					powering = true;
					powered = false;
				}
			} else if (!powered) {
				if (!dead && controller->power_on != NULL && !recovery_pending) {
					action = 3;
					powering = true;
				}
			} else if (!dead && wake_requested && !recovery_pending) {
				action = 5;
				powering = true;
			}
			if (action == 0 && desired && powered && !dead && !clients && !recovery_pending &&
			    controller->power_off != NULL && elapsed_ms(last_client_gone) >= off_ms) {
				desired = false;
				action = 4;
				powering = true;
				powered = false;
			}
		}

		if (action == 0) {
			if (no_callback != 0) {
				lck_mtx_unlock(&bt_host_lock);
				wakeup(&carry_event);
				say("bt: /dev/btreset: no reset callback; ignored\n");
				continue;
			}
			wait_off = desired && powered && !dead && !clients && !recovery_pending &&
			    controller->power_off != NULL;
			wait_recovery = recovery_pending && controller->reset != NULL &&
			    recovery_attempts < BT_RECOVERY_MAX && recovery_not_before != 0 && now < recovery_not_before;
			if (wait_off) {
				uint64_t elapsed = elapsed_ms(last_client_gone);
				uint64_t remain = elapsed < off_ms ? (uint64_t)off_ms - elapsed : 1;

				ts.tv_sec = remain / 1000;
				ts.tv_nsec = (long)((remain % 1000) * NSEC_PER_MSEC);
				wait = &ts;
			} else if (wait_recovery) {
				uint64_t ns = 0;

				absolutetime_to_nanoseconds(recovery_not_before - now, &ns);
				ts.tv_sec = ns / NSEC_PER_SEC;
				ts.tv_nsec = (long)(ns % NSEC_PER_SEC);
				wait = &ts;
			}
			(void)msleep(&power_event, &bt_host_lock, PZERO, "bt-host-pw", wait);
			lck_mtx_unlock(&bt_host_lock);
			continue;
		}

		lck_mtx_unlock(&bt_host_lock);
		/* (get the carry thread out of a blocked receive, then wait for the one controller lock) */
		if (controller->kick != NULL) {
			controller->kick();
		}
		lck_mtx_lock(&bt_io_lock);
		switch (action) {
		case 1:
		case 2:
			action_error = controller->reset != NULL ? controller->reset() : EINVAL;
			break;
		case 3:
			action_error = controller->power_on != NULL ? controller->power_on() : EINVAL;
			break;
		case 4:
			action_error = controller->power_off != NULL ? controller->power_off() : 0;
			break;
		case 5:
			if (controller->asleep != NULL && controller->asleep()) {
				wake_was_asleep = true;
				if (controller->wake != NULL) {
					controller->wake();
				}
			}
			break;
		case 6:
			break;                  /* (mark dead: no driver callback, just the session flush below) */
		default:
			break;
		}
		lck_mtx_lock(&bt_host_lock);
		now = mach_absolute_time();
		switch (action) {
		case 1:
		case 2:
			if (action_error == 0) {
				powered = true;
				dead = false;
				wake_requested = false;
				recovery_pending = false;
				session_flush_locked(true, action == 2);
				if (action == 1) {
					recoveries_ok++;
					recovery_not_before = deadline_after_ms(BT_RECOVERY_COOLDOWN_MS);
				} else {
					resets_ok++;
				}
				if (!clients) {
					last_client_gone = now;
				}
			} else {
				powered = false;
				dead = true;
				session_flush_locked(true, action == 2);
				if (action == 1) {
					recoveries_failed++;
					recovery_not_before = deadline_after_ms(BT_RECOVERY_COOLDOWN_MS);
					if (recovery_attempts < BT_RECOVERY_MAX) {
						recovery_pending = true;        /* retried after the cool-down */
					}
				} else {
					resets_failed++;
				}
			}
			break;
		case 3:
			if (action_error == 0) {
				powered = true;
				dead = false;
				wake_requested = false;
				session_flush_locked(false, true);
				power_ons++;
				if (!clients) {
					last_client_gone = now;
				}
			} else {
				powered = false;
				dead = true;
				session_flush_locked(false, true);
				power_on_failed++;
			}
			break;
		case 4:
			powered = false;
			session_flush_locked(true, true);       /* no half packet or stale command survives a power-off */
			power_offs++;
			break;
		case 5:
			wake_requested = false;
			if (wake_was_asleep) {
				wakes_sent++;
			}
			break;
		case 6:
			powered = false;
			dead = true;
			session_flush_locked(true, false);
			break;
		default:
			break;
		}
		powering = false;
		lck_mtx_unlock(&bt_host_lock);
		lck_mtx_unlock(&bt_io_lock);
		wakeup(&carry_event);
		if (action == 1 || action == 6) {
			uint8_t event[sizeof(crash_event)];
			unsigned n = 0;
			bool give = false;

			lck_mtx_lock(&bt_host_lock);
			if (crash_len != 0 && (action == 6 || !recovery_pending)) {
				n = crash_len;
				crash_len = 0;
				memcpy(event, crash_event, n);
				give = true;
			}
			lck_mtx_unlock(&bt_host_lock);
			if (give) {
				deliver(event, n);
			}
		}

		switch (action) {
		case 1:
			if (action_error == 0) {
				say("bt: crash recovery #%u: reset ok, session flushed\n", attempt);
			} else if (attempt < BT_RECOVERY_MAX) {
				say("bt: crash recovery #%u failed (%d); retried after a cool-down\n", attempt, action_error);
			} else {
				say("bt: crash recovery #%u failed (%d); controller marked dead\n", attempt, action_error);
			}
			break;
		case 2:
			if (action_error == 0) {
				say("bt: /dev/btreset: reset ok, session flushed\n");
			} else {
				say("bt: /dev/btreset failed (%d); controller marked dead\n", action_error);
			}
			break;
		case 3:
			if (action_error == 0) {
				say("bt: power on: controller ready\n");
			} else {
				say("bt: power on failed (%d); dead-controller answers from now on\n", action_error);
			}
			break;
		case 4:
			if (action_error == 0) {
				say("bt: power off: controller down\n");
			} else {
				say("bt: power off reported %d; controller taken as down\n", action_error);
			}
			break;
		case 5:
			if (wake_was_asleep) {
				say("bt: /dev/btwake: controller woken from IBS\n");
			}
			break;
		case 6:
			if (no_callback == 1) {
				say("bt: crash recovery: no reset callback; controller marked dead\n");
			} else {
				say("bt: crash recovery: %u resets already tried; controller marked dead\n", recovery_attempts);
			}
			break;
		default:
			break;
		}
	}
}

/*
 * One host packet from the line, under bt_io_lock: translated, answered here, or sent to the controller. When the
 * controller is dead, a command gets the local 0x03 answer and every other packet is dropped. Returns true when a
 * packet was consumed (even if dropped), false when there is none or traffic is paused.
 */
static bool
carry_tx_one(void)
{
	unsigned have;
	uint8_t first;
	int n;
	bool dead_now;
	uint32_t dead_mode_now;

	lck_mtx_lock(&bt_host_lock);
	if (!carry_tx_ready_locked()) {
		lck_mtx_unlock(&bt_host_lock);
		return false;
	}
	lck_mtx_unlock(&bt_host_lock);

	lck_mtx_lock(&bt_io_lock);
	lck_mtx_lock(&bt_host_lock);
	if (!carry_tx_ready_locked()) {
		lck_mtx_unlock(&bt_host_lock);
		lck_mtx_unlock(&bt_io_lock);
		return false;
	}
	if (le_reset) {
		session_forget_locked();        /* all shim state of the last session, not only legacy LE */
	}
	if (quiet_wanted != quiet_is && le_mask_known && controller_talk_locked()) {
		lck_mtx_unlock(&bt_host_lock);
		quiet_carry();
		lck_mtx_lock(&bt_host_lock);
	}
	if (tx_line.count == 0) {
		if (tx_waiting) {
			tx_waiting = false;
			if (tx_ring != NULL) {
				(void)kern_channel_notify(tx_ring, 0);
			}
		}
		lck_mtx_unlock(&bt_host_lock);
		lck_mtx_unlock(&bt_io_lock);
		return false;
	}
	have = tx_line.count;
	first = tx_bytes[0];
	n = bt_line_take(&tx_line, to_controller, sizeof(to_controller), &tx_dropped);
	if (n != 0 && tx_waiting) {
		tx_waiting = false;             /* room again: bluetoothd is told, and its next sync takes what waits */
		if (tx_ring != NULL) {
			(void)kern_channel_notify(tx_ring, 0);
		}
	}
	dead_now = dead;
	dead_mode_now = dead_mode;
	lck_mtx_unlock(&bt_host_lock);

	if (n < 0) {
		say("bt: %u bytes from bluetoothd that begin with %#x, no H4 packet a host sends: dropped\n", have, first);
		lck_mtx_unlock(&bt_io_lock);
		return true;
	}
	if (n == 0) {
		lck_mtx_unlock(&bt_io_lock);
		return false;
	}
	trace_packet('>', to_controller, (unsigned)n);
	if (dead_now) {
		if (dead_mode_now == 1 && to_controller[0] == BT_H4_COMMAND) {
			uint8_t event[7];

			if (dead_answer(event, sizeof(event), to_controller, (unsigned)n) != 0) {
				answered_here++;
				dead_replies++;
				trace_packet('=', event, sizeof(event));
				deliver(event, sizeof(event));
			}
		}
		lck_mtx_unlock(&bt_io_lock);
		return true;
	}
	{
		uint16_t asked = 0;
		unsigned t, le_outlen = 0;
		int length, le_what;

		le_what = bt_le_tx(&le, to_controller, (unsigned)n, quirks, answer, sizeof(answer), &le_outlen, now_us());
		if (le_what == BT_LE_SENT || le_what == BT_LE_DROP) {
			lck_mtx_unlock(&bt_io_lock);
			return true;
		}
		if (le_what == BT_LE_ANSWER) {
			if (le_outlen != 0) {
				answered_here++;
				trace_packet('=', answer, le_outlen);
				deliver(answer, le_outlen);
			}
			lck_mtx_unlock(&bt_io_lock);
			return true;
		}
		t = bt_translate(to_controller, (unsigned)n, quirks, translated, sizeof(translated), &asked);

		if (t > 0) {
			unsigned slot = 0;

			while (slot < PENDING && pending[slot].sent != 0) {
				slot++;
			}
			if (slot == PENDING) {
				slot = translations % PENDING;  /* (an answer never came: the oldest given up) */
			}
			pending[slot].sent = (uint16_t)(translated[1] | translated[2] << 8);
			pending[slot].asked = asked;
			if (translations++ < 4) {
				say("bt: bluetoothd's 0x%04x carried out as HCI's 0x%04x\n", asked, pending[slot].sent);
			}
			trace_packet('~', translated, t);
			if (controller->send(translated, t) == 0) {
				sent++;
			} else {
				pending[slot].sent = 0;
			}
		} else if ((length = (int)bt_answer_here(to_controller, (unsigned)n, quirks, answer, sizeof(answer))) > 0) {
			answered_here++;
			trace_packet('=', answer, (unsigned)length);
			deliver(answer, (unsigned)length);
		} else if (controller->send(to_controller, (unsigned)n) == 0) {
			sent++;
			quiet_look(to_controller, (unsigned)n);
			if (quirks & BT_Q_ADV_ADDRESS) {
				bt_adv_sent(&adv, to_controller, (unsigned)n);
			}
		} else {
			lck_mtx_lock(&bt_host_lock);
			tx_dropped += (unsigned)n;
			lck_mtx_unlock(&bt_host_lock);
		}
	}
	lck_mtx_unlock(&bt_io_lock);
	return true;
}

/*
 * One packet from the controller, under bt_io_lock. Every packet is inspected here, before bt_rewrite's vendor
 * filtering, for the HCI Hardware Error event and Qualcomm's 0x0108 dump; both request recovery. The Hardware Error
 * event is then forwarded (bluetoothd resets its stack), the dump event dropped.
 */
static bool
carry_rx_one(unsigned wait_ms)
{
	int length;

	lck_mtx_lock(&bt_host_lock);
	if (!controller_talk_locked()) {
		lck_mtx_unlock(&bt_host_lock);
		return false;
	}
	lck_mtx_unlock(&bt_host_lock);
	lck_mtx_lock(&bt_io_lock);
	lck_mtx_lock(&bt_host_lock);
	if (!controller_talk_locked()) {
		lck_mtx_unlock(&bt_host_lock);
		lck_mtx_unlock(&bt_io_lock);
		return false;
	}
	if (le_reset) {
		session_forget_locked();        /* all shim state of the last session, not only legacy LE */
	}
	lck_mtx_unlock(&bt_host_lock);
	length = controller->receive(from_controller, sizeof(from_controller), wait_ms);
	if (length <= 0) {
		lck_mtx_unlock(&bt_io_lock);
		return false;
	}
	received++;
	trace_packet('<', from_controller, (unsigned)length);
	if (quiet_answer(from_controller, (unsigned)length)) {
		lck_mtx_unlock(&bt_io_lock);
		return true;
	}
	{
		bool hw = is_hardware_error(from_controller, (unsigned)length);
		bool dump = is_qualcomm_dump(from_controller, (unsigned)length);

		if (hw || dump) {
			static const uint8_t hardware_error[] = { BT_H4_EVENT, 0x10, 0x01, 0x00 };

			lck_mtx_lock(&bt_host_lock);
			recovery_pending = true;
			desired = true;
			crashes++;
			/*
			 * Hold the indication until the recovery worker has reset and reloaded the controller: sending it
			 * now would make bluetoothd reinitialise against a controller that is about to be power-cycled.
			 * A hardware-error event is kept as it came; a Qualcomm 0x0108 memory-dump event is replaced by
			 * an HCI Hardware Error so bluetoothd still knows to reset its stack. Nothing from the old
			 * session survives in the ring.
			 */
			if (hw && (unsigned)length <= sizeof(crash_event)) {
				memcpy(crash_event, from_controller, (size_t)length);
				crash_len = (unsigned)length;
			} else {
				memcpy(crash_event, hardware_error, sizeof(hardware_error));
				crash_len = (unsigned)sizeof(hardware_error);
			}
			rx_ring_queue.head = rx_ring_queue.count = 0;
			lck_mtx_unlock(&bt_host_lock);
			wakeup(&power_event);
			lck_mtx_unlock(&bt_io_lock);
			return true;
		}
	}
	for (unsigned slot = 0; slot < PENDING; slot++) {
		if (pending[slot].sent != 0 && bt_untranslate(from_controller, (unsigned)length, pending[slot].sent,
		    pending[slot].asked)) {
			pending[slot].sent = 0;
			break;
		}
	}
	{
		unsigned le_outlen = 0;
		int le_what = bt_le_rx(&le, from_controller, (unsigned)length, quirks, answer, sizeof(answer), &le_outlen,
		    now_us());

		if (le_what == BT_LE_DROP) {
			lck_mtx_unlock(&bt_io_lock);
			return true;
		}
		if (le_what == BT_LE_ANSWER) {
			unsigned at = 0;

			while (at < le_outlen) {
				unsigned m = bt_h4_length(answer + at, le_outlen - at);

				if (m == 0 || m > le_outlen - at) {
					break;
				}
				answered_here++;
				trace_packet('=', answer + at, m);
				deliver(answer + at, m);
				at += m;
			}
			lck_mtx_unlock(&bt_io_lock);
			return true;
		}
	}
	if (quirks & BT_Q_ADV_ADDRESS) {
		unsigned c = 0;
		int what = bt_adv_answer(&adv, from_controller, (unsigned)length, adv_command, sizeof(adv_command), &c);

		if (what == BT_ADV_HOLD && (unsigned)length <= sizeof(adv_held)) {
			memcpy(adv_held, from_controller, (unsigned)length);
			adv_held_length = (unsigned)length;
			if (adv.given <= 8) {
				say("bt: advertising set %u made: given the random address bluetoothd asked for before\n",
				    adv_command[4]);
			}
			trace_packet('~', adv_command, c);
			if (controller->send(adv_command, c) == 0) {
				sent++;
				lck_mtx_unlock(&bt_io_lock);
				return true;
			}
			adv.giving = false;     /* (not sent: bluetoothd has its answer now) */
			adv_held_length = 0;
		} else if (what == BT_ADV_HOLD) {
			adv.giving = false;
		} else if (what == BT_ADV_RELEASE) {
			if (from_controller[6] != 0) {
				say("bt: advertising set %u refused its address: status %#x\n", adv_command[4],
				    from_controller[6]);
			}
			if (adv_held_length != 0) {
				deliver(adv_held, adv_held_length);
				adv_held_length = 0;
			}
			lck_mtx_unlock(&bt_io_lock);
			return true;
		}
	}
	if ((length = (int)bt_rewrite(from_controller, (unsigned)length, quirks)) > 0) {
		deliver(from_controller, (unsigned)length);
	}
	lck_mtx_unlock(&bt_io_lock);
	return true;
}

static void
carry(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t said_at = 0;
	uint32_t said_sent = 0, said_received = 0;

	for (;;) {
		uint64_t now = mach_absolute_time(), ns;
		bool idle;

		/* what has gone each way, now and then while it moves (every 10 s at most) */
		absolutetime_to_nanoseconds(now - said_at, &ns);
		if (ns >= 10 * NSEC_PER_SEC && (sent != said_sent || received != said_received)) {
			say("bt: %u packets to the controller, %u from it, %u answered here; dropped %u bytes to it, %u packets from it; "
			    "channel %s%s; power offs %u ons %u (failed %u), resets ok %u failed %u, crashes %u, recoveries ok %u "
			    "failed %u, wakes %u, dead answers %u\n", sent, received, answered_here, tx_dropped, rx_dropped,
			    channel_open ? "open" : "closed", dead ? " (controller dead)" : "", power_offs, power_ons,
			    power_on_failed, resets_ok, resets_failed, crashes, recoveries_ok, recoveries_failed, wakes_sent,
			    dead_replies);
			said_at = now;
			said_sent = sent;
			said_received = received;
		}

		/* what bluetoothd wrote: whole packets, to the controller or answered here */
		while (carry_tx_one()) {
			;
		}
		/* what the controller says, a few packets at most, so that bluetoothd's packets are not kept waiting: an LE scan
		 * in a busy place has the controller send reports back to back, and a command to stop it would wait behind them.
		 * The first is waited for up to a second -- the UART's interrupt, or bluetoothd's write (kick), ends the wait --
		 * the rest not at all; 5 ms each with a controller that cannot be kicked (its receive is a poll) */
		for (unsigned k = 0; k < 8; k++) {
			if (!carry_rx_one(controller->kick == NULL ? 5 : k == 0 ? 1000 : 0)) {
				break;
			}
		}
		/*
		 * Off, between transitions, or dead: there is no receive to wait in. Sleep until bluetoothd writes (kick) or
		 * the worker changes the state. While powered and alive the next iteration goes straight back to receive,
		 * which is where an idle controller's thread waits.
		 */
		lck_mtx_lock(&bt_host_lock);
		if (powering) {
			idle = true;
		} else if (dead) {
			/* (a complete queued command still gets its local 0x03 answer; a half-written one waits) */
			idle = tx_line.count == 0 || bt_h4_from_host(tx_bytes, tx_line.count, tx_line.size) <= 0;
		} else {
			idle = !controller_talk_locked();       /* off, recovery pending, or a reset is on its way */
		}
		if (idle) {
			(void)msleep(&carry_event, &bt_host_lock, PZERO, "bt-host", NULL);
		}
		lck_mtx_unlock(&bt_host_lock);
	}
}

/*
 * The Darwin side, made in the order bluetoothd comes to it backwards -- the nodes, the pipe, the kernel control, and
 * the service it looks for last -- and, should a step fail, what the steps before it made taken away again: the
 * controller's driver powers the controller down then, and bluetoothd is not to find a service with nothing behind it.
 * (A second start, or one after a failed start, is refused or tried afresh.)
 */
int
board_bt_start(const struct board_bt_controller *given)
{
	thread_t thread;
	int error;

	if (controller != NULL) {
		return EBUSY;
	}
	PE_parse_boot_argn("bt_quirks", &quirks, sizeof(quirks));
	PE_parse_boot_argn("bt_trace", &trace, sizeof(trace));
	PE_parse_boot_argn("bt_off_ms", &off_ms, sizeof(off_ms));
	if (off_ms < BT_OFF_MS_MIN) {
		off_ms = BT_OFF_MS_MIN;
	}
	if (off_ms > BT_OFF_MS_MAX) {
		off_ms = BT_OFF_MS_MAX;
	}
	PE_parse_boot_argn("bt_dead", &dead_mode, sizeof(dead_mode));
	if (dead_mode > 2) {
		dead_mode = 2;                  /* 0 EIO, 1 local 0x03 answers, 2 refuse clients */
	}
	bt_le_init(&le, le_send, NULL);
	/*
	 * Fresh state before anything is published (a retry after a failed start sees no old session). The worker and
	 * carry threads are started only after the Darwin side is made.
	 */
	lck_mtx_lock(&bt_host_lock);
	powered = true;                         /* the driver brought it up before handing it over */
	desired = true;
	powering = false;
	dead = false;
	reset_pending = false;
	wake_requested = false;
	recovery_pending = false;
	shutdown = false;
	recovery_attempts = 0;
	recovery_not_before = 0;
	crash_len = 0;
	client_connected = false;
	client_unit = 0;
	channel_open = false;
	tx_waiting = false;
	last_client_gone = mach_absolute_time();
	session_flush_locked(true, true);
	lck_mtx_unlock(&bt_host_lock);
	if ((error = nodes_make()) != 0) {
		return error;
	}
	if ((error = pipe_make()) != 0) {
		nodes_remove();
		return error;
	}
	if ((error = control_register()) != 0) {
		pipe_unmake();
		nodes_remove();
		return error;
	}
	if ((error = board_bt_publish()) != 0) {
		(void)ctl_deregister(control);
		control = NULL;
		pipe_unmake();
		nodes_remove();
		return error;
	}
	controller = given;
	lck_mtx_lock(&bt_host_lock);
	worker_running = true;
	lck_mtx_unlock(&bt_host_lock);
	if (kernel_thread_start(power_worker, NULL, &thread) != KERN_SUCCESS) {
		lck_mtx_lock(&bt_host_lock);
		worker_running = false;
		lck_mtx_unlock(&bt_host_lock);
		controller = NULL;
		board_bt_unpublish();
		(void)ctl_deregister(control);
		control = NULL;
		pipe_unmake();
		nodes_remove();
		return ENOMEM;
	}
	thread_deallocate(thread);
	if (kernel_thread_start(carry, NULL, &thread) != KERN_SUCCESS) {
		/*
		 * The worker is already running: tell it to leave (it is idle at this point, or finishes the transition
		 * it started), wait for it, and only then take the Darwin side apart.
		 */
		lck_mtx_lock(&bt_host_lock);
		shutdown = true;
		wakeup(&power_event);
		while (worker_running) {
			(void)msleep(&worker_exit, &bt_host_lock, PZERO, "bt-host-stop", NULL);
		}
		lck_mtx_unlock(&bt_host_lock);
		controller = NULL;
		board_bt_unpublish();
		(void)ctl_deregister(control);
		control = NULL;
		pipe_unmake();
		nodes_remove();
		return ENOMEM;
	}
	thread_deallocate(thread);
	say("bt: %s is Darwin's: service \"bluetooth\", /dev/btwake, the Skywalk pipe and com.apple.uart.sk.bluetooth made "
	    "(bt_quirks=%#x, bt_off_ms=%u, bt_dead=%u)\n", controller->name, quirks, off_ms, dead_mode);
	return 0;
}
