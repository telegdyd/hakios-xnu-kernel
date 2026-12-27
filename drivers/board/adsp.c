/*
 * The audio DSP, started, and spoken to: step 1 of sound. Its memory and its firmware's directory
 * are the board's adsp { }, the way to it the SoC file's ipc { } and rpmh { }; nothing here is touched
 * unless a boot-arg asks for it.
 *
 * The SoC's audio (LPASS: its clocks, its I2S and SoundWire, the codec's macros) does not belong
 * to the application processor. It is the audio DSP's -- a Hexagon of its own inside LPASS,
 * Android's "adsp" -- which stays in reset until somebody loads it, exactly as the Wi-Fi's does
 * (board/wifi.c): the phone's own signed image, adsp.mdt and adsp.b02 to adsp.b36 from
 * /vendor/firmware_mnt/image of its Android (20 MB: in the system image under /fw, or with ADSP=1 in
 * the small one, see image_file()), goes into the 64 MB reserved for it, TrustZone is
 * asked to authenticate and start it, and from there everything is conversation through the
 * shared memory: SMP2P for "up", "given up", "stopped"; GLINK for channels; QRTR on the channel
 * "IPCRTR" for the services the DSP offers. (Reading an LPASS clock register from here ends the
 * kernel with an external abort: the DSP owns that block, and talks about it only this way.)
 * What audio needs of it later -- the audio services, the codec, the speaker's path -- is for the
 * steps after this one; this file only brings the DSP up and the link with it.
 *
 * The way is the Wi-Fi DSP's, taken over from board/wifi.c with the audio DSP's numbers: its
 * comments say why each thing is done so. What is different is said here:
 *   - processor 2 (not 13) in the shared memory; its SMP2P items 443 (its) and 429 (ours), its
 *     last words in item 423; GLINK's three items in our partition with it
 *   - its doorbells are IPCC client 3 (LPASS): signal 0 GLINK, signal 2 SMP2P
 *   - TrustZone knows it as image 1; its memory is the board's (adsp { } memory and memory_size; dt:
 *     the reserved memory the DSP's node points at), every byte of which the image may take
 *   - the always-on processor is told of it as "adsp"
 *   - the Wi-Fi DSP may be running at the same time (wifi=1): the mailbox to the always-on
 *     processor and the lock for allocating in the shared memory are the two things both use,
 *     each behind a lock both take (board/wifi.c); the doorbells are only counted here, and
 *     only the audio DSP's are cleared from here
 * The code is a copy, not a shared library, for now: step 1 is not to change what the Wi-Fi does.
 *
 * Boot-arg adsp_step=N performs steps 1 to N and stops; as with wifi_step, a step says what it is
 * about to touch before it touches it, and a step that does not find what it needs ends the
 * sequence. adsp=1 is all of them, on a thread beside the system's start.
 *
 *   1  reads   the shared memory: our partition with the DSP, its items, whether it has run
 *              since the phone was started (its SMP2P item is there if so), its last words
 *   2  reads   the firmware in the small image: is it whole, does it fit the reserved memory
 *   3  writes  the always-on processor's mailbox open, unless it is (the Wi-Fi may have opened it)
 *   4  asks    TrustZone to take the image's header (image 1) and where the image will be; a
 *              DSP that a kernel before this one left running is asked to stop and shut down first
 *   5  writes  the image into the DSP's memory, and reads it back
 *   6  writes  our SMP2P item (429) into the shared memory, and our two marks of GLINK to zero
 *   7  asks    RPMh for the DSP's rails, writes "adsp: on" to the always-on processor, asks
 *              TrustZone to authenticate and start the DSP, and watches for its first words
 *              (answering in our item what SMP2P has us answer)
 *   8  reads   GLINK's queues
 *   9  writes  our side of GLINK: the versions, the channel "IPCRTR" opened both ways, our intents;
 *              from here a thread of ours listens to the DSP
 *  10  talks   QRTR on that channel: hello both ways, and the services the DSP tells of, written
 *              down for adsp_listen seconds (default 3)
 *  11  talks   APR, on the channel apr_audio_svc that the DSP opens and we answer as well: whether
 *              the audio services are up, and which there are (see step_apr())
 *              -- or, with adsp { } services = "gpr" (AudioReach, the SM8450 on), GPR on the channel
 *              adsp_apps that we open: whether SPF is ready (step_gpr()); the battery then needs only step 10
 *
 * Once everything is up with adsp=1, the sound's path takes over (board/sound.c, boot-arg sound=N):
 * hakios_adsp_apr() is how it speaks to the audio services (any service, port and token; what
 * nobody waits for goes to its handler of events), and it is stopped before the DSP is.
 *
 * What is started is stopped: when the steps are over (unless adsp_keep=1, and then when the run
 * ends), and on a panic's way back to the loader. The DSP is asked first (bit 0 of our entry
 * "master-kernel"), then TrustZone shuts it down, then the always-on processor hears "adsp: off".
 * A DSP that a kernel before this one left running is found by its item and treated the same way
 * before this one is started; one that was shut down without having said it stopped is not
 * started again unless adsp_again=1 (the Wi-Fi DSP reset the phone, twice, when that was tried).
 *
 * More boot-args: adsp_new=K (steps K on have not been seen to work, and wait adsp_pause=MS after
 * each announcement, default 2200: what the loader needs to note the end of the log), adsp_wait=S
 * (how long step 7 watches for "up", default 10), adsp_keep=1, adsp_again=1, adsp_return=1 (back
 * to the loader when the steps are over).
 *
 * Nothing here writes a clock or changes a pin. One request goes to RPMh, as Linux makes it: the
 * DSP's two rails, LCX and LMX, at level 384 while it boots, given back when it says it has asked
 * for its own (see rails()).
 *
 * Addresses are from the phone's own device tree (qcom,lpass@3700000, qcom,smp2p-adsp,
 * qcom,glink/adsp, qcom,ipcc@408000, power-controller@c300000, reserved-memory), layouts from
 * Linux (see board/wifi.c for the files).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/input.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/board/qrtr.h>
#include <sys/board/motion.h>
#include "kernel.h"
#include "scm.h"
#include "cache.h"
#include "board.h"
#include "time.h"

/* What the Wi-Fi's DSP and this one both use (board/wifi.c). */
extern lck_mtx_t hakios_aop_mailbox_lock;
extern lck_mtx_t hakios_smem_alloc_lock;

static LCK_GRP_DECLARE(adsp_lock_group, "hakios-adsp");

#define STEPS                   11

static uint32_t last_step, pause_ms = 2200, listen_seconds = 3;
static uint32_t step;                   /* the one being performed */
static uint32_t new_from;               /* the first of the steps that have not been seen to work: they wait */
static char last_write[96] = "nothing written";
static bool leaving;                    /* on the way back to the loader after a panic: no lock is taken, nothing sleeps */

/*
 * Every line goes to the log the loader reads from another core as well (as in board/wifi.c);
 * with adsp=1 only the few that say how it went (tell()), the rest to the kernel's own log.
 */

static LCK_MTX_DECLARE(say_lock, &adsp_lock_group);
static bool quiet;

static void
say_line(const char *line, bool aloud)
{
	if (leaving) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		return;
	}
	lck_mtx_lock(&say_lock);
	if (!quiet || aloud) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
	}
	printf("%s", line);
	lck_mtx_unlock(&say_lock);
}

static int say(const char *format, ...) __printflike(1, 2);
static int tell(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, false);
	return length;
}

static int
tell(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, true);
	return length;
}
#define printf say

/*
 * Text the DSP writes (its last words, the names of its entries and of the channels it opens), made fit
 * for the log, as board/wifi.c makes the Wi-Fi DSP's: at most `size` bytes of `from`, up to a zero, into
 * `to`, every byte that is not printable ASCII (0x20 to 0x7e) a '?', so that none of it moves the
 * console's cursor, colours it or begins a line of its own in the log the loader shows. `to` may be
 * `from`. Returns `to`.
 */
static char *
printable(char *to, size_t to_size, const void *from, size_t size)
{
	const uint8_t *in = from;
	size_t n;

	if (to_size == 0) {
		return to;
	}
	for (n = 0; n < size && n < to_size - 1 && in[n] != 0; n++) {
		to[n] = in[n] >= 0x20 && in[n] <= 0x7e ? (char)in[n] : '?';
	}
	to[n] = 0;
	return to;
}

static bool
option(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

/* ---- register access (as in board/wifi.c) ------------------------------------------------------- */

#define HAKIOS_MMIO_EXACT
#include "mmio.h"

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

/* Time for the loader to note what has just been said, where it is not yet known to be harmless. */
static void
hold(void)
{
	if (step >= new_from && pause_ms && !leaving) {
		sleep_ms(pause_ms);
	}
}

static void
announce(const char *what)
{
	printf("adsp: step %u: %s\n", step, what);
	hold();
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	value = rd(b->base + offset);
	printf("adsp: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	printf("adsp: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

/* ---- the shared memory (board/wifi.c, step 1) --------------------------------------------------- */

#define SMEM_PHYS               ((unsigned long)hakios_board()->ipc.smem)       /* the SoC file's ipc { } */
#define SMEM_SIZE               (hakios_board()->ipc.smem_size)
#define SMEM_US                 0
#define SMEM_ADSP               2               /* dt: qcom,remote-pid of qcom,smp2p-adsp and qcom,glink/adsp */

#include "smem.h"                    /* the area's structures, its partitions and their items */

/*
 * The DSP's items (dt: qcom,smem of qcom,smp2p-adsp, <443 429>: the item the DSP writes first, then
 * ours -- the Wi-Fi's <617 616> are in the same order; taken the other way round, the DSP made
 * our item its own and never said "up" --, and qcom,smem-id of qcom,lpass@3700000).
 */
#define ITEM_SMP2P_OURS         429
#define ITEM_SMP2P_THEIRS       443
#define ITEM_CRASH_REASON       423

static const volatile uint8_t *smem;

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
	}
	return hakios_smem_peek(&(struct hakios_smem){ smem, SMEM_SIZE }, offset, to, size);
}

/* The area for board/smem.h, mapped if it was not yet. */
static struct hakios_smem
smem_area(void)
{
	uint8_t first;

	(void)smem_peek(0, &first, sizeof(first));
	return (struct hakios_smem){ smem, SMEM_SIZE };
}

static void
smem_poke(uint32_t offset, uint32_t value)
{
	wr((vm_offset_t)smem + offset, value);
}

static uint32_t
smem_word(uint32_t offset)
{
	return rd((vm_offset_t)smem + offset);
}

static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_partition(&area, one, other, cacheline, size);
}

static unsigned
smem_items(uint32_t partition, uint32_t cacheline, struct smem_item *found, unsigned max)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_items(&area, partition, cacheline, found, max);
}

static uint32_t
smem_item(uint32_t item, uint32_t *size)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_item(&area, SMEM_US, SMEM_ADSP, item, size);
}

static void
show_partition(void)
{
	static struct smem_item found[256];
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
	unsigned count;
	char line[320];

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("adsp: %u: there is no partition for us and the audio DSP (0 and 2)\n", step);
		return;
	}
	count = smem_items(partition, cacheline, found, 256);
	printf("adsp: %u: the partition for us and the audio DSP (0 and 2): at %#lx, %#x bytes, of which %#x free; %u items\n", step,
	    SMEM_PHYS + partition, size, header.free_cached - header.free_uncached, count);
	for (unsigned i = 0; i < count && i < 256;) {
		int at = 0;

		for (unsigned n = 0; n < 12 && i < count && i < 256; n++, i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %u (%u)", found[i].item, found[i].size);
		}
		printf("adsp: %u:   items (bytes):%s\n", step, line);
	}
}

/* ---- SMP2P ---------------------------------------------------------------------------------------- */

#include "smp2p.h"                   /* an SMP2P item's shape, and a word of it by name */

/* The bits of the DSP's entry "slave-kernel" (dt: the interrupts of qcom,lpass@3700000). */
#define DSP_FATAL               (1u << 0)
#define DSP_READY               (1u << 1)
#define DSP_HANDOVER            (1u << 2)
#define DSP_STOP_ACK            (1u << 3)
#define DSP_SHUTDOWN_ACK        (1u << 7)

/* Our entry (dt: the child "master-kernel" of qcom,smp2p-adsp; "qcom,force-stop" of qcom,lpass@3700000). */
#define OUR_ENTRY_STOP          "master-kernel"
#define DSP_STOP                (1u << 0)

static bool
dsp_words(struct smp2p *words)
{
	static uint32_t at;
	uint32_t size = 0;

	if (at == 0) {
		at = smem_item(ITEM_SMP2P_THEIRS, &size);
		if (at == 0 || size < sizeof(*words)) {
			at = 0;
			return false;
		}
	}
	return smem_peek(at, words, sizeof(*words)) && words->magic == SMP2P_MAGIC;
}

static uint32_t
dsp_state(const struct smp2p *words)
{
	int entry = smp2p_entry(words, "slave-kernel");

	return entry < 0 ? 0 : words->entry[entry].value;
}

static void
show_words(const char *prefix, const struct smp2p *words)
{
	char line[320];
	int at = 0;

	line[0] = 0;
	for (unsigned i = 0; i < words->valid && i < 16 && at < (int)sizeof(line) - 40; i++) {
		char name[sizeof(words->entry[i].name) + 1];

		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s = %#x;", printable(name, sizeof(name), words->entry[i].name,
		    sizeof(words->entry[i].name)), words->entry[i].value);
	}
	printf("adsp: %u: %s: SMP2P version %u, features %#x, from processor %u to %u, flags %#x, %u of %u entries:%s\n", step, prefix,
	    words->version & 0xff, words->version >> 8, words->local, words->remote, words->flags, words->valid, words->total, line);
}

static void
show_crash_reason(void)
{
	char text[81];
	uint32_t size = 0, at = smem_item(ITEM_CRASH_REASON, &size);

	if (at == 0 || size == 0) {
		printf("adsp: %u: item %u, the DSP's last words: not there\n", step, ITEM_CRASH_REASON);
		return;
	}
	bzero(text, sizeof(text));
	smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	printable(text, sizeof(text), text, sizeof(text));
	if (text[0] == 0) {
		printf("adsp: %u: item %u, the DSP's last words (%u bytes): none\n", step, ITEM_CRASH_REASON, size);
	} else {
		printf("adsp: %u: THE AUDIO DSP'S LAST WORDS (item %u, %u bytes): \"%s\"\n", step, ITEM_CRASH_REASON, size, text);
	}
}

/* ---- the doorbells, and the mailbox to the always-on processor (board/wifi.c, steps 2 and 7) ------ */

#include "ipc.h"                     /* the mailbox's words and the doorbells' registers */

static struct block aoss = { "mailbox", 0, 0x400 };              /* where: the SoC file's ipc { }, at the start */

#define IPCC_LPASS              3u              /* dt: mboxes of qcom,smp2p-adsp and qcom,glink/adsp */

static struct block ipcc = { "ipcc", 0, 0x1000 };                /* where: the SoC file's ipc { }, at the start */

static struct {
	uint32_t glink, smp2p, aop, said;
	uint64_t since;
} doorbell;
static bool clear_aop_rings;            /* nobody else listens on this block (no wifi-wcn6750): the AOP's rings are ours to clear */

/*
 * The audio DSP's rings, counted and cleared. Another's ring (the Wi-Fi DSP's, the always-on
 * processor's) is left for whoever listens for it: IPCC names the same one until it is cleared,
 * so the look ends there. With nobody else on the block (no Wi-Fi DSP: the 10 Pro's radio is on
 * PCIe) the always-on processor's rings are cleared here: it rings after each mailbox message,
 * which nobody waits for, and the ring would hold the doorbells' interrupt high for good (Linux's
 * IPCC handler clears every ring).
 */
/* (kern.hakios.adsp_wakes, below: the first ring after the sleep's mark, and the last message to the AOP before it) */
static volatile uint32_t adsp_ring_armed;                /* 1 + the note's index */
#define ADSP_RING_LOG 24                                   /* (as ADSP_WAKE_RING) */
static uint32_t adsp_ring_log[ADSP_RING_LOG][2];         /* by the note's index: who rang first, ms after the mark */
static uint64_t adsp_ring_marked_at, adsp_aop_sent_at;
static char adsp_aop_sent[48];

static void
doorbells(void)
{
	for (unsigned i = 0; i < 8; i++) {
		uint32_t who = rd(ipcc.base + IPCC_RECEIVED);

		uint32_t armed = adsp_ring_armed;

		if (who != IPCC_NOBODY && armed != 0 && os_atomic_cmpxchg(&adsp_ring_armed, armed, 0u, relaxed)) {
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time() - adsp_ring_marked_at, &ns);
			adsp_ring_log[(armed - 1) % ADSP_RING_LOG][0] = who;
			adsp_ring_log[(armed - 1) % ADSP_RING_LOG][1] = (uint32_t)(ns / NSEC_PER_MSEC);
		}

		if (who != IPCC_NOBODY && who >> 16 == IPCC_AOP && clear_aop_rings) {
			wr(ipcc.base + IPCC_CLEAR, who);
			doorbell.aop++;
			continue;
		}
		if (who == IPCC_NOBODY || who >> 16 != IPCC_LPASS) {
			return;
		}
		wr(ipcc.base + IPCC_CLEAR, who);
		doorbell.glink += (who & 0xffff) == IPCC_GLINK;
		doorbell.smp2p += (who & 0xffff) == IPCC_SMP2P;
		if (doorbell.said < 24) {
			uint64_t now = now_us() - doorbell.since;

			doorbell.said++;
			printf("adsp: doorbell: +%llu.%03llu ms: signal %u of the audio DSP; heard and cleared\n", now / 1000, now % 1000,
			    who & 0xffff);
		}
	}
}

static uint32_t our_box;                /* where in the message memory our mailbox is; 0: not open */

static bool
mailbox_wait(uint32_t offset, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (rd(aoss.base + offset) == value) {
			return true;
		}
		sleep_us(100);
	}
	return rd(aoss.base + offset) == value;
}

static void
ring_aop(void)
{
	wr(ipcc.base + IPCC_SEND, IPCC_AOP << 16 | 0);
}

/* Linux's qmp_open(), as board/wifi.c does it; what is done already is found done. Under the mailbox's lock. */
static bool
mailbox_open(void)
{
	uint32_t box, size;

	need(&aoss);
	need(&ipcc);
	if (get(&aoss, "magic", QMP_MAGIC) != QMP_MAGIC_VALUE || get(&aoss, "version", QMP_VERSION) != 1) {
		printf("adsp: %u: not a mailbox this knows\n", step);
		return false;
	}
	box = get(&aoss, "our mailbox", QMP_OUR_BOX);
	size = get(&aoss, "our mailbox's size", QMP_OUR_BOX_SIZE);
	if (!qmp_box_usable(box, size, aoss.size)) {
		printf("adsp: %u: our mailbox is not where a message fits\n", step);
		return false;
	}
	if (rd(aoss.base + QMP_OUR_LINK) == QMP_UP && rd(aoss.base + QMP_OUR_LINK_ACK) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL) == QMP_UP && rd(aoss.base + QMP_THEIR_CHANNEL) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL_ACK) == QMP_UP) {
		printf("adsp: %u: the mailbox is open already (the Wi-Fi's start, or a kernel before this one, opened it)\n", step);
		our_box = box;
		return true;
	}
	put(&aoss, "their link, seen by us", QMP_THEIR_LINK_ACK, rd(aoss.base + QMP_THEIR_LINK));
	put(&aoss, "our link", QMP_OUR_LINK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_LINK_ACK, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR LINK within a second; taken down again\n", step);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_THEIR_CHANNEL, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT OPEN ITS CHANNEL within a second; ours is taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "their channel, seen by us", QMP_THEIR_CHANNEL_ACK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_CHANNEL_ACK, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR CHANNEL within a second; taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	printf("adsp: %u: THE MAILBOX TO THE ALWAYS-ON PROCESSOR IS OPEN\n", step);
	our_box = box;
	return true;
}

/* A message to the always-on processor (Linux's qmp_send()), under the lock the Wi-Fi's start takes too. */
static bool
mailbox_send_opt(const char *text, bool quiet)
{
	uint32_t words[QMP_MESSAGE / 4] = { 0 };
	bool sent = false;

	if (!leaving) {
		lck_mtx_lock(&hakios_aop_mailbox_lock);
	}
	if (aoss.base == 0 || (our_box == 0 && (leaving || !mailbox_open()))) {
		goto out;
	}
	strlcpy((char *)words, text, sizeof(words));
	strlcpy(adsp_aop_sent, text, sizeof(adsp_aop_sent));
	adsp_aop_sent_at = mach_absolute_time();
	if (!quiet) {
		printf("adsp: %u: about to tell the always-on processor \"%s\"\n", step, text);
		snprintf(last_write, sizeof(last_write), "step %u sent the always-on processor a message", step);
	}
	if (rd(aoss.base + our_box) != 0) {
		if (!quiet) {
			printf("adsp: %u: our mailbox still holds a message of %u bytes: not sent\n", step,
			    rd(aoss.base + our_box));
		}
		goto out;
	}
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		wr(aoss.base + our_box + 4 + 4 * i, words[i]);
	}
	wr(aoss.base + our_box, QMP_MESSAGE);
	(void)rd(aoss.base + our_box);
	ring_aop();
	if (!mailbox_wait(our_box, 0, 1000)) {
		if (!quiet) {
			printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT TAKE THE MESSAGE within a second; it is taken back\n",
			    step);
		}
		wr(aoss.base + our_box, 0);
		goto out;
	}
	if (!quiet) {
		printf("adsp: %u: the always-on processor has taken it\n", step);
	}
	sent = true;
out:
	if (!leaving) {
		lck_mtx_unlock(&hakios_aop_mailbox_lock);
	}
	return sent;
}

static bool
mailbox_send(const char *text)
{
	return mailbox_send_opt(text, false);
}

bool
hakios_aop_message(const char *text)
{
	return hakios_board_has(HAKIOS_HAS_SOC_SLEEP) && !leaving && mailbox_send_opt(text, true);
}

/* ---- RPMh: the DSP's two rails, asked for while it boots ------------------------------------------------ */

/*
 * The audio DSP's logic and memories run from LPASS's own rails, LCX and LMX (dt: vdd_cx and
 * vdd_mx of qcom,lpass@3700000 are PM7325 L5 and L4 "level" regulators, RPMh resources lcx.lvl and
 * lmx.lvl), which the boot loader leaves at retention (16). Linux and Android ask for level 384
 * while the DSP boots, until it says it has asked for its own (bit 2, "proxy-unvote"); without it
 * the DSP rang once and left "SFR Init: wdog or kernel error suspected." in its last words.
 *
 * A request goes to RPMh through the application processor's sequencer (dt: rsc@18200000, DRV 2,
 * qcom,tcs-offset 0xd00, qcom,tcs-config: TCSs 0 and 1 are for requests made at once), as Linux's
 * rpmh-rsc.c writes one: the command's message id, address and value into a TCS that is idle, the
 * command enabled and marked to be waited for, the TCS put in "active" mode and triggered, and its
 * bit in the status of completions looked for. A rail asked for by level is asked by position in
 * the list of its levels that the boot loader's command database keeps (cmd-db.c), the first
 * position at or above the level wanted.
 */
#define CMD_DB_PHYS             (hakios_board()->rpmh.cmd_db)           /* the SoC file's rpmh { } */
#define CMD_DB_SIZE             (hakios_board()->rpmh.cmd_db_size)

#include "cmd_db.h"

static const struct cmd_db_header *cmd_db;

static struct block rsc = { "rsc", 0, 0x10000 };        /* where: the SoC file's rpmh { }, at the start */
#define RSC_TCS_BASE            (hakios_board()->rpmh.tcs_offset)
#define RSC_IRQ_STATUS          (RSC_TCS_BASE + 0x04)   /* a bit per TCS: done */
#define RSC_IRQ_CLEAR           (RSC_TCS_BASE + 0x08)
#define RSC_TCS(n)              (RSC_TCS_BASE + 672 * (n))
#define TCS_WAIT_FOR_DONE       0x10
#define TCS_CONTROL             0x14
#define TCS_STATUS              0x18                    /* not zero: idle */
#define TCS_ENABLED             0x1c
#define TCS_COMMAND(c)          (0x30 + 20 * (c))       /* message id, address, value, status */
#define TCS_ACTIVE_MODE         (1u << 16)
#define TCS_TRIGGER             (1u << 24)
#define MSGID_WRITE_WAITED      (8u | 1u << 8 | 1u << 16)       /* four bytes, an answer wanted, a write */
#define RPMH_TCS                0                       /* the first of the two for requests made at once */

/* The level position RPMh takes for that rail and level; -1: not found. */
static int
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	uint16_t levels[16];
	unsigned count = 0;
	uint32_t at_rpmh;
	char text[160];
	int at;

	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_unmappable(CMD_DB_PHYS, CMD_DB_SIZE, VM_WIMG_WCOMB);
	}
	if (!hakios_cmd_db_valid(cmd_db)) {
		printf("adsp: %u: the boot loader's command database is not there\n", step);
		return -1;
	}
	at_rpmh = hakios_cmd_db_levels(cmd_db, CMD_DB_SIZE, name, levels, 16, &count);
	if (at_rpmh == 0) {
		printf("adsp: %u: RPMh has no \"%s\"\n", step, name);
		return -1;
	}
	at = snprintf(text, sizeof(text), "%s at %#x, levels:", name, at_rpmh);
	for (unsigned l = 0; l < count; l++) {
		at += snprintf(text + at, sizeof(text) - (size_t)at, " %u", levels[l]);
	}
	printf("adsp: %u: RPMh has %s\n", step, text);
	for (unsigned l = 0; l < count; l++) {
		if (levels[l] >= level) {
			*address = at_rpmh;
			return (int)l;
		}
	}
	return -1;
}

/* The two rails at that level (Linux's proxy request), or given back (level 0). True: RPMh has said done. */
static bool rails_locked(uint32_t level);
static uint32_t lpass_rails_refs;

static bool
rails(uint32_t level)
{
	bool done = true;

	if (!leaving) {
		hakios_rpmh_lock();
	}
	if (level != 0) {
		if (lpass_rails_refs == 0) {
			done = rails_locked(level);
		}
		if (done) {
			lpass_rails_refs++;
		}
	} else if (lpass_rails_refs > 0) {
		lpass_rails_refs--;
		if (lpass_rails_refs == 0) {
			done = rails_locked(0);
		}
	}
	if (!leaving) {
		hakios_rpmh_unlock();
	}
	return done;
}

/* Shared refcounted lcx.lvl / lmx.lvl vote helper for SLPI (board/slpi.c). */
bool
hakios_lpass_rails_vote(bool on)
{
	if (rsc.base == 0 && hakios_board() != NULL && hakios_board()->rpmh.rsc != 0) {
		rsc.phys = hakios_board()->rpmh.rsc;
	}
	return rails(on ? 384 : 0);
}

static volatile bool adsp_init_done;

bool
hakios_adsp_is_done(void)
{
	return adsp_init_done;
}

bool
hakios_adsp_mailbox_send(const char *text)
{
	if (aoss.base == 0 && hakios_board() != NULL && hakios_board()->ipc.aoss != 0) {
		aoss.phys = hakios_board()->ipc.aoss;
		ipcc.phys = hakios_board()->ipc.ipcc;
	}
	return mailbox_send(text);
}

static bool
rails_locked(uint32_t level)
{
	static const char *const names[2] = { "lcx.lvl", "lmx.lvl" };
	uint32_t addresses[2] = { 0, 0 }, values[2] = { 0, 0 }, done = 0;
	uint64_t began;

	for (unsigned r = 0; r < 2; r++) {
		int position = level == 0 ? 0 : rail_position(names[r], level, &addresses[r]);

		if (level == 0) {
			rail_position(names[r], 0, &addresses[r]);
		}
		if (position < 0 || addresses[r] == 0) {
			printf("adsp: %u: no position for %s at level %u: the rails are not asked\n", step, names[r], level);
			return false;
		}
		values[r] = (uint32_t)position;
	}
	need(&rsc);
	/* (the boot loader leaves the trigger set after its last request, done: idle is what the status says) */
	if (rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS) == 0) {
		printf("adsp: %u: TCS %u of the sequencer is busy (status %#x, control %#x): the rails are not asked\n", step, RPMH_TCS,
		    rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS), rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL));
		return false;
	}
	printf("adsp: %u: about to ask RPMh, through TCS %u, for lcx.lvl (%#x) = %u and lmx.lvl (%#x) = %u (level %u%s)\n", step,
	    RPMH_TCS, addresses[0], values[0], addresses[1], values[1], level, level == 0 ? ": given back" : "");
	snprintf(last_write, sizeof(last_write), "step %u asked RPMh for the audio DSP's rails at level %u", step, level);
	hold();
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	for (unsigned r = 0; r < 2; r++) {
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r), MSGID_WRITE_WAITED);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r) + 4, addresses[r]);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r) + 8, values[r]);
	}
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_WAIT_FOR_DONE, 3);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 3);
	hakios_barrier();
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~TCS_TRIGGER);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_ACTIVE_MODE);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_TRIGGER);
	began = now_us();
	while (now_us() - began < 100000) {
		done = rd(rsc.base + RSC_IRQ_STATUS) & (1u << RPMH_TCS);
		if (done) {
			break;
		}
		sleep_us(50);
	}
	printf("adsp: %u: RPMh %s after %llu us; the commands' status %#x %#x, the TCS's %#x\n", step, done ? "HAS DONE IT" :
	    "HAS NOT SAID DONE", now_us() - began, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(0) + 12),
	    rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(1) + 12), rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS));
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~(TCS_TRIGGER | TCS_ACTIVE_MODE));
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 0);
	return done != 0;
}

/* ---- step 1: the shared memory --------------------------------------------------------------------- */

static bool
step_survey(void)
{
	struct smp2p words;
	uint32_t size = 0;

	announce("read our partition with the audio DSP in the shared memory, and its items");
	show_partition();
	if (dsp_words(&words)) {
		show_words("the DSP's item (443) is there: it has run since the phone was started", &words);
	} else {
		printf("adsp: %u: the DSP's SMP2P item (443) is not there: it has not run since the phone was started\n", step);
	}
	printf("adsp: %u: our SMP2P item (429): %s; GLINK's descriptor (478): %s, our queue (479): %s, the DSP's (480): %s\n", step,
	    smem_item(ITEM_SMP2P_OURS, &size) ? "there" : "not there", smem_item(478, &size) ? "there" : "NOT THERE",
	    smem_item(479, &size) ? "there" : "NOT THERE", smem_item(480, &size) ? "there" : "not there (the DSP makes it)");
	show_crash_reason();
	need(&ipcc);
	printf("adsp: %u: the doorbells say %#x\n", step, rd(ipcc.base + IPCC_RECEIVED));
	return smem_partition(SMEM_US, SMEM_ADSP, &size, &size) != 0;
}

/* ---- step 2: the firmware -------------------------------------------------------------------------- */

#define ADSP_MEMORY             adsp_memory     /* dt: the reserved memory the DSP's node points at (memory-region) */
#define ADSP_MEMORY_SIZE        adsp_memory_size
static uint32_t adsp_memory, adsp_memory_size;  /* the board's adsp { } memory and memory_size */
static const char *adsp_firmware = "fw";        /* ... and its firmware directory */
static uint32_t charge_counter_divisor = 1;     /* ... and what its battery manager counts charge in */
#define PAS_ADSP                1               /* dt: qcom,pas-id */

/*
 * A file of /fw on the root file system, read whole into memory of ours: the system image, where
 * userland/build.sh puts fw-audio/ when it makes that image. It is compressed there, which the file
 * system undoes and the reading of the small image's memory below does not; and it is there only
 * once the root is mounted, so only adsp=1, which waits for that on its own thread, finds it so.
 */
static const uint8_t *
root_file(const char *name, uint64_t *size)
{
	char path[64];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	if (rootvnode == NULLVP) {
		return NULL;
	}
	snprintf(path, sizeof(path), "/%s/%s", adsp_firmware, name);
	if (vnode_lookup(path, 0, &vnode, context) != 0) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    attributes.va_data_size > ADSP_MEMORY_SIZE) {
		vnode_put(vnode);
		return NULL;
	}
	data = kalloc_data(attributes.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		return NULL;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		printf("adsp: %u: %s: read error %d, %d bytes left\n", step, path, error, left);
		kfree_data(data, attributes.va_data_size);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

static bool from_root;                  /* a file of the image came from the root (for the log) */

/* For the sound (board/sound.c): a file of /fw on the root, read whole into memory of ours, and given back. */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);   /* board/image.c */

const uint8_t *
hakios_adsp_fw_file(const char *name, uint64_t *size)
{
	/*
	 * fw/ of the small image first, where Darwin 26/27's boots have the phone's firmware (firmware/BOARD/fw/;
	 * their system image has no /fw): a copy, so that the caller gives back what it was given either way
	 * (hakios_adsp_fw_free()). Then the root's, as on 16.5.
	 */
	uint64_t found = 0;
	const uint8_t *in_image = hakios_image_file("fw", name, &found, NULL);
	uint8_t *copy;

	if (in_image != NULL && found != 0 && (copy = kalloc_data(found, Z_WAITOK)) != NULL) {
		memcpy(copy, in_image, found);
		*size = found;
		return copy;
	}
	return root_file(name, size);
}

void
hakios_adsp_fw_free(const uint8_t *data, uint64_t size)
{
	uint8_t *ours = __DECONST(uint8_t *, data);

	kfree_data(ours, size);
}

/*
 * A file of fw/ in the small image (ADSP=1 userland/build.sh puts fw-audio/ there), else of the board's firmware
 * directory on the root (above). *owned: whether it is memory of ours, read from the root, to be given back (at *size, its
 * own size), or the small image's, only lent. Each file says it for itself: an image of both kinds is given back file by
 * file, what was lent left alone.
 */
static const uint8_t *
image_file(const char *name, uint64_t *size, bool *owned)
{
	*owned = false;
	{
		const uint8_t *data = hakios_image_file("fw", name, size, NULL);  /* (board/image.c) */

		if (data != NULL) {
			return data;
		}
	}
	{
		const uint8_t *data = root_file(name, size);

		if (data != NULL) {
			from_root = true;
			*owned = true;
			return data;
		}
	}
	printf("adsp: %u: no fw/%s in the small image nor /%s/%s on the root: put the phone's /vendor/firmware_mnt/image/%s into "
	    "fw-audio/ and run SYSTEM=1 userland/build.sh (or ADSP=1, for the small image)\n", step, name, adsp_firmware, name, name);
	return NULL;
}

#include "mdt.h"                    /* the header file and its segments, checked */
#define MAX_SEGMENTS            48

static struct {
	const uint8_t *header;
	uint64_t header_size;
	bool header_owned;
	struct {
		uint32_t at;
		uint32_t file_size, memory_size;
		const uint8_t *file;
		uint64_t owned_size;            /* the file as read from the root, its own size; 0: lent, not ours to give back */
	} segment[MAX_SEGMENTS];
	unsigned segments;
	uint32_t size;
} image;

/* The image's files given back, those read into memory of ours, each at the size it was read at. */
static void
image_forget(void)
{
	if (image.header != NULL && image.header_owned) {
		void *data = (void *)(uintptr_t)image.header;

		kfree_data(data, image.header_size);
	}
	for (unsigned s = 0; s < image.segments; s++) {
		if (image.segment[s].file != NULL && image.segment[s].owned_size != 0) {
			void *data = (void *)(uintptr_t)image.segment[s].file;

			kfree_data(data, image.segment[s].owned_size);
		}
	}
	bzero(&image, sizeof(image));
	from_root = false;
}

static bool
step_firmware(void)
{
	struct elf_segment segment;
	const uint8_t *header;
	uint64_t size = 0, files = 0;
	uint32_t count, hashes = 0, lowest = ~0u, highest = 0, base;

	announce("find the audio DSP's image in the small image or on the root, and check it against its own header");
	image_forget();
	image.segments = 0;
	header = image_file("adsp.mdt", &size, &image.header_owned);
	if (header == NULL) {
		return false;
	}
	image.header = header;
	image.header_size = size;
	count = mdt_segment_count(header, size, MAX_SEGMENTS, PAGE_SIZE);
	if (count == 0) {
		printf("adsp: %u: adsp.mdt is not such a header (%llu bytes)\n", step, size);
		goto fail;
	}
	base = mdt_image_base(header, count, ADSP_MEMORY);       /* (a relocatable image: wherever its memory is) */
	for (uint32_t i = 0; i < count; i++) {
		char name[16];

		mdt_segment(header, i, &segment);
		if (!mdt_loaded(&segment)) {
			continue;
		}
		if (!mdt_within(&segment, base, ADSP_MEMORY_SIZE)) {
			printf("adsp: %u: segment %u (%#x, %#x bytes) is not within the DSP's memory\n", step, i, segment.paddr,
			    segment.memory_size);
			goto fail;
		}
		for (uint32_t j = 0; j < image.segments; j++) {
			if (!mdt_apart(segment.paddr - base, segment.memory_size, image.segment[j].at, image.segment[j].memory_size)) {
				printf("adsp: %u: segment %u (%#x, %#x bytes) is loaded over one before it\n", step, i, segment.paddr,
				    segment.memory_size);
				goto fail;
			}
		}
		image.segment[image.segments].at = segment.paddr - base;
		image.segment[image.segments].file_size = segment.file_size;
		image.segment[image.segments].memory_size = segment.memory_size;
		image.segment[image.segments].file = NULL;
		image.segment[image.segments].owned_size = 0;
		if (segment.file_size != 0) {
			uint64_t file_size = 0;
			bool owned = false;

			snprintf(name, sizeof(name), "adsp.b%02u", i);
			image.segment[image.segments].file = image_file(name, &file_size, &owned);
			if (image.segment[image.segments].file == NULL) {
				goto fail;
			}
			image.segment[image.segments].owned_size = owned ? file_size : 0;
			if (file_size != segment.file_size) {
				printf("adsp: %u: fw/%s has %llu bytes, the header says %u\n", step, name, file_size, segment.file_size);
				image.segments++;               /* (for its file to be given back) */
				goto fail;
			}
			files += file_size;
		}
		lowest = segment.paddr < lowest ? segment.paddr : lowest;
		highest = segment.paddr + segment.memory_size > highest ? segment.paddr + segment.memory_size : highest;
		image.segments++;
	}
	if (image.segments == 0 || lowest != base || !mdt_header_whole(header, count, size, &hashes)) {
		printf("adsp: %u: not what TrustZone takes: %u segments to load, the lowest at %#x; the header file has %llu bytes, "
		    "the header %u and the hashes %u\n", step, image.segments, lowest, size, 52 + 32 * count, hashes);
		goto fail;
	}
	image.header = header;
	image.header_size = size;
	image.size = ((highest + 0xfff) & ~0xfffu) - base;
	printf("adsp: %u: the image is whole (%s): a header of %llu bytes (%u of hashes), %u segments, %llu bytes of files, %#x "
	    "bytes of the DSP's %#x from %#x%s\n", step, from_root ? "from /fw on the root" : "from the small image", size, hashes,
	    image.segments, files, image.size, ADSP_MEMORY_SIZE, ADSP_MEMORY,
	    base != ADSP_MEMORY ? " (relocatable: moved there)" : "");
	return true;
fail:
	image_forget();
	image.segments = 0;
	return false;
}

/* ---- step 3: the mailbox --------------------------------------------------------------------------- */

static bool
step_mailbox(void)
{
	bool open;

	announce("open the mailbox to the always-on processor, unless it is open: words of its message memory, and its doorbell");
	lck_mtx_lock(&hakios_aop_mailbox_lock);
	open = mailbox_open();
	lck_mtx_unlock(&hakios_aop_mailbox_lock);
	return open;
}

/* ---- TrustZone, and stopping the DSP --------------------------------------------------------------- */

static LCK_MTX_DECLARE(dsp_lock, &adsp_lock_group);     /* the DSP being started or stopped */
static bool rails_asked;                /* our request for its rails stands (until it asks for its own, or is shut down) */
static bool dsp_started;
static bool stopped_by_its_word;
static uint32_t our_item;
static bool smp2p_agreed, smp2p_restart_acks, smp2p_restart_acked;

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	int result;

	function |= SCM_64 | SCM_SIP;
	printf("adsp: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	result = hakios_scm_call(function, arguments, first, second, third, answer);
	if (result == SCM_GAVE_UP) {
		printf("adsp: %u: TrustZone keeps saying the call was interrupted\n", step);
		return -1;
	}
	printf("adsp: %u: TrustZone returns %d, answer %#llx\n", step, result, *answer);
	return result;
}

static uint32_t
our_item_find(void)
{
	uint32_t size = 0, at = smem_item(ITEM_SMP2P_OURS, &size);

	return at != 0 && size >= sizeof(struct smp2p) ? at : 0;
}

/* What Linux does when the DSP rings for SMP2P: agree on the features once, and answer a restart. */
static void
dsp_listen(const struct smp2p *theirs)
{
	struct smp2p ours;

	if (our_item == 0 || !smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!smp2p_agreed) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return;
		}
		if (features != ours.version >> 8) {
			smem_poke(our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		smp2p_restart_acks = features & SMP2P_RESTART_ACKS;
		smp2p_agreed = true;
		printf("adsp: %u: the DSP and we agree on SMP2P: version %u, features %#x\n", step, ours.version & 0xff, features);
	}
	if (smp2p_restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != smp2p_restart_acked) {
		smp2p_restart_acked = !smp2p_restart_acked;
		printf("adsp: %u: the DSP's flags say it has restarted (%#x): answered in our flags (bit 1 = %u), and its SMP2P doorbell\n",
		    step, theirs->flags, smp2p_restart_acked);
		smem_poke(our_item + SMP2P_AT_FLAGS, (ours.flags & ~SMP2P_RESTART_ACK) | (smp2p_restart_acked ? SMP2P_RESTART_ACK : 0));
		hakios_barrier();
		wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	}
}

/* Linux's qcom_q6v5_request_stop(): our bit "stop", the DSP's "stop ack" waited for, our bit taken back. */
static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t at = our_item_find(), state, value_at;
	uint64_t asked, now;
	int entry = -1;

	if (at == 0 || !smem_peek(at, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || (ours.version & 0xff) != SMP2P_VERSION ||
	    (entry = smp2p_entry(&ours, OUR_ENTRY_STOP)) < 0) {
		printf("adsp: %u: the DSP is not asked to stop first: there is no SMP2P item of ours to ask it with\n", step);
		return false;
	}
	if (!dsp_words(&theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		printf("adsp: %u: the DSP is not asked to stop first: its item has no entry to answer in\n", step);
		return false;
	}
	state = dsp_state(&theirs);
	if (state & DSP_STOP_ACK) {
		printf("adsp: %u: the DSP is not asked to stop: its entry says %#x, that it has stopped when asked before\n", step, state);
		return true;
	}
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		printf("adsp: %u: the DSP is not asked to stop first: its entry says %#x, not \"up\"\n", step, state);
		return false;
	}
	need(&ipcc);
	value_at = at + SMP2P_AT_VALUE((uint32_t)entry);
	printf("adsp: %u: about to ask the DSP to stop: bit 0 of our entry \"%s\" at %#lx, and its SMP2P doorbell\n", step,
	    OUR_ENTRY_STOP, SMEM_PHYS + value_at);
	snprintf(last_write, sizeof(last_write), "step %u asked the audio DSP to stop", step);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	hakios_barrier();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (dsp_words(&theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	state = dsp_words(&theirs) ? dsp_state(&theirs) : 0;
	printf("adsp: %u: %s after %llu.%03llu ms; its entry says %#x\n", step, state & DSP_STOP_ACK ?
	    "THE AUDIO DSP ACKNOWLEDGES THE STOP" : "THE AUDIO DSP DOES NOT ACKNOWLEDGE THE STOP", (now - asked) / 1000,
	    (now - asked) % 1000, state);
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	hakios_barrier();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	return (state & DSP_STOP_ACK) != 0;
}

static void link_stop(void);

/* Asked to stop, then shut down by TrustZone, then the always-on processor told that the image is gone. */
static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;

	printf("adsp: %u: %s: the audio DSP is asked to stop, then TrustZone to shut it down\n", step, why);
	if (!leaving) {
		link_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	/*
	 * The rails at 384 again for TrustZone's shutdown, as Android's PIL does (subsys-pil-tz.c pil_shutdown_trusted: the
	 * proxy votes around the call): a DSP that has been up for minutes has let LCX and LMX down to retention, and on the
	 * 10 Pro the shutdown then failed and the phone reset on its way back to the loader (negroni-dev, 2026-11-10). Not
	 * on a panic's way out (no lock may be taken there).
	 */
	bool voted = !leaving && !rails_asked && rails(384);

	result = scm("to shut the audio DSP down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP, 0, 0, &answer);
	if (voted) {
		rails(0);
	}
	if (result != 0 || answer != 0) {
		tell("adsp: %u: TRUSTZONE DOES NOT SHUT THE AUDIO DSP DOWN: the call returns %d, its answer is %#llx (rails %s)\n", step,
		    result, answer, voted ? "asked for it" : rails_asked ? "still asked" : "NOT asked");
		return false;
	}
	tell("adsp: %u: THE AUDIO DSP IS SHUT DOWN (rails %s)\n", step, voted ? "asked for it" : rails_asked ? "still asked" :
	    "not asked");
	need(&ipcc);
	wr(ipcc.base + IPCC_DISABLE, IPCC_LPASS << 16 | IPCC_SMP2P);
	wr(ipcc.base + IPCC_DISABLE, IPCC_LPASS << 16 | IPCC_GLINK);   /* (both of the two step 7 listened for) */
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
	if (rails_asked) {
		rails(0);
		rails_asked = false;
	}
	return true;
}

/* ---- step 4: TrustZone takes the header ------------------------------------------------------------ */

static bool
step_header(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	if (image.segments == 0) {
		return false;
	}
	if (dsp_words(&words)) {
		show_words("the DSP has left words in the shared memory", &words);
		announce("ask TrustZone to shut down an audio DSP that a kernel before this one may have left running");
		if (!dsp_shutdown("it may be running")) {
			return false;
		}
		if (!stopped_by_its_word && !option("adsp_again")) {
			printf("adsp: %u: THE AUDIO DSP IS NOT STARTED AGAIN: it was shut down without having acknowledged a stop, and "
			    "with the Wi-Fi's DSP a start after that reset the phone (adsp_again=1 to try all the same)\n", step);
			return false;
		}
	} else {
		printf("adsp: %u: the DSP has left nothing in the shared memory: it has not run since the phone was started\n", step);
	}

	announce("hand the image's header to TrustZone to check its signature (image 1), in a page of ours");
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("adsp: %u: no memory\n", step);
		return false;
	}
	memcpy((void *)page, image.header, image.header_size);
	hakios_cache_flush(page, page + PAGE_SIZE);
	hakios_barrier();
	result = scm("to take the audio DSP's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_ADSP, kvtophys(page), 0, &answer);
	/* (TrustZone has taken its copy by the time the call returns: Linux's qcom_scm_pas_init_image() frees it then too) */
	kmem_free(kernel_map, page, PAGE_SIZE);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT TAKE THE HEADER: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("adsp: %u: TRUSTZONE ACCEPTS THE AUDIO DSP'S SIGNATURE FROM THIS KERNEL\n", step);

	announce("tell TrustZone where the image will be");
	result = scm("where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_ADSP, ADSP_MEMORY, image.size, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT TAKE THE PLACE: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("adsp: %u: TrustZone takes the place: %#x bytes at %#x\n", step, image.size, ADSP_MEMORY);
	return true;
}

/* ---- step 5: the image, in the DSP's memory --------------------------------------------------------- */

static bool image_written;

static uint64_t
segment_word(unsigned s, uint32_t at)
{
	uint64_t word = 0;

	for (unsigned b = 0; b < 8 && at + b < image.segment[s].file_size; b++) {
		word |= (uint64_t)image.segment[s].file[at + b] << (8 * b);
	}
	return word;
}

static bool
step_image(void)
{
	volatile uint64_t *dsp_memory;
	uint64_t written = 0, cleared = 0, wrong = 0;

	if (image.segments == 0) {
		return false;
	}
	announce("put the image's segments into the audio DSP's memory (memory of nobody's until TrustZone starts the DSP), "
	    "with zeroes where a segment is longer than its file, and read them back");
	dsp_memory = (volatile uint64_t *)ml_io_map_unmappable(ADSP_MEMORY, ADSP_MEMORY_SIZE, VM_WIMG_WCOMB);
	snprintf(last_write, sizeof(last_write), "step %u wrote the image at %#x", step, ADSP_MEMORY);
	for (unsigned s = 0; s < image.segments; s++) {
		volatile uint64_t *to = dsp_memory + image.segment[s].at / 8;

		/*
		 * (a segment's end need not be a multiple of eight -- the 10 Pro's are not, e.g. 0x3135a4 bytes -- and its last
		 * word is then written with zeroes past the end: those bytes are in the DSP's memory, before the next segment,
		 * which begins on a page)
		 */
		uint64_t end = (uint64_t)image.segment[s].at + ((image.segment[s].memory_size + 7) & ~7ull);

		if ((image.segment[s].at & 7) != 0 || end > ADSP_MEMORY_SIZE) {
			printf("adsp: %u: segment %u (at %#x, %#x bytes) does not begin at a multiple of eight bytes or does not fit: "
			    "not written\n", step, s, image.segment[s].at, image.segment[s].memory_size);
			ml_io_unmap((vm_offset_t)dsp_memory, ADSP_MEMORY_SIZE);
			return false;
		}
		for (uint32_t i = 0; i < image.segment[s].memory_size; i += 8) {
			to[i / 8] = segment_word(s, i);
		}
		written += image.segment[s].file_size;
		cleared += image.segment[s].memory_size - image.segment[s].file_size;
	}
	hakios_barrier();
	for (unsigned s = 0; s < image.segments; s++) {
		volatile uint64_t *from = dsp_memory + image.segment[s].at / 8;

		for (uint32_t i = 0; i < image.segment[s].memory_size; i += 8) {
			wrong += from[i / 8] != segment_word(s, i);
		}
	}
	printf("adsp: %u: %u segments, %llu bytes written and %llu cleared; read back, %llu words of eight bytes differ\n", step,
	    image.segments, written, cleared, wrong);
	hakios_barrier();
	ml_io_unmap((vm_offset_t)dsp_memory, ADSP_MEMORY_SIZE);
	image_written = wrong == 0;
	image_forget();                         /* (it is in the DSP's memory now: what was read of the root, given back) */
	return image_written;
}

/* ---- step 6: our SMP2P item ------------------------------------------------------------------------ */

static struct block smem_lock = { "shared memory's lock", 0, 0x1000 }; /* where: the SoC file's ipc { }, at the start */
#define LOCK_OWNER              0x000
#define LOCK_US                 1u

/* Our item made in the partition, as Linux's qcom_smem_alloc_private() makes one (board/wifi.c: our_item_make()). */
static bool
our_item_make(uint32_t partition)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (sizeof(struct smp2p) + 7) & ~7u, need_bytes = sizeof(entry) + item_size;
	uint32_t owner = ~0u, at;
	bool made = false;

	lck_mtx_lock(&hakios_smem_alloc_lock);         /* (the Wi-Fi's start allocates under the same hardware lock) */
	need(&smem_lock);
	printf("adsp: %u: about to take the lock (%#x), write an entry for item %u with %u bytes behind it at the partition's mark, "
	    "move the mark by %u, and release the lock\n", step, smem_lock.phys + LOCK_OWNER, ITEM_SMP2P_OURS, item_size, need_bytes);
	snprintf(last_write, sizeof(last_write), "step %u took the shared memory's lock", step);
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock.base + LOCK_OWNER, LOCK_US);
		owner = rd(smem_lock.base + LOCK_OWNER);
		if (owner == LOCK_US) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != LOCK_US) {
		printf("adsp: %u: THE LOCK IS HELD BY PROCESSOR %u AND STAYS SO FOR A SECOND: nothing is written\n", step, owner);
		lck_mtx_unlock(&hakios_smem_alloc_lock);
		return false;
	}
	if (!smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		printf("adsp: %u: the partition's marks make no sense: nothing is written\n", step);
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.item == ITEM_SMP2P_OURS ||
		    entry.size > header.size) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached) {
		printf("adsp: %u: the partition's entries do not end at its mark (+%#x, the mark is +%#x), or the item has appeared: "
		    "nothing is written\n", step, at, header.free_uncached);
		goto out;
	}
	if (at + need_bytes > header.free_cached) {
		printf("adsp: %u: no room: %u bytes wanted, %u free: nothing is written\n", step, need_bytes, header.free_cached - at);
		goto out;
	}
	smem_poke(partition + at, SMEM_CANARY | ITEM_SMP2P_OURS << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, item_size - (uint32_t)sizeof(struct smp2p));
	smem_poke(partition + at + 12, 0);
	hakios_barrier();
	smem_poke(partition + __offsetof(struct smem_partition, free_uncached), at + need_bytes);
	hakios_barrier();
	made = true;
out:
	wr(smem_lock.base + LOCK_OWNER, 0);
	printf("adsp: %u: the lock is released (it reads %u)\n", step, rd(smem_lock.base + LOCK_OWNER));
	lck_mtx_unlock(&hakios_smem_alloc_lock);
	return made;
}

static void glink_reset(void);

static bool
step_our_item(void)
{
	struct smem_partition header;
	struct smp2p ours;
	uint32_t cacheline = 0, size = 0, partition, name[4] = { 0 };

	announce("look for an SMP2P item of ours (429) in our partition with the audio DSP, make it if there is none, and fill it in");
	partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("adsp: %u: there is no such partition\n", step);
		return false;
	}
	our_item = our_item_find();
	if (our_item != 0) {
		printf("adsp: %u: item %u is there, at %#lx: a kernel before this one made it, and it is used again\n", step,
		    ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	} else {
		if (!our_item_make(partition)) {
			return false;
		}
		our_item = our_item_find();
		if (our_item == 0) {
			printf("adsp: %u: THE ITEM IS NOT FOUND where it was just made\n", step);
			return false;
		}
		printf("adsp: %u: item %u made, at %#lx\n", step, ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	}
	/* zeroes; from processor 0 to 2, room for 16 entries, "master-kernel" at zero, feature bit 0; last the version */
	snprintf(last_write, sizeof(last_write), "step %u filled in our SMP2P item", step);
	for (uint32_t at = 0; at < sizeof(ours); at += 4) {
		smem_poke(our_item + at, 0);
	}
	hakios_barrier();
	smem_poke(our_item, SMP2P_MAGIC);
	smem_poke(our_item + SMP2P_AT_PROCESSORS, SMEM_US | SMEM_ADSP << 16);
	strlcpy((char *)name, OUR_ENTRY_STOP, sizeof(name));
	for (uint32_t word = 0; word < 4; word++) {
		smem_poke(our_item + SMP2P_AT_NAME(0) + 4 * word, name[word]);
	}
	smem_poke(our_item + SMP2P_AT_COUNTS, 16 | 1u << 16);
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	hakios_barrier();
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	hakios_barrier();
	smp2p_agreed = smp2p_restart_acks = smp2p_restart_acked = false;
	need(&ipcc);
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	if (!smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || smp2p_entry(&ours, OUR_ENTRY_STOP) < 0) {
		printf("adsp: %u: OUR ITEM DOES NOT READ BACK AS WRITTEN\n", step);
		return false;
	}
	show_words("our item reads back", &ours);
	glink_reset();
	return true;
}

/* ---- step 7: the DSP, started ---------------------------------------------------------------------- */

/*
 * Android's kernel (this phone, dmesg): the image loaded at 8.92 s, "brought out of reset" at
 * 9.10, "error ready" 40 ms later; the audio services' protection domain up at 9.39.
 * Here (runs 085341 and later): the DSP's SMP2P item appears 17 ms after TrustZone returns, with
 * a ring of its SMP2P and GLINK doorbells; at 41 ms "slave-kernel" says 6, up and asking for its
 * own power, and our request for the rails is given back; at 2.2 s it adds "sleepstate_see".
 * Asked to stop, it acknowledges within 25 ms (0x10e), and it starts again in the same session.
 */
static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, ready_at = 0, limit;
	uint32_t state = 0, rang, changes = 0, wait_seconds = 10;
	int32_t result;
	bool have, spoke = false, handed_over = false;

	if (!image_written) {
		printf("adsp: %u: the image is not in place\n", step);
		return false;
	}
	PE_parse_boot_argn("adsp_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	announce("listen for the audio DSP's doorbells, ask RPMh for its rails, tell the always-on processor that its image is "
	    "loaded, and ask TrustZone to authenticate the image and let the DSP out of reset");
	need(&ipcc);
	for (unsigned i = 0; i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY && rang >> 16 == IPCC_LPASS; i++) {
		put(&ipcc, "heard", IPCC_CLEAR, rang);
	}
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_LPASS << 16 | IPCC_SMP2P);
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_LPASS << 16 | IPCC_GLINK);
	bzero(&doorbell, sizeof(doorbell));
	lck_mtx_lock(&dsp_lock);
	if (!rails(384)) {
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	rails_asked = true;
	if (!mailbox_send("{class: image, res: load_state, name: adsp, val: on}")) {
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	result = scm("to authenticate the audio DSP's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_ADSP, 0, 0,
	    &answer);
	doorbell.since = started = now_us();
	image_written = false;
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT START THE AUDIO DSP: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	printf("adsp: %u: TRUSTZONE HAS AUTHENTICATED THE IMAGE AND LET THE AUDIO DSP OUT OF RESET; watching for %u s\n", step,
	    wait_seconds);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		spoke = spoke || doorbell.glink + doorbell.smp2p != 0;
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "+%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = spoke = true;
			dsp_listen(&words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 3000000ull;
				printf("adsp: %u: THE AUDIO DSP SAYS IT IS UP: \"slave-kernel\" says %#x, %llu.%03llu ms after TrustZone started "
				    "it\n", step, state, (now - started) / 1000, (now - started) % 1000);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				printf("adsp: %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start: ours is "
				    "given back\n", step, (now - started) / 1000, (now - started) % 1000);
				lck_mtx_lock(&dsp_lock);
				if (rails_asked) {
					rails(0);
					rails_asked = false;
				}
				lck_mtx_unlock(&dsp_lock);
			}
			if (state & DSP_FATAL) {
				printf("adsp: %u: THE AUDIO DSP SAYS IT HAS GIVEN UP\n", step);
				show_crash_reason();
				break;
			}
		}
		sleep_us(200);
	}
	printf("adsp: %u: the watch is over after %llu ms; its doorbells heard: GLINK %u, SMP2P %u\n", step,
	    (now_us() - started) / 1000, doorbell.glink, doorbell.smp2p);
	show_partition();
	if (our_item != 0 && smem_peek(our_item, &words, sizeof(words))) {
		show_words("our item (429) now", &words);
	}
	{
		/* (what is at the bottom of our partition, entry by entry, as it is now) */
		uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
		struct smem_partition header;
		struct smem_entry entry;

		if (partition != 0 && smem_peek(partition, &header, sizeof(header))) {
			printf("adsp: %u: the partition's header: hosts %u and %u, size %#x, free from the bottom at +%#x, from the top at "
			    "+%#x; the table's line size %u\n", step, header.host0, header.host1, header.size, header.free_uncached,
			    header.free_cached, cacheline);
			for (uint32_t at = sizeof(header), n = 0; at + sizeof(entry) <= header.size && n < 8; n++) {
				smem_peek(partition + at, &entry, sizeof(entry));
				printf("adsp: %u:   +%#x: canary %#x item %u size %u padding %u/%u\n", step, at, entry.canary, entry.item,
				    entry.size, entry.padding_data, entry.padding_header);
				if (entry.canary != SMEM_CANARY) {
					break;
				}
				at += sizeof(entry) + entry.padding_header + entry.size;
			}
		}
	}
	if (state & DSP_FATAL) {
		return false;
	}
	if (ready_at == 0) {
		printf("adsp: %u: %s\n", step, spoke ? "THE AUDIO DSP RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE AUDIO DSP");
		show_crash_reason();
	}
	return ready_at != 0;
}

/* ---- GLINK (board/wifi.c; items 478 to 480 of our partition with the audio DSP) ------------------- */

#define ITEM_GLINK_DESCRIPTOR   478
#define ITEM_GLINK_OUR_QUEUE    479
#define ITEM_GLINK_THEIR_QUEUE  480
#include "glink_queue.h"             /* the descriptor's words, and the arithmetic of the two queues' marks */

#define GLINK_INTENT_REUSE      1u

struct glink_packet {
	struct glink_packet *next;
	uint32_t length;
	uint8_t data[];
};

/*
 * The channels we answer when the DSP opens them, each with our number for it and the intents
 * we give it when it is open both ways (how many buffers of which size the DSP may send into):
 * IPCRTR, which carries QRTR (dt: qcom,intents of qcom,adsp_qrtr), and apr_audio_svc, which
 * carries APR, the audio services' own protocol (below; Android's apr_tal_rpmsg.c asks for no
 * particular intents: what the DSP sends there is a few hundred bytes, up to a few kilobytes).
 */
enum { CHANNEL_QRTR, CHANNEL_APR, CHANNEL_PMIC, CHANNEL_PCIE, CHANNEL_FASTRPC, CHANNELS };

struct glink_channel {
	const char *name;
	uint32_t ours;                          /* our number for it */
	struct {
		uint32_t size, count;
	} intents[3];
	uint32_t theirs;                        /* the DSP's number for it; 0: it has not opened it */
	bool asked, acknowledged, open;         /* our open sent; acknowledged; both ways done and our intents told */
	bool request_answered, request_granted; /* our last request for an intent */
	struct {
		uint32_t id, size;
		bool there, in_use;
	} their_intents[128];                   /* what we may send into (the DSP gives adsp_apps 77 of 128 bytes) */
	struct {
		uint32_t size, fill;
		uint8_t *data;
		bool dropping;                  /* a packet too long for it is being let go of, piece by piece, to its end */
	} our_intents[24];                      /* what the DSP may send into; an intent's number is its place here + 1 */
	uint32_t our_intent_count;
	struct glink_packet *first, *last;      /* received, in order */
	uint32_t openings;                      /* how many times it has been open both ways since step 9 took up the link */
};

static LCK_MTX_DECLARE(glink_lock, &adsp_lock_group);
static struct {
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;
	bool up, broken;
	bool given_up;                          /* the DSP has said it has given up: nothing sent waits for it any more */
	uint32_t features;
	bool agreed;
	struct glink_channel channel[CHANNELS];
	uint32_t said, heard, trace;
	char others[4][33];                     /* the channels the DSP opens that nobody here speaks (for the log) */
} glink = {
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
		[CHANNEL_APR] = { .name = "apr_audio_svc", .ours = 2, .intents = { { 0x200, 8 }, { 0x1000, 4 }, { 0x2000, 2 } } },
		/* the battery manager's (battmgr below): answers of a few dozen bytes, a name of 128 */
		[CHANNEL_PMIC] = { .name = "PMIC_RTR_ADSP_APPS", .ours = 3, .intents = { { 0x200, 6 }, { 0x1000, 2 }, { 0, 0 } } },
		/* PCIe DRV (the vendor's pci-msm.c "pcie_drv" rpmsg): the DSP keeps RC0's link in L1ss for us while the processors
		 * sleep (board/pcie.c, the Wi-Fi's link sleep); a DSP that does not offer it leaves it closed */
		[CHANNEL_PCIE] = { .name = "pcie_drv", .ours = 4, .intents = { { 0x40, 4 }, { 0, 0 }, { 0, 0 } } },
		/* FastRPC's (board/fastrpc.c): its answers are 16 bytes each, a context and a value */
		[CHANNEL_FASTRPC] = { .name = "fastrpcglink-apps-dsp", .ours = 5, .intents = { { 0x40, 16 }, { 0x200, 2 }, { 0, 0 } } },
	},
};

/*
 * PCIe DRV (pci-msm.c msm_pcie_drv_send_rpmsg): a 24-byte header (version 1.0, msg_id 0xc command, seq, payload 16,
 * dev_id = RC index) and four words (command, dev_id, argument, 0); the DSP answers msg_id 0xa with our seq as its
 * reply_seq and a status word, 0 for done. One command at a time, up to 1 s for its answer.
 */
struct __attribute__((packed)) pcie_drv_header {
	uint16_t major, minor, msg_id, seq, reply_seq, payload_size;
	uint32_t dev_id;
	uint8_t reserved[8];
};
static struct {
	volatile uint32_t acks;
	volatile uint16_t reply_seq;
	volatile uint32_t status;
	uint16_t seq;
	uint32_t sent, timeouts, refused, odd;
} pcie_drv;
static LCK_GRP_DECLARE(pcie_drv_group, "hakios-pcie-drv");
static LCK_MTX_DECLARE(pcie_drv_lock, &pcie_drv_group);
static void
pcie_drv_input(const uint8_t *data, uint32_t length)
{
	struct pcie_drv_header h;
	uint32_t status;

	if (length < sizeof(h) + 4) { pcie_drv.odd++; return; }
	memcpy(&h, data, sizeof(h));
	if (h.msg_id != 0xa || h.payload_size != 4) { pcie_drv.odd++; return; }
	memcpy(&status, data + sizeof(h), 4);
	pcie_drv.status = status;
	pcie_drv.reply_seq = h.reply_seq;
	os_atomic_inc(&pcie_drv.acks, release);
	thread_wakeup((event_t)&pcie_drv.acks);
}
static int glink_send(struct glink_channel *channel, const void *data, uint32_t length);
int hakios_adsp_pcie_drv(uint32_t command, uint32_t argument);
int
hakios_adsp_pcie_drv(uint32_t command, uint32_t argument)
{
	struct __attribute__((packed)) { struct pcie_drv_header h; uint32_t word[4]; } m;
	uint32_t before;
	uint64_t start_ms;
	int error = 0;

	lck_mtx_lock(&pcie_drv_lock);
	if (!glink.up || !glink.channel[CHANNEL_PCIE].open) {
		lck_mtx_unlock(&pcie_drv_lock);
		return ENXIO;
	}
	bzero(&m, sizeof(m));
	m.h.major = 1; m.h.minor = 0; m.h.msg_id = 0xc; m.h.seq = pcie_drv.seq++; m.h.payload_size = 16; m.h.dev_id = 0;
	if (pcie_drv.seq == 0xffff) pcie_drv.seq = 0;
	m.word[0] = command; m.word[1] = 0; m.word[2] = argument;
	before = os_atomic_load(&pcie_drv.acks, acquire);
	if (glink_send(&glink.channel[CHANNEL_PCIE], &m, sizeof(m)) != 0) {
		lck_mtx_unlock(&pcie_drv_lock);
		return EIO;
	}
	pcie_drv.sent++;
	/* (up to a second for the answer, as battmgr waits for its own) */
	start_ms = now_us() / 1000;
	while (os_atomic_load(&pcie_drv.acks, acquire) == before) {
		uint64_t elapsed = now_us() / 1000 - start_ms;

		if (elapsed >= 1000) {
			error = ETIMEDOUT;
			break;
		}
		assert_wait_timeout((event_t)&pcie_drv.acks, THREAD_UNINT, (uint32_t)(1000 - elapsed), NSEC_PER_MSEC);
		if (os_atomic_load(&pcie_drv.acks, acquire) != before) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			break;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	if (error) pcie_drv.timeouts++;
	else if (pcie_drv.reply_seq != m.h.seq || pcie_drv.status != 0) { pcie_drv.refused++; error = EIO; }
	lck_mtx_unlock(&pcie_drv_lock);
	return error;
}
static int
sysctl_pcie_drv SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[200];
	snprintf(text, sizeof(text), "channel %s; sent %u acks %u timeouts %u refused %u odd %u last status %u",
	    glink.channel[CHANNEL_PCIE].open ? "open" : "NOT OPEN", pcie_drv.sent, pcie_drv.acks, pcie_drv.timeouts, pcie_drv.refused,
	    pcie_drv.odd, pcie_drv.status);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, pcie_drv, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_pcie_drv, "A",
    "the audio DSP's PCIe DRV channel: commands and answers");
static struct glink_channel *
glink_theirs(uint32_t theirs)
{
	for (unsigned c = 0; c < CHANNELS; c++) {
		if (glink.channel[c].theirs != 0 && glink.channel[c].theirs == theirs) {
			return &glink.channel[c];
		}
	}
	return NULL;
}

static bool
glink_find(void)
{
	uint32_t size = 0;

	glink.descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (glink.descriptor == 0 || size != 32) {
		return false;
	}
	glink.ours = smem_item(ITEM_GLINK_OUR_QUEUE, &glink.ours_size);
	glink.theirs = smem_item(ITEM_GLINK_THEIR_QUEUE, &glink.theirs_size);
	return glink.ours != 0 && glink.theirs != 0 && glink_queues_usable(glink.ours_size, glink.theirs_size);
}

static void
glink_reset(void)
{
	uint32_t size = 0, descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);

	if (descriptor == 0 || size != 32) {
		printf("adsp: %u: GLINK's descriptor (item %u) is not there: nothing to reset\n", step, ITEM_GLINK_DESCRIPTOR);
		return;
	}
	printf("adsp: %u: GLINK's descriptor at %#lx: our queue read to %#x and written to %#x, the DSP's read to %#x and written "
	    "to %#x\n", step, SMEM_PHYS + descriptor, smem_word(descriptor + GLINK_OUR_TAIL), smem_word(descriptor + GLINK_OUR_HEAD),
	    smem_word(descriptor + GLINK_THEIR_TAIL), smem_word(descriptor + GLINK_THEIR_HEAD));
	if (smem_word(descriptor + GLINK_OUR_HEAD) != 0 || smem_word(descriptor + GLINK_THEIR_TAIL) != 0) {
		printf("adsp: %u: about to write our two marks there (+4, +8): 0\n", step);
		smem_poke(descriptor + GLINK_OUR_HEAD, 0);
		smem_poke(descriptor + GLINK_THEIR_TAIL, 0);
		hakios_barrier();
	}
}

static uint32_t
glink_waiting(void)
{
	uint32_t unread = glink_queue_unread(smem_word(glink.descriptor + GLINK_THEIR_HEAD),
	    smem_word(glink.descriptor + GLINK_THEIR_TAIL), glink.theirs_size);

	/* (the head read before the bytes it says are there: the DSP wrote them before it moved the head) */
	hakios_barrier();
	return unread;
}

static void
glink_peek(void *to, uint32_t offset, uint32_t count)
{
	glink_queue_peek(smem + glink.theirs, glink.theirs_size, smem_word(glink.descriptor + GLINK_THEIR_TAIL), offset, to, count);
}

static void
glink_advance(uint32_t count)
{
	/* (every byte of them read before the tail gives their room back to the DSP) */
	hakios_barrier();
	smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
	    glink_queue_after(smem_word(glink.descriptor + GLINK_THEIR_TAIL), count, glink.theirs_size));
}

static uint32_t
glink_room(void)
{
	return glink_queue_room(smem_word(glink.descriptor + GLINK_OUR_HEAD), smem_word(glink.descriptor + GLINK_OUR_TAIL),
	           glink.ours_size);
}

static bool
glink_put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	volatile uint8_t *queue = (volatile uint8_t *)(uintptr_t)smem + glink.ours;
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), length = first_length + second_length;
	uint32_t padded = (length + 7) & ~7u;

	if (!glink.up || glink_room() < padded) {
		return false;
	}
	(void)glink_queue_put(queue, glink.ours_size, head, first, first_length, second, second_length);
	hakios_barrier();
	smem_poke(glink.descriptor + GLINK_OUR_HEAD, glink_queue_after(head, padded, glink.ours_size));
	hakios_barrier();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_GLINK);
	glink.said++;
	return true;
}

/*
 * What the DSP is sent last before each sleep, and what it sends first after (kern.hakios.adsp_wakes): GenericARMPE.cpp
 * marks the sleep (hakios_adsp_note_sleep) just before its wait and says after it whether the DSP woke it. Power round 15:
 * 16 of 17 DSP-woken sleeps ended 115-889 ms after they began, each wake ~4 s awake.
 */
#define ADSP_SENT_RING 4
#define ADSP_WAKE_RING 24
static struct { uint64_t at; uint32_t channel, word[3]; } adsp_sent[ADSP_SENT_RING];
static uint32_t adsp_sent_n;
static struct adsp_wake_note {
	uint64_t marked_at;
	uint32_t sent_channel[2], sent_word[2][3], sent_ms[2];  /* the two last sends: channel, words, ms before the mark */
	uint32_t got_channel, got_word[3], got_ms;              /* the first packet after the mark; got_channel CHANNELS: none yet */
	uint32_t by_dsp, length;
	uint32_t ctl_cmd, ctl_p1, ctl_p2, ctl_ms, ctl_n;        /* glink's own: the first after the mark, how many before the packet */
	uint32_t ring_who, ring_ms, aop_ms;                     /* the first IPCC ring after the mark (client << 16 | signal) */
	char aop[48];                                           /* the last message to the AOP before the mark, aop_ms before */
} adsp_wake[ADSP_WAKE_RING];
static uint32_t adsp_wake_n;
static volatile uint32_t adsp_wake_armed;                  /* 1 + the index of the note waiting for its first packet */

static uint64_t
adsp_abs_ms(uint64_t abs)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_MSEC;
}

static const char *
glink_name(unsigned command)
{
	static const char *const names[] = {
		"version", "version-ack", "open", "close", "open-ack", "intent", "done", "intent-request", "intent-request-ack",
		"data", "10", "close-ack", "data-more", "read-notify", "done-reuse", "signals"
	};

	return command < sizeof(names) / sizeof(names[0]) ? names[command] : "?";
}

static void
glink_say(unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };
	bool sent = glink_put(&message, sizeof(message), more, more_length);

	if (glink.trace > 0 || !sent) {
		glink.trace -= glink.trace > 0;
		printf("adsp: glink: > %s %u %#x%s\n", glink_name(command), param1, param2, sent ? "" : ": NO ROOM IN OUR QUEUE, not sent");
	}
}

static bool
glink_offer(struct glink_channel *channel, uint32_t size)
{
	uint32_t words[2] = { size, channel->our_intent_count + 1 }, i = channel->our_intent_count;

	if (i >= sizeof(channel->our_intents) / sizeof(channel->our_intents[0]) || size == 0 || size > 0x10000) {
		return false;
	}
	if (channel->our_intents[i].data != NULL && channel->our_intents[i].size != size) {
		/* (a slot offered before at another size: its buffer given back, not dropped -- the DSP decides the sizes) */
		kfree_data(channel->our_intents[i].data, channel->our_intents[i].size);
		channel->our_intents[i].data = NULL;
	}
	if (channel->our_intents[i].data == NULL) {
		channel->our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (channel->our_intents[i].data == NULL) {
		return false;
	}
	channel->our_intents[i].size = size;
	channel->our_intents[i].fill = 0;
	channel->our_intent_count++;
	glink_say(GLINK_INTENT, channel->ours, 1, words, sizeof(words));
	return true;
}

/* Everything the DSP has put into its queue, taken out and acted on (Linux's qcom_glink_native_rx()). With glink_lock held. */
static void
glink_pump(void)
{
	struct glink_message message;
	struct glink_channel *channel;
	uint32_t words[4];
	char name[33];

	while (glink.up && !glink.broken) {
		uint32_t waiting = glink_waiting(), length;
		uint64_t whole;
		uint32_t piece = 0;

		if (waiting < sizeof(message)) {
			return;
		}
		glink_peek(&message, 0, sizeof(message));
		if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			if (waiting < 16) {
				return;
			}
			glink_peek(words, 8, 8);
			piece = words[0];
		}
		whole = glink_message_length(&message, piece);   /* (64 bits: the counts are the DSP's) */
		length = whole > UINT32_MAX ? UINT32_MAX : (uint32_t)whole;
		if (whole > glink.theirs_size - 8) {
			printf("adsp: glink: A MESSAGE OF %u BYTES (%s %u %#x): not believed, and nothing more is read\n", length,
			    glink_name(message.command), message.param1, message.param2);
			glink.broken = true;
			return;
		}
		if (waiting < length) {
			return;
		}
		glink.heard++;
		if (message.command != GLINK_DATA && message.command != GLINK_DATA_MORE) {
			uint32_t armed = adsp_wake_armed;

			if (armed != 0) {
				struct adsp_wake_note *w = &adsp_wake[(armed - 1) % ADSP_WAKE_RING];

				if (w->ctl_n++ == 0) {
					w->ctl_cmd = message.command;
					w->ctl_p1 = message.param1;
					w->ctl_p2 = message.param2;
					w->ctl_ms = (uint32_t)adsp_abs_ms(mach_absolute_time() - w->marked_at);
				}
			}
		}
		if (glink.trace > 0 && message.command != GLINK_DATA && message.command != GLINK_DATA_MORE &&
		    message.command != GLINK_INTENT && message.command != GLINK_DONE_REUSE) {
			glink.trace--;
			printf("adsp: glink: < %s %u %#x\n", glink_name(message.command), message.param1, message.param2);
		}
		switch (message.command) {
		case GLINK_VERSION:
			if (message.param1 == GLINK_VERSION_1) {
				glink.features &= message.param2;
			}
			glink_advance(length);
			glink_say(GLINK_VERSION_ACK, GLINK_VERSION_1, glink.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			glink_advance(length);
			if (message.param1 == GLINK_VERSION_1 && message.param2 == glink.features) {
				glink.agreed = true;
			} else if (message.param1 != 0) {
				glink.features &= message.param2;
				glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
			}
			break;
		case GLINK_OPEN:
			bzero(name, sizeof(name));
			glink_peek(name, sizeof(message), message.param2 < sizeof(name) - 1 ? message.param2 : sizeof(name) - 1);
			glink_advance(length);
			channel = NULL;
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (strcmp(name, glink.channel[c].name) == 0) {
					channel = &glink.channel[c];
				}
			}
			if (channel == NULL) {
				printable(name, sizeof(name), name, sizeof(name));      /* (for the log, here and in step 9's) */
				printf("adsp: glink: the DSP opens \"%s\" as its channel %u: left unanswered, nobody here speaks it\n", name,
				    message.param1);
				for (unsigned i = 0; i < 4; i++) {
					if (glink.others[i][0] == 0) {
						strlcpy(glink.others[i], name, sizeof(glink.others[i]));
						break;
					}
				}
				break;
			}
			printf("adsp: glink: the DSP opens \"%s\" as its channel %u: acknowledged, and opened from our side as channel %u\n",
			    name, message.param1, channel->ours);
			channel->theirs = message.param1;
			glink_say(GLINK_OPEN_ACK, channel->theirs, 0, NULL, 0);
			if (!channel->asked) {
				uint32_t size = (uint32_t)strlen(channel->name) + 1;

				bzero(name, sizeof(name));
				strlcpy(name, channel->name, sizeof(name));
				glink_say(GLINK_OPEN, channel->ours, size, name, (size + 7) & ~7u);
				channel->asked = true;
			}
			break;
		case GLINK_OPEN_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].ours) {
					glink.channel[c].acknowledged = true;
				}
			}
			break;
		case GLINK_INTENT:
			channel = glink_theirs(message.param1);
			for (uint32_t i = 0; channel != NULL && i < message.param2; i++) {
				int place = -1;

				glink_peek(words, 8 + 8 * i, 8);
				/*
				 * (an intent we know of, told again, in its place -- looked for among all of them before a free one is
				 * taken: a free place before it, of an intent taken back, would have it twice, the old size kept beside
				 * the new, and a message sent into it at the old)
				 */
				for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
					if (channel->their_intents[n].there && channel->their_intents[n].id == words[1]) {
						place = (int)n;
						break;
					}
					if (!channel->their_intents[n].there && place < 0) {
						place = (int)n;
					}
				}
				if (place >= 0) {
					channel->their_intents[place].there = true;
					channel->their_intents[place].in_use = false;
					channel->their_intents[place].size = words[0];
					channel->their_intents[place].id = words[1];
				}
			}
			glink_advance(length);
			break;
		case GLINK_DONE:
		case GLINK_DONE_REUSE:
			channel = glink_theirs(message.param1);
			for (unsigned n = 0; channel != NULL && n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
				if (channel->their_intents[n].there && channel->their_intents[n].id == message.param2) {
					channel->their_intents[n].in_use = false;
					channel->their_intents[n].there = message.command == GLINK_DONE_REUSE;
				}
			}
			glink_advance(length);
			break;
		case GLINK_INTENT_REQUEST:
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				bool granted = glink_offer(channel, message.param2);

				glink_say(GLINK_INTENT_REQUEST_ACK, channel->ours, granted, NULL, 0);
			}
			break;
		case GLINK_INTENT_REQUEST_ACK:
			/*
			 * (the DSP answers with its own number for the channel, as it names it in everything it sends -- Linux's
			 * qcom_glink_handle_intent_req_ack() looks it up among the remote's numbers --, and its numbers and ours
			 * are counted apart: its refusal on its channel 1 is not the answer to what our channel 1 waits for)
			 */
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				channel->request_answered = true;
				channel->request_granted = message.param2 != 0;
			}
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE: {
			uint32_t intent = message.param2 - 1;

			channel = glink_theirs(message.param1);
			if (channel == NULL || intent >= channel->our_intent_count) {
				printf("adsp: glink: < data of %u bytes on channel %u for intent %u: NOT OURS, dropped\n", words[0],
				    message.param1, message.param2);
				glink_advance(length);
				break;
			}
			if (channel->our_intents[intent].dropping ||
			    words[0] > channel->our_intents[intent].size - channel->our_intents[intent].fill) {
				/*
				 * Too much for the intent: the whole packet is let go of, the pieces still to come with it, and the
				 * intent given back at its end -- not kept by the DSP as used for good, nor half filled for the next.
				 */
				if (!channel->our_intents[intent].dropping) {
					printf("adsp: glink: < data of %u bytes on channel %u for intent %u: TOO MUCH, the packet dropped\n",
					    words[0], message.param1, message.param2);
				}
				channel->our_intents[intent].dropping = words[1] != 0;
				channel->our_intents[intent].fill = 0;
				glink_advance(length);
				if (words[1] == 0) {
					glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
				}
				break;
			}
			glink_peek(channel->our_intents[intent].data + channel->our_intents[intent].fill, 16, words[0]);
			channel->our_intents[intent].fill += words[0];
			glink_advance(length);
			if (words[1] == 0) {
				struct glink_packet *packet = kalloc_data(sizeof(*packet) + channel->our_intents[intent].fill, Z_WAITOK);

				if (packet != NULL) {
					packet->next = NULL;
					packet->length = channel->our_intents[intent].fill;
					memcpy(packet->data, channel->our_intents[intent].data, packet->length);
					if (channel->last != NULL) {
						channel->last->next = packet;
					} else {
						channel->first = packet;
					}
					channel->last = packet;
				}
				channel->our_intents[intent].fill = 0;
				glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
			}
			break;
		}
		case GLINK_READ_NOTIFY:
			glink_advance(length);
			wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_GLINK);
			break;
		case GLINK_CLOSE:
			glink_advance(length);
			glink_say(GLINK_CLOSE_ACK, message.param1, 0, NULL, 0);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				printf("adsp: glink: THE DSP CLOSES \"%s\": closed from our side too, to be opened afresh if it opens it again\n",
				    channel->name);
				if (channel->asked) {
					glink_say(GLINK_CLOSE, channel->ours, 0, NULL, 0);
				}
				/* (as at the start: its intents and ours forgotten -- ours offered again, in the same memory, on a reopening) */
				channel->open = false;
				channel->theirs = 0;
				channel->asked = channel->acknowledged = false;
				bzero(channel->their_intents, sizeof(channel->their_intents));
				channel->our_intent_count = 0;
				for (unsigned n = 0; n < sizeof(channel->our_intents) / sizeof(channel->our_intents[0]); n++) {
					channel->our_intents[n].fill = 0;
					channel->our_intents[n].dropping = false;
				}
			}
			break;
		case GLINK_CLOSE_ACK:
		case GLINK_SIGNALS:
			glink_advance(length);
			break;
		default:
			printf("adsp: glink: A MESSAGE THIS DOES NOT KNOW (%u, %u, %#x): nothing more is read\n", message.command,
			    message.param1, message.param2);
			glink.broken = true;
			return;
		}
		for (unsigned c = 0; c < CHANNELS; c++) {
			channel = &glink.channel[c];
			if (channel->theirs != 0 && channel->acknowledged && !channel->open) {
				channel->open = true;
				channel->openings++;
				printf("adsp: glink: THE CHANNEL \"%s\" IS OPEN both ways (ours %u, the DSP's %u); telling the DSP our intents\n",
				    channel->name, channel->ours, channel->theirs);
				for (unsigned i = 0; i < 3; i++) {
					for (unsigned n = 0; n < channel->intents[i].count; n++) {
						glink_offer(channel, channel->intents[i].size);
					}
				}
			}
		}
	}
}

/*
 * One whole message to the DSP on a channel; waits up to five seconds for an intent of the DSP's that it fits, and
 * not at all once the DSP has said it has given up: a DSP that has died gives no intent back (board/wifi.c).
 */
static int
glink_send(struct glink_channel *channel, const void *data, uint32_t length)
{
	struct {
		struct glink_message message;
		uint32_t size, left;
	} header = { { GLINK_DATA, (uint16_t)channel->ours, 0 }, length, 0 };
	bool asked = false, fits;
	int found = -1;

	{
		uint32_t k = os_atomic_inc_orig(&adsp_sent_n, relaxed) % ADSP_SENT_RING;

		adsp_sent[k].at = mach_absolute_time();
		adsp_sent[k].channel = (uint32_t)(channel - glink.channel);
		bzero(adsp_sent[k].word, sizeof(adsp_sent[k].word));
		memcpy(adsp_sent[k].word, data, MIN(length, sizeof(adsp_sent[k].word)));
	}

	lck_mtx_lock(&glink_lock);
	if (glink.up && length + sizeof(header) + 8 > glink.ours_size - GLINK_RESERVE) {
		lck_mtx_unlock(&glink_lock);
		return EMSGSIZE;
	}
	for (unsigned waited = 0;; waited++) {
		glink_pump();
		if (!glink.up || !channel->open || glink.broken || glink.given_up) {
			lck_mtx_unlock(&glink_lock);
			return ENOTCONN;
		}
		found = -1;
		fits = false;
		for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
			if (!channel->their_intents[n].there || channel->their_intents[n].size < length) {
				continue;
			}
			fits = true;
			if (!channel->their_intents[n].in_use &&
			    (found < 0 || channel->their_intents[n].size < channel->their_intents[found].size)) {
				found = (int)n;
			}
		}
		if (found >= 0 && glink_room() >= ((length + sizeof(header) + 7) & ~7u)) {
			break;
		}
		if (!fits && !asked) {
			channel->request_answered = false;
			glink_say(GLINK_INTENT_REQUEST, channel->ours, length, NULL, 0);
			asked = true;
		}
		if (waited >= 5000 || (!fits && asked && channel->request_answered && !channel->request_granted)) {
			lck_mtx_unlock(&glink_lock);
			return found < 0 ? ENOBUFS : EAGAIN;
		}
		lck_mtx_unlock(&glink_lock);
		sleep_ms(1);
		lck_mtx_lock(&glink_lock);
	}
	channel->their_intents[found].in_use = true;
	header.message.param2 = channel->their_intents[found].id;
	glink_put(&header, sizeof(header), data, length);
	lck_mtx_unlock(&glink_lock);
	return 0;
}

/* ---- QRTR: hello, the services the DSP tells of, and ports of our own (board/mpss.c's, with the DSP's numbers) ---- */

/*
 * Ports of our own on the audio DSP's router, for the QMI clients of the rest of the kernel (sys/board/qrtr.h): the
 * sensors' hub, Qualcomm's SSC, is one of the services this DSP offers (400, board/ssc.c). It is the modem's code
 * (board/mpss.c: why each thing is done so is said there), with what differs: no servers of ours to tell of (a lookup
 * of the DSP's is said and left unanswered, as before), and the link's thread also carries APR and the battery's
 * channel.
 */
#include "qrtr_frame.h"             /* the header in either version, its constants, and where the datagram is */
#define HAKIOS_QRTR_MAX         8192            /* the most a datagram holds, either way */
#define QRTR_FIRST_PORT         0x4000u         /* where Linux begins numbering ports that ask for no number */

struct hakios_qrtr_port {
	uint32_t number;                        /* 0: free */
	hakios_qrtr_receive_t receive;
	hakios_qrtr_server_t server;
	void *context;
	struct {
		uint32_t service, instance;     /* the instance as on the wire: version | instance << 8; 0: any */
		bool asked;
		bool fresh;                     /* not yet told of the services that were there before it */
	} lookups[4];
};

static LCK_MTX_DECLARE(qrtr_lock, &adsp_lock_group);    /* the tables below */
static LCK_MTX_DECLARE(qrtr_calling, &adsp_lock_group); /* held by the link's thread around a callback */
static struct hakios_qrtr_port qrtr_ports[8];
static struct {
	uint32_t service, instance, node, port;
	bool there;
} qrtr_servers[64];
static uint32_t qrtr_peer, qrtr_in, qrtr_out, qrtr_hellos, qrtr_lookups;
static uint32_t qrtr_hello_answered;    /* the opening of "IPCRTR" (its count) whose hello has been answered; 0: none */
static uint32_t qrtr_next_port = QRTR_FIRST_PORT;
static thread_t link_thread_is;

static int
qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port, const void *data, uint32_t length)
{
	uint32_t padded = (length + 3) & ~3u;
	struct qrtr_header *packet;
	int error;

	if (length == 0 || length > HAKIOS_QRTR_MAX) {
		return EMSGSIZE;
	}
	packet = kalloc_data(sizeof(*packet) + padded, Z_WAITOK | Z_ZERO);
	if (packet == NULL) {
		return ENOMEM;
	}
	packet->version = 1;
	packet->type = type;
	packet->from_node = QRTR_US;
	packet->from_port = from_port;
	packet->size = length;
	packet->to_node = to_node;
	packet->to_port = to_port;
	memcpy(packet + 1, data, length);
	error = glink_send(&glink.channel[CHANNEL_QRTR], packet, (uint32_t)sizeof(*packet) + padded);
	kfree_data(packet, sizeof(*packet) + padded);
	qrtr_out += error == 0;
	return error;
}

static bool
qrtr_matches(uint32_t service, uint32_t instance, unsigned server)
{
	return qrtr_servers[server].there && qrtr_servers[server].service == service &&
	       (instance == 0 || qrtr_servers[server].instance == instance);
}

/* Everybody who looked a service up is told that it has come, or gone. From the link's thread. */
static void
qrtr_tell(uint32_t service, uint32_t instance, uint32_t node, uint32_t port, bool arrived)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		for (unsigned l = 0; l < 4; l++) {
			hakios_qrtr_server_t server = NULL;
			void *context;

			lck_mtx_lock(&qrtr_lock);
			if (qrtr_ports[p].number != 0 && qrtr_ports[p].lookups[l].asked && !qrtr_ports[p].lookups[l].fresh &&
			    qrtr_ports[p].lookups[l].service == service &&
			    (qrtr_ports[p].lookups[l].instance == 0 || qrtr_ports[p].lookups[l].instance == instance)) {
				server = qrtr_ports[p].server;
			}
			context = qrtr_ports[p].context;
			lck_mtx_unlock(&qrtr_lock);
			if (server != NULL) {
				server(context, arrived, service, instance & 0xff, instance >> 8, node, port);
			}
		}
	}
}

static void
qrtr_control(const struct qrtr_header *header, const struct qrtr_control *control)
{
	struct qrtr_control hello = { .command = QRTR_HELLO };
	int found = -1, error;
	uint32_t opening;

	switch (control->command) {
	case QRTR_HELLO:
		/*
		 * (answered once each time the channel is opened: two that answer every hello never end. A DSP that closes
		 * "IPCRTR" and opens it again starts its router afresh on it, says hello again, and until ours comes back
		 * takes us for a node that is not there -- tells nothing, answers nothing -- as on the first opening)
		 */
		qrtr_hellos++;
		lck_mtx_lock(&glink_lock);
		opening = glink.channel[CHANNEL_QRTR].openings;
		lck_mtx_unlock(&glink_lock);
		if (opening == qrtr_hello_answered) {
			break;
		}
		qrtr_hello_answered = opening;
		error = qrtr_out_packet(QRTR_HELLO, QRTR_CONTROL, header->from_node, QRTR_CONTROL, &hello, sizeof(hello));
		printf("adsp: qrtr: HELLO FROM NODE %u; ours to it: %s\n", header->from_node, error == 0 ? "SENT" : "NOT SENT");
		break;
	case QRTR_NEW_SERVER:
		lck_mtx_lock(&qrtr_lock);
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]) {
				found = (int)i;
				break;
			}
			if (!qrtr_servers[i].there && found < 0) {
				found = (int)i;
			}
		}
		if (found >= 0) {
			qrtr_servers[found].there = true;
			qrtr_servers[found].service = control->words[0];
			qrtr_servers[found].instance = control->words[1];
			qrtr_servers[found].node = control->words[2];
			qrtr_servers[found].port = control->words[3];
		}
		lck_mtx_unlock(&qrtr_lock);
		printf("adsp: qrtr: a service: %u (%#x), version %u, instance %u, at node %u port %u\n", control->words[0],
		    control->words[0], control->words[1] & 0xff, control->words[1] >> 8, control->words[2], control->words[3]);
		qrtr_tell(control->words[0], control->words[1], control->words[2], control->words[3], true);
		break;
	case QRTR_DEL_SERVER:
	case QRTR_BYE:
		if (control->command == QRTR_BYE) {
			printf("adsp: qrtr: BYE from node %u\n", header->from_node);
		}
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			bool gone;

			lck_mtx_lock(&qrtr_lock);
			gone = qrtr_servers[i].there && (control->command == QRTR_BYE ? qrtr_servers[i].node == header->from_node :
			    qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]);
			qrtr_servers[i].there = qrtr_servers[i].there && !gone;
			lck_mtx_unlock(&qrtr_lock);
			if (gone) {
				printf("adsp: qrtr: service %u at node %u port %u has gone\n", qrtr_servers[i].service, qrtr_servers[i].node,
				    qrtr_servers[i].port);
				qrtr_tell(qrtr_servers[i].service, qrtr_servers[i].instance, qrtr_servers[i].node, qrtr_servers[i].port, false);
			}
		}
		break;
	case QRTR_NEW_LOOKUP:
		/* the DSP looks for a service of ours (a protection domain's locator, say): there are none */
		if (qrtr_lookups++ < 16) {
			tell("adsp: qrtr: the DSP looks for service %u (%#x), instance %u: nobody here offers it\n", control->words[0],
			    control->words[0], control->words[1]);
		}
		break;
	default:
		break;
	}
}

/* A message from the channel: one datagram. From the link's thread, with qrtr_calling held. */
static void
qrtr_input(const uint8_t *data, uint32_t length)
{
	struct qrtr_header header;
	hakios_qrtr_receive_t receive = NULL;
	void *context = NULL;
	uint32_t at;

	switch (qrtr_frame(data, length, &header, &at)) {
	case QRTR_FRAME_NO_DATAGRAM:
		printf("adsp: qrtr: %u bytes that are no datagram (they begin %#x)\n", length, length ? data[0] : 0);
		return;
	case QRTR_FRAME_SIZE_WRONG:
		printf("adsp: qrtr: a datagram of %u bytes in a message of %u: dropped\n", header.size, length);
		return;
	case QRTR_FRAME_OK:
		break;
	}
	qrtr_in++;
	if (qrtr_peer == 0) {
		qrtr_peer = header.from_node;
	}
	if (header.type == QRTR_RESUME_TX) {
		return;
	}
	if (header.confirm) {
		struct qrtr_control resume = { .command = QRTR_RESUME_TX, .words = { header.to_node, header.to_port } };

		qrtr_out_packet(QRTR_RESUME_TX, header.to_port, header.from_node, header.from_port, &resume, sizeof(resume));
	}
	if (header.to_port == QRTR_CONTROL || header.type == QRTR_HELLO || header.type == QRTR_BYE ||
	    header.type == QRTR_NEW_SERVER || header.type == QRTR_DEL_SERVER || header.type == QRTR_NEW_LOOKUP) {
		struct qrtr_control control = { 0 };

		memcpy(&control, data + at, header.size < sizeof(control) ? header.size : sizeof(control));
		qrtr_control(&header, &control);
		return;
	}
	lck_mtx_lock(&qrtr_lock);
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		if (qrtr_ports[p].number == header.to_port && header.type == QRTR_DATA) {
			receive = qrtr_ports[p].receive;
			context = qrtr_ports[p].context;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	if (receive != NULL) {
		receive(context, header.from_node, header.from_port, data + at, header.size);
	} else if (qrtr_in <= 64) {
		printf("adsp: qrtr: a datagram of %u bytes from node %u port %u to our port %u: nobody here listens there\n", header.size,
		    header.from_node, header.from_port, header.to_port);
	}
}

/* Lookups made since the last look are told of the services that were there before them. From the link's thread. */
static void
qrtr_fresh(void)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		for (unsigned l = 0; l < 4; l++) {
			hakios_qrtr_server_t server;
			uint32_t service, instance;
			void *context;

			lck_mtx_lock(&qrtr_lock);
			if (qrtr_ports[p].number == 0 || !qrtr_ports[p].lookups[l].fresh) {
				lck_mtx_unlock(&qrtr_lock);
				continue;
			}
			qrtr_ports[p].lookups[l].fresh = false;
			server = qrtr_ports[p].server;
			service = qrtr_ports[p].lookups[l].service;
			instance = qrtr_ports[p].lookups[l].instance;
			context = qrtr_ports[p].context;
			lck_mtx_unlock(&qrtr_lock);
			for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]) && server != NULL; i++) {
				if (qrtr_matches(service, instance, i)) {
					server(context, true, qrtr_servers[i].service, qrtr_servers[i].instance & 0xff,
					    qrtr_servers[i].instance >> 8, qrtr_servers[i].node, qrtr_servers[i].port);
				}
			}
		}
	}
}

static struct hakios_qrtr_port *
qrtr_open(hakios_qrtr_receive_t receive, hakios_qrtr_server_t server, void *context)
{
	struct hakios_qrtr_port *port = NULL;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]) && port == NULL; p++) {
		if (qrtr_ports[p].number == 0) {
			port = &qrtr_ports[p];
			bzero(port, sizeof(*port));
			port->number = qrtr_next_port++;
			port->receive = receive;
			port->server = server;
			port->context = context;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	return port;
}

static int
qrtr_send(struct hakios_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length)
{
	if (port == NULL || port->number == 0 || length > HAKIOS_QRTR_MAX) {
		return EINVAL;
	}
	return qrtr_out_packet(QRTR_DATA, port->number, node, to, data, (uint32_t)length);
}

static int
qrtr_lookup(struct hakios_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	int error = ENOSPC;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned l = 0; l < 4 && error != 0 && port != NULL && port->number != 0; l++) {
		if (!port->lookups[l].asked) {
			port->lookups[l].service = service;
			port->lookups[l].instance = instance != 0 ? (version & 0xff) | instance << 8 : 0;
			port->lookups[l].asked = true;
			port->lookups[l].fresh = true;
			error = 0;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	return error;
}

static void
qrtr_close(struct hakios_qrtr_port *port)
{
	struct qrtr_control gone = { .command = QRTR_DEL_CLIENT, .words = { QRTR_US, port ? port->number : 0 } };
	bool outside = current_thread() != link_thread_is;

	if (port == NULL || port->number == 0) {
		return;
	}
	if (outside) {
		lck_mtx_lock(&qrtr_calling);            /* (a callback of the port's that is running ends first) */
	}
	lck_mtx_lock(&qrtr_lock);
	port->number = 0;
	lck_mtx_unlock(&qrtr_lock);
	if (outside) {
		lck_mtx_unlock(&qrtr_calling);
	}
	if (qrtr_peer != 0 && glink.channel[CHANNEL_QRTR].open) {
		qrtr_out_packet(QRTR_DEL_CLIENT, gone.words[1], qrtr_peer, QRTR_CONTROL, &gone, sizeof(gone));
	}
}

static const struct hakios_qrtr_ops qrtr_ops = { .open = qrtr_open, .send = qrtr_send, .lookup = qrtr_lookup, .close = qrtr_close };

/* The audio DSP's QRTR for the rest of the kernel: NULL until the link is up (sys/board/qrtr.h). */
const struct hakios_qrtr_ops *
hakios_adsp_qrtr(void)
{
	return glink.channel[CHANNEL_QRTR].open ? &qrtr_ops : NULL;
}

/* FastRPC's channel, for board/fastrpc.c: whether it is open both ways, and one message on it (may sleep). */
bool
hakios_adsp_fastrpc_open(void)
{
	return glink.up && glink.channel[CHANNEL_FASTRPC].open;
}

int
hakios_adsp_fastrpc_send(const void *message, uint32_t length)
{
	if (!hakios_adsp_fastrpc_open()) {
		return ENXIO;
	}
	return glink_send(&glink.channel[CHANNEL_FASTRPC], message, length);
}

/* ---- APR: the audio services' protocol, on the channel apr_audio_svc ------------------------------------- */

/*
 * What Android's audio drivers say to the DSP's audio services (Linux: drivers/soc/qcom/apr.c,
 * include/linux/soc/qcom/apr.h; Android's q6core.c): a packet of a header of eight words -- a
 * word of kind, header length and version and the packet's length, who it is from and to (a
 * service, a domain, a port each: we are domain 5, the DSP 4), a token the answer carries back,
 * an opcode -- and what the opcode takes. The DSP's core service (3) answers whether the audio
 * services are up (AVCS_CMD_ADSP_EVENT_GET_STATE, which Android asks again and again after the DSP
 * has started, until the answer is 1) and which services it has and in which versions.
 */
#define APR_DOMAIN_ADSP                 4
#define APR_DOMAIN_APPS                 5
#define APR_SVC_ADSP_CORE               3
#define APR_MSG_TYPE_SEQ_CMD            2
#define APR_HDR_FIELD(type, bytes)      ((uint16_t)((type) << 8 | ((bytes) / 4) << 4))      /* version 0 */
#define APR_BASIC_RSP_RESULT            0x000110e8u
#define AVCS_GET_VERSIONS               0x00012905u
#define AVCS_GET_VERSIONS_RSP           0x00012906u
#define AVCS_CMD_ADSP_EVENT_GET_STATE   0x0001290cu
#define AVCS_CMDRSP_ADSP_EVENT_GET_STATE 0x0001290du

struct apr_header {
	uint16_t field, size;
	uint8_t from_service, from_domain;
	uint16_t from_port;
	uint8_t to_service, to_domain;
	uint16_t to_port;
	uint32_t token, opcode;
};

static struct {
	uint32_t opcode, token, length;
	uint32_t words[64];
	bool there;                     /* (written and read with __atomic_*: set after the rest) */
} apr_answer;
static uint32_t apr_in, apr_out, apr_next_token = 1;
static bool audio_up;                   /* the core service has said that the audio services are up (step 11) */
static uint32_t apr_waited_for;         /* the token a question waits for the answer to; 0: none */
static hakios_apr_events_t apr_events; /* the sound's (board/sound.c): what nobody waits for */
static hakios_apr_events_t apr_events_second;  /* the microphones' (board/mic.c) */
static LCK_MTX_DECLARE(apr_lock, &adsp_lock_group);     /* one question at a time */

/* A packet from the DSP's audio services. From the link's thread. */
static void
apr_input(const uint8_t *data, uint32_t length)
{
	struct apr_header header;
	uint32_t header_length, payload;

	if (length < sizeof(header)) {
		printf("adsp: apr: %u bytes, no APR packet\n", length);
		return;
	}
	memcpy(&header, data, sizeof(header));
	header_length = ((header.field >> 4) & 0xf) * 4;
	if (header_length < sizeof(header) || header_length > length || header.size < header_length) {
		printf("adsp: apr: a header of %u bytes in a packet of %u that says it has %u: dropped\n", header_length, length,
		    header.size);
		return;
	}
	payload = (header.size < length ? header.size : length) - header_length;
	apr_in++;
	if (header.token != apr_waited_for || apr_waited_for == 0) {
		hakios_apr_events_t events = apr_events;
		uint32_t words[64];

		bzero(words, sizeof(words));
		memcpy(words, data + header_length, payload < sizeof(words) ? payload : sizeof(words));
		if (events != NULL && events(header.from_service, header.from_port, header.opcode, header.token, words,
		    payload < sizeof(words) ? payload : sizeof(words))) {
			return;
		}
		events = apr_events_second;
		if (events != NULL && events(header.from_service, header.from_port, header.opcode, header.token, words,
		    payload < sizeof(words) ? payload : sizeof(words))) {
			return;
		}
	}
	if (apr_in <= 40) {
		uint32_t w[4] = { 0, 0, 0, 0 };

		memcpy(w, data + header_length, payload < sizeof(w) ? payload : sizeof(w));
		printf("adsp: apr: < from service %u of domain %u (port %u) to %u of %u (port %u): opcode %#x, token %u, %u bytes: %#x %#x "
		    "%#x %#x\n", header.from_service, header.from_domain, header.from_port, header.to_service, header.to_domain,
		    header.to_port, header.opcode, header.token, payload, w[0], w[1], w[2], w[3]);
	}
	/*
	 * Kept only as the answer to the question waited for: a packet nobody took that came while a question waited (or
	 * after its asker had let go of apr_lock and went on reading apr_answer) is not to stand in for its answer.
	 */
	if (header.token == 0 || header.token != __atomic_load_n(&apr_waited_for, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (__atomic_load_n(&apr_answer.there, __ATOMIC_ACQUIRE)) {
		/* the first answer to the question stands: a second packet with the same token (a basic result after the
		 * command's own) would be written over it while the asker on another core is copying it out */
		return;
	}
	bzero(apr_answer.words, sizeof(apr_answer.words));
	memcpy(apr_answer.words, data + header_length, payload < sizeof(apr_answer.words) ? payload : sizeof(apr_answer.words));
	apr_answer.length = payload;
	apr_answer.opcode = header.opcode;
	apr_answer.token = header.token;
	/* (the words before the flag, for the waiter on another core: released, and acquired there) */
	__atomic_store_n(&apr_answer.there, true, __ATOMIC_RELEASE);
}

/*
 * A command to one of the DSP's services (and its answer waited for, with ms): true when it was
 * sent and, if waited for, answered; the answer is in apr_answer and, if asked for, in *answer.
 * The port is the service's own numbering of what the command is for (ASM: session << 8 | stream).
 */
bool
hakios_adsp_apr(uint8_t service, uint16_t port, uint32_t token, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t ms, struct hakios_apr_answer *answer)
{
	uint8_t packet[sizeof(struct apr_header) + 256];
	struct apr_header *header = (struct apr_header *)packet;
	bool answered = false;
	int error;

	if (length > sizeof(packet) - sizeof(*header) || !glink.channel[CHANNEL_APR].open) {
		return false;
	}
	bzero(packet, sizeof(packet));
	header->field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD, sizeof(*header));
	header->size = (uint16_t)(sizeof(*header) + length);
	header->from_service = service;
	header->from_domain = APR_DOMAIN_APPS;
	header->from_port = port;
	header->to_service = service;
	header->to_domain = APR_DOMAIN_ADSP;
	header->to_port = port;
	header->opcode = opcode;
	if (length != 0) {
		memcpy(packet + sizeof(*header), payload, length);
	}
	if (ms == 0) {
		/* (sent and not waited for: what comes back is the events' handler's) */
		header->token = token;
		error = glink_send(&glink.channel[CHANNEL_APR], packet, (uint32_t)sizeof(*header) + length);
		apr_out += error == 0;
		return error == 0;
	}
	lck_mtx_lock(&apr_lock);
	if (token == 0) {
		token = apr_next_token++;
		if (apr_next_token >= 0x01000000u) {
			apr_next_token = 1;
		}
	}
	header->token = token;
	apr_answer.there = false;
	__atomic_store_n(&apr_waited_for, token, __ATOMIC_RELEASE);
	error = glink_send(&glink.channel[CHANNEL_APR], packet, (uint32_t)sizeof(*header) + length);
	if (error != 0) {
		printf("adsp: apr: > opcode %#x to service %u: NOT SENT (%d)\n", opcode, service, error);
	} else {
		apr_out++;
		for (uint32_t waited = 0; waited < ms && !answered; waited++) {
			if (__atomic_load_n(&apr_answer.there, __ATOMIC_ACQUIRE) && apr_answer.token == token) {
				answered = true;
				if (answer != NULL) {
					answer->opcode = apr_answer.opcode;
					answer->token = apr_answer.token;
					answer->length = apr_answer.length;
					memcpy(answer->words, apr_answer.words, sizeof(answer->words));
				}
				break;
			}
			sleep_ms(1);
		}
	}
	__atomic_store_n(&apr_waited_for, 0, __ATOMIC_RELEASE);
	lck_mtx_unlock(&apr_lock);
	return answered;
}

void
hakios_adsp_apr_events(hakios_apr_events_t handler)
{
	apr_events = handler;
}

void
hakios_adsp_apr_events_second(hakios_apr_events_t handler)
{
	apr_events_second = handler;
}

/* A command to one of the DSP's services, and its answer waited for: true, and the answer in apr_answer, if it came. */
static bool
apr_ask(uint8_t service, uint32_t opcode, const void *payload, uint32_t length, uint32_t ms)
{
	return hakios_adsp_apr(service, 0, 0, opcode, payload, length, ms, NULL);
}

/* ---- GPR: AudioReach's packets, on the channel adsp_apps (adsp { } services = "gpr") --------------------- */

/*
 * From the SM8450 on, the audio services are AudioReach's (the "Signal Processing Framework", SPF), and what
 * the operating system says to them goes in GPR packets (Linux: drivers/soc/qcom/apr.c, the gpr half;
 * include/linux/soc/qcom/apr.h; sound/soc/qcom/qdsp6/audioreach.h): a header of six words -- version 0, the
 * header's length in words (6) and the packet's in bytes in the first; the domains (the DSP 2, we 3) in the
 * second; the source and destination ports (a module's instance ID on the DSP's side: APM 1, PRM 2; one of ours
 * on our side, which the answer is sent back to); a token the answer carries back; the opcode -- and what the
 * opcode takes. Only step 11's question is asked here so far: whether SPF is ready (APM_CMD_GET_SPF_STATE, the
 * first thing Linux's q6apm asks). The sound's path over GPR is the audio port's (COMMON-PORT.md).
 */
#define GPR_DOMAIN_ADSP                 2
#define GPR_DOMAIN_APPS                 3
#define GPR_HEADER_WORDS                6
#define GPR_PORT_APM                    1
#define GPR_PORT_OURS                   3       /* (Android's spf_core node: reg 3) */
#define APM_CMD_GET_SPF_STATE           0x01001021u
#define APM_CMD_RSP_GET_SPF_STATE       0x02001007u
#define GPR_MAX_PAYLOAD                 2048

struct gpr_header {
	uint32_t sizes;                 /* [3:0] version, [7:4] header words, [31:8] packet bytes */
	uint32_t domains;               /* [7:0] destination, [15:8] source */
	uint32_t from_port, to_port;
	uint32_t token, opcode;
};

static bool gpr;                        /* the board's adsp { } services = "gpr" */
static uint32_t gpr_in, gpr_out;

/* A packet from the DSP's audio services, over GPR. From the link's thread. */
static void
gpr_input(const uint8_t *data, uint32_t length)
{
	struct gpr_header header;
	uint32_t header_length, size, payload;

	if (length < sizeof(header)) {
		printf("adsp: gpr: %u bytes, no GPR packet\n", length);
		return;
	}
	memcpy(&header, data, sizeof(header));
	header_length = (header.sizes >> 4 & 0xf) * 4;
	size = header.sizes >> 8;
	/* (both lengths are the DSP's words: a header shorter than ours, or longer than the packet, and it is dropped) */
	if (header_length < sizeof(header) || header_length > length || size < header_length) {
		printf("adsp: gpr: a header of %u bytes in a packet of %u (%u by its own word): dropped\n", header_length, length, size);
		return;
	}
	payload = (size < length ? size : length) - header_length;
	gpr_in++;
	if (gpr_in <= 40) {
		uint32_t w[4] = { 0, 0, 0, 0 };

		memcpy(w, data + header_length, payload < sizeof(w) ? payload : sizeof(w));
		printf("adsp: gpr: < from port %#x of domain %u to port %#x: opcode %#x, token %#x, %u bytes: %#x %#x %#x %#x\n",
		    header.from_port, header.domains >> 8 & 0xff, header.to_port, header.opcode, header.token, payload, w[0], w[1], w[2],
		    w[3]);
	}
	/* unsolicited or mismatched packets go to the audio/mic event handlers */
	if (header.token == 0 || header.token != __atomic_load_n(&apr_waited_for, __ATOMIC_ACQUIRE)) {
		uint32_t words[64];
		uint32_t words_len = payload < sizeof(words) ? payload : sizeof(words);
		hakios_apr_events_t events = apr_events;

		bzero(words, sizeof(words));
		if (words_len != 0) {
			memcpy(words, data + header_length, words_len);
		}
		if (events != NULL && events(HAKIOS_GPR_SERVICE, (uint16_t)header.from_port, header.opcode, header.token,
		    words, words_len)) {
			return;
		}
		events = apr_events_second;
		if (events != NULL) {
			events(HAKIOS_GPR_SERVICE, (uint16_t)header.from_port, header.opcode, header.token, words, words_len);
		}
		return;
	}
	/* (kept only as the answer to the question waited for, the first one standing: as apr_input()) */
	if (__atomic_load_n(&apr_answer.there, __ATOMIC_ACQUIRE)) {
		return;
	}
	bzero(apr_answer.words, sizeof(apr_answer.words));
	memcpy(apr_answer.words, data + header_length, payload < sizeof(apr_answer.words) ? payload : sizeof(apr_answer.words));
	apr_answer.length = payload;
	apr_answer.opcode = header.opcode;
	apr_answer.token = header.token;
	__atomic_store_n(&apr_answer.there, true, __ATOMIC_RELEASE);
}

int hakios_adsp_gpr_error;

bool
hakios_adsp_is_gpr(void)
{
	return gpr;
}

uint32_t
hakios_adsp_gpr_room(void)
{
	return glink.up ? glink_room() : 0;
}

/* A GPR command to a module of the DSP (to_port: its instance ID), its answer waited for ms (0: fire-and-forget): true when sent/answered. */
bool
hakios_adsp_gpr(uint32_t to_port, uint32_t from_port, uint32_t token, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t ms, struct hakios_apr_answer *answer)
{
	uint8_t *packet;
	struct gpr_header *header;
	uint32_t size = (uint32_t)sizeof(*header) + length;
	bool answered = false;
	int error;

	if (!gpr || length > GPR_MAX_PAYLOAD || !glink.channel[CHANNEL_APR].open) {
		hakios_adsp_gpr_error = !glink.channel[CHANNEL_APR].open ? ENOTCONN : EINVAL;
		return false;
	}
	packet = kalloc_data(size, Z_WAITOK | Z_ZERO);
	if (packet == NULL) {
		hakios_adsp_gpr_error = ENOMEM;
		return false;
	}
	header = (struct gpr_header *)packet;
	header->sizes = (uint32_t)GPR_HEADER_WORDS << 4 | size << 8;
	header->domains = GPR_DOMAIN_ADSP | GPR_DOMAIN_APPS << 8;
	header->from_port = from_port != 0 ? from_port : GPR_PORT_OURS;
	header->to_port = to_port;
	header->opcode = opcode;
	if (length != 0) {
		memcpy(packet + sizeof(*header), payload, length);
	}
	if (ms == 0) {
		/* sent and not waited for: lockless on apr_lock, caller provides token if events() cares */
		header->token = token;
		error = glink_send(&glink.channel[CHANNEL_APR], packet, size);
		hakios_adsp_gpr_error = error;
		if (error != 0) {
			printf("adsp: gpr: > opcode %#x to port %#x: NOT SENT (%d)\n", opcode, to_port, error);
		} else {
			gpr_out++;
		}
		kfree_data(packet, size);
		return error == 0;
	}
	lck_mtx_lock(&apr_lock);
	if (token == 0) {
		token = apr_next_token++;
		if (apr_next_token >= 0x01000000u) {
			apr_next_token = 1;
		}
	}
	header->token = token;
	apr_answer.there = false;
	__atomic_store_n(&apr_waited_for, token, __ATOMIC_RELEASE);
	error = glink_send(&glink.channel[CHANNEL_APR], packet, size);
	hakios_adsp_gpr_error = error;
	if (error != 0) {
		printf("adsp: gpr: > opcode %#x to port %#x: NOT SENT (%d)\n", opcode, to_port, error);
	} else {
		gpr_out++;
		for (uint32_t waited = 0; waited < ms; waited++) {
			if (__atomic_load_n(&apr_answer.there, __ATOMIC_ACQUIRE) && apr_answer.token == token) {
				answered = true;
				if (answer != NULL) {
					answer->opcode = apr_answer.opcode;
					answer->token = apr_answer.token;
					answer->length = apr_answer.length;
					memcpy(answer->words, apr_answer.words, sizeof(answer->words));
				}
				break;
			}
			sleep_ms(1);
		}
	}
	__atomic_store_n(&apr_waited_for, 0, __ATOMIC_RELEASE);
	lck_mtx_unlock(&apr_lock);
	kfree_data(packet, size);
	return answered;
}

static bool
gpr_ask(uint32_t to_port, uint32_t opcode, const void *payload, uint32_t length, uint32_t ms, struct hakios_apr_answer *answer)
{
	return hakios_adsp_gpr(to_port, GPR_PORT_OURS, 0, opcode, payload, length, ms, answer);
}

/* ---- the battery manager, on the channel PMIC_RTR_ADSP_APPS ------------------------------------------ */

/*
 * On this SoC the audio DSP also runs the battery's and the charger's management -- the fuel gauge,
 * the charging -- and the operating system only asks it how things are: Android's
 * qti_battery_charger.c, Linux's qcom_battmgr.c over pmic_glink.c, on the channel PMIC_RTR_ADSP_APPS
 * that the DSP opens. A message is a header (owner 32778, the battery manager; type 1, request and
 * answer, or 2, a notice; an opcode) and its words; a property is asked for with opcode 0x30 (the
 * battery's) or 0x32 (the USB port's), the battery's number (0), the property's number and a word
 * that a get does not use, and is answered with the property's number, its value and a result (0:
 * good). Only gets are sent from here, but with adsp { } oplus-charger (below); no notice is asked for.
 * With adsp=1 (battmgr=0: not) it is asked every BATTMGR_SECONDS while the DSP runs, and what it says
 * goes to bsd/dev/board/battery.c (hakios_battery_report()), and from there to the power source
 * that Darwin reads (iokit/Kernel/BoardBattery.cpp). battmgr=2: every property once, for the log.
 * Between two rounds the USB port alone is asked about every half second, and a charger plugged in or
 * pulled out has a round made at once and two more after it (board/plug_watch_core.h): Darwin hears of it
 * within a second, not up to a round later (after the idea of the OnePlus Nord 2 port's piece 0703).
 * battmgr_plug=MS: the port looked at every MS milliseconds instead (100 to 5000); battmgr_plug=0: the rounds alone, as before.
 * Units: capacity in hundredths of a percent, voltage in uV, current in uA (more than 0 while the
 * battery takes charge), the temperature in hundredths of a degree, charges in uAh.
 * The properties' numbers are this phone's firmware's, read with battmgr=2 and checked against what
 * Android shows at the same moment (dumpsys battery, /sys/class/power_supply/battery): up to 9 they
 * are those of Linux's qcom_battmgr.c (sm8350), from there on one more property comes before the
 * temperature, so the temperature is 13, not 12, and the charge counter, the cycles, the designed and
 * the learnt full charge are 15 to 18. A board whose firmware has Linux's own numbers (the 10 Pro's: 12 TEMP,
 * 13 TECHNOLOGY, 14 CHG_COUNTER .. 17 CHG_FULL, read with battmgr=2) says so in adsp { } (battery-linux-numbers).
 *
 * adsp { } oplus-charger: OPLUS's charger firmware (the OnePlus 10 Pro's), which waits for the operating system:
 *   - its charger_pd starts the Type-C port as dual-role and, with no Android to say otherwise, makes the phone the
 *     source a few seconds after the DSP is up (the computer then sees no device): the port is set to sink only and
 *     OTG off, as Android's oplus charger code does (battmgr_sink=0: not), and set again if it reads a source
 *   - it keeps the input limit at about 1 A until the operating system raises it, and a phone running iOS takes about
 *     that much itself: the battery stays where it is. Android's oplus_battery_sm8450.c raises USB_INPUT_CURR_LIMIT
 *     step by step to 2000 mA and steps back when VBUS falls under 4.5 V (4.55 V above 4.1 V a cell), sets
 *     BATT_CHG_EN and the charge current (1100 mA). So is it here, once per plug and type, with at most 5 tries
 *     (battmgr_charge=0: not); nothing above 2000 mA is written.
 *   - it charges a hot battery as it does a cool one. Android's charger code lowers the voltage from 4.435 to 4.13 V a
 *     cell from 45 C (dt warm_bat_decidegc, temp_warm_vfloat_mv) and stops at 53 C (hot_bat_decidegc). Here charging is
 *     turned off above those, and on again when it is cooler or the cell lower; the phone runs from the port meanwhile
 *   - it can take nothing from the port while a cable is in (USB_SUSPEND_PMIC): with that a battery test needs nobody to
 *     pull the cable (kern.hakios.battery_unplug_test, battmgr_unplug_round())
 */
#define BATTMGR_OWNER           32778
#define BATTMGR_REQUEST         1
#define BATTMGR_NOTICE          2
#define BATTMGR_BATTERY_GET     0x30
#define BATTMGR_BATTERY_SET     0x31
#define BATTMGR_USB_GET         0x32
#define BATTMGR_USB_SET         0x33
#define BATT_STATUS             0               /* Linux's POWER_SUPPLY_STATUS_*: 1 charging, 2 discharging, 3 not charging, 4 full */
#define BATT_HEALTH             1
#define BATT_PRESENT            2
#define BATT_CAPACITY           4
#define BATT_VOLT_NOW           7
#define BATT_CURR_NOW           9
static uint32_t batt_shift = 1;         /* 0 with adsp { } battery-linux-numbers */
#define BATT_TEMP               (12 + batt_shift)       /* hundredths of a degree: 3900 when Android says 39.0 */
#define BATT_CHG_COUNTER        (14 + batt_shift)       /* the charge in the battery now, uAh */
#define BATT_CYCLE_COUNT        (15 + batt_shift)
#define BATT_CHG_FULL_DESIGN    (16 + batt_shift)       /* 5000000 uAh */
#define BATT_CHG_FULL           (17 + batt_shift)       /* the full charge as the fuel gauge has learnt it, uAh */
#define BATT_CHG_CTRL_LIM       10              /* uA: the battery's charge current limit (FCC) */
#define BATT_CHG_EN             24              /* OPLUS: 1 charging allowed */
#define USB_VOLT_NOW            1               /* uV */
#define USB_CURR_NOW            3               /* uA, what the port gives */
#define USB_TYPE                6               /* Linux's POWER_SUPPLY_USB_TYPE_*: 1 here, a computer's port */
#define USB_ONLINE              0
#define USB_INPUT_CURR_LIMIT    5               /* uA: the charger's input limit */
#define USB_ADAP_TYPE           7
#define USB_OTG_SWITCH          15              /* OPLUS: 0 OTG off */
#define USB_TYPEC_MODE          19              /* OPLUS: set 0 dual-role, 1 sink only; read 0 sink */
#define USB_SUSPEND_PMIC        26              /* OPLUS: 1 input suspended */
#define BATTMGR_SECONDS         10
static uint32_t battmgr_off_seconds = BATTMGR_SECONDS;
static uint32_t battmgr_notice_count, battmgr_kick_count;
extern bool hakios_screen_off(void) __attribute__((weak));
extern wait_result_t hakios_assert_wait_net(event_t event, uint32_t ms) __attribute__((weak));

SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, battmgr_notices, CTLFLAG_RD | CTLFLAG_LOCKED, &battmgr_notice_count, 0,
    "the DSP battery manager's notices (opcode 7: a property changed)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, battmgr_off_seconds, CTLFLAG_RW | CTLFLAG_LOCKED, &battmgr_off_seconds, 0,
    "seconds between the battery manager's rounds while the screen is off (2-600; the default 10)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, battmgr_kicks, CTLFLAG_RD | CTLFLAG_LOCKED, &battmgr_kick_count, 0,
    "rounds asked for at once by a notice, not after the wait");

static bool oplus_charger;              /* adsp { } oplus-charger */
static bool current_positive_discharging;       /* adsp { } current-positive-discharging */
static uint32_t pack_uah;               /* adsp { } pack-uah */
/* the gauge's own charge counter and learnt full charge, as the last round read them (before pack-uah) */
static uint32_t battmgr_gauge_uah, battmgr_gauge_full_uah;
SYSCTL_UINT(_kern_hakios, OID_AUTO, battery_gauge_uah, CTLFLAG_RD | CTLFLAG_LOCKED, &battmgr_gauge_uah, 0,
    "the fuel gauge's charge counter in its own units, uAh, as the last round read it (rounds every 10 s while awake): "
    "two readings apart, against battery_gauge_full_uah, give the drain in between");
SYSCTL_UINT(_kern_hakios, OID_AUTO, battery_gauge_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED, &battmgr_gauge_full_uah, 0,
    "the fuel gauge's learnt full charge in the counter's units, uAh");
static const uint32_t battmgr_icl_steps[] = { 500, 900, 1200, 1350, 1500, 1750, 2000 };
#define BATTMGR_ICL_MAX_MA      2000
#define BATTMGR_FCC_MA          1100
#define BATTMGR_VBUS_GONE_UV    2000000         /* VBUS under it: no input (detection), not a weak adapter */
#include "plug_watch_core.h"         /* when a plug between two rounds calls for one at once */

/*
 * The state (POWER_SUPPLY_STATUS_*) with adsp { } oplus-charger, whose firmware's BATT_STATUS is 1 whatever happens (on
 * the 10 Pro: 1 unplugged, 1 at 100 %; Android's oplus_chg works it out itself): from the port, the current (Darwin's way
 * round, more than 0 into the cell) and the charge in hundredths of a percent. 2 with no charger, 1 while the cell takes
 * more than 20 mA (battery_core.h's BAT_TIME_LEAST_UA), 4 full on a charger, 3 on a charger and not charging.
 */
#define BATTMGR_TAKING_UA       20000
static inline int
battmgr_status_of(int external, int current_ua, int percent_hundredths)
{
	return !external ? 2 : current_ua > BATTMGR_TAKING_UA ? 1 : percent_hundredths >= 10000 ? 4 : 3;
}

/*
 * Whether a battery this warm (hundredths of a degree) with its cell at this voltage may take charge, `now`: whether it
 * may at present, for the 2 degrees and the 50 mV there are between stopping and starting again.
 */
#define BATTMGR_WARM            4500
#define BATTMGR_HOT             5300
#define BATTMGR_COOLER          200
#define BATTMGR_WARM_UV         4130000
#define BATTMGR_WARM_AGAIN_UV   4080000
static inline bool
battmgr_may_charge(bool now, int temperature, int cell_uv)
{
	int back = now ? 0 : BATTMGR_COOLER;

	if (temperature >= BATTMGR_HOT - back) {
		return false;
	}
	return temperature < BATTMGR_WARM - back || cell_uv < (now ? BATTMGR_WARM_UV : BATTMGR_WARM_AGAIN_UV);
}

struct battmgr_message {
	uint32_t owner, type, opcode;
	uint32_t words[3];                      /* asked: battery, property, value; answered: property, value, result */
};

static struct {
	volatile uint32_t answers, notices;
	uint32_t opcode, property, value, result, length;
	bool wanted;
	volatile bool runs, kick;
} battmgr;

/*
 * The cable taken for out while it is in, for battery tests with nobody at the phone:
 * kern.hakios.battery_unplug_test=SECONDS suspends the charger's input, so that the phone runs from its battery, and has
 * the rounds report no charger: iOS shows none, the USB controller parks and the computer sees the phone go, and the
 * phone sleeps as with the cable out. When the seconds are over, or 0 is written (over Wi-Fi), the input is back and the
 * charger comes as if plugged in. The seconds go on while the system sleeps, but no wake is made for their end, which
 * would be in the measurement: the first round after it ends the test. It ends early with the battery nearly empty.
 */
#define BATTMGR_UNPLUG_MOST     7200            /* seconds */
#define BATTMGR_UNPLUG_LEAST    500             /* hundredths of a percent: not begun, and ended, under it */
static struct {
	uint64_t until_ns;                      /* in continuous time; past, or 0: no test asked for */
	volatile bool held;                     /* the input is suspended, by us */
	char port[96];
} battmgr_unplug;

SYSCTL_STRING(_kern_hakios, OID_AUTO, battery_port, CTLFLAG_RD | CTLFLAG_LOCKED, battmgr_unplug.port, 0,
    "the USB port as the last round read it, whatever battery_unplug_test has reported");

static bool
battmgr_unplug_wanted(uint64_t until_ns, uint64_t now_ns, uint64_t over_ns, uint32_t percent_hundredths)
{
	return until_ns > now_ns && until_ns != over_ns && percent_hundredths >= BATTMGR_UNPLUG_LEAST;
}

static int
sysctl_battery_unplug_test(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	uint64_t until = os_atomic_load(&battmgr_unplug.until_ns, relaxed), now;
	int seconds, error;

	absolutetime_to_nanoseconds(mach_continuous_time(), &now);
	seconds = battmgr_unplug.held && until > now ? (int)((until - now + NSEC_PER_SEC - 1) / NSEC_PER_SEC) : 0;
	error = sysctl_handle_int(oidp, &seconds, 0, req);
	if (error != 0 || !req->newptr) {
		return error;
	}
	if (seconds < 0 || seconds > BATTMGR_UNPLUG_MOST) {
		return EINVAL;
	}
	if (!oplus_charger || !battmgr.runs) {
		return ENXIO;
	}
	os_atomic_store(&battmgr_unplug.until_ns, seconds != 0 ? now + (uint64_t)seconds * NSEC_PER_SEC : 0, relaxed);
	battmgr.kick = true;
	thread_wakeup((event_t)&battmgr.wanted);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, battery_unplug_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_battery_unplug_test, "I", "SECONDS (at most 7200): run from the battery and report no charger that long with the "
    "cable in; 0: end it. Reads the seconds left, 0 when the cable counts");

static void
battmgr_input(const uint8_t *data, uint32_t length)
{
	struct battmgr_message m;

	bzero(&m, sizeof(m));
	memcpy(&m, data, length < sizeof(m) ? length : sizeof(m));
	if (m.owner != BATTMGR_OWNER || length < 12) {
		printf("adsp: battmgr: < %u bytes of owner %u, type %u, opcode %#x: not the battery manager's\n", length, m.owner,
		    m.type, m.opcode);
		return;
	}
	if (m.type == BATTMGR_NOTICE) {
		if (battmgr.notices++ < 8) {
			tell("adsp: battmgr: < a notice, opcode %#x, %u bytes (%#x %#x %#x)\n", m.opcode, length, m.words[0], m.words[1],
			    m.words[2]);
		}
		battmgr_notice_count++;
		battmgr.kick = true;
		thread_wakeup((event_t)&battmgr.wanted);
		return;
	}
	battmgr.opcode = m.opcode;
	battmgr.property = m.words[0];
	battmgr.value = m.words[1];
	battmgr.result = m.words[2];
	battmgr.length = length;
	os_atomic_inc(&battmgr.answers, release);
	thread_wakeup((event_t)&battmgr.answers);
}

/*
 * One property asked for (or set, with a _SET opcode and *value the value) and its answer waited for (a second at
 * most); one thread asks at a time (battmgr_thread).
 */
static bool
battmgr_get(uint32_t opcode, uint32_t property, uint32_t *value)
{
	bool set = opcode == BATTMGR_USB_SET || opcode == BATTMGR_BATTERY_SET;
	struct battmgr_message q = { BATTMGR_OWNER, BATTMGR_REQUEST, opcode, { 0, property, set ? *value : 0 } };
	uint32_t before = os_atomic_load(&battmgr.answers, acquire);
	uint64_t start_ms = now_us() / 1000;

	if (glink_send(&glink.channel[CHANNEL_PMIC], &q, sizeof(q)) != 0) {
		return false;
	}
	for (;;) {
		uint32_t answers = os_atomic_load(&battmgr.answers, acquire);
		uint64_t elapsed;

		if (answers != before) {
			if (battmgr.opcode != opcode || battmgr.property != property || battmgr.length < sizeof(struct battmgr_message)) {
				before = answers;       /* (somebody else's answer: wait on) */
				continue;
			}
			if (battmgr.result != 0) {
				return false;
			}
			*value = battmgr.value;
			return true;
		}
		elapsed = now_us() / 1000 - start_ms;
		if (elapsed >= 1000) {
			return false;
		}
		assert_wait_timeout((event_t)&battmgr.answers, THREAD_UNINT, (uint32_t)(1000 - elapsed), NSEC_PER_MSEC);
		if (os_atomic_load(&battmgr.answers, acquire) != before) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
}

/*
 * One round's look at battery_unplug_test: the input suspended or given back when that is due. True while it is
 * suspended, and the round is to report no charger. An input that does not say it is suspended after it was asked to be
 * ends the test there: a phone that charges is not to be reported as unplugged.
 */
static bool
battmgr_unplug_round(uint32_t percent_hundredths)
{
	static uint64_t over;                   /* the test that has ended, by its end */
	uint64_t until = os_atomic_load(&battmgr_unplug.until_ns, relaxed), now;
	uint32_t v, reads = 0;
	bool want;

	absolutetime_to_nanoseconds(mach_continuous_time(), &now);
	want = oplus_charger && battmgr_unplug_wanted(until, now, over, percent_hundredths);
	if (want == battmgr_unplug.held) {
		return want;
	}
	if (!want) {
		v = 0;
		if (!battmgr_get(BATTMGR_USB_SET, USB_SUSPEND_PMIC, &v)) {
			tell("adsp: battmgr: unplug test: the input given back: NO ANSWER, tried again\n");
			return true;
		}
		tell("adsp: battmgr: unplug test: over, the input given back\n");
		over = until;
		battmgr_unplug.held = false;
		battmgr.kick = true;            /* (the port read again in a second: this round read it suspended) */
		return false;
	}
	v = 1;
	if (battmgr_get(BATTMGR_USB_SET, USB_SUSPEND_PMIC, &v)) {
		for (unsigned i = 0; i < 5 && reads != 1; i++) {
			sleep_ms(50);
			(void)battmgr_get(BATTMGR_USB_GET, USB_SUSPEND_PMIC, &reads);
		}
	}
	if (reads != 1) {
		tell("adsp: battmgr: unplug test: the input is NOT suspended (it reads %u): no test\n", reads);
		v = 0;
		(void)battmgr_get(BATTMGR_USB_SET, USB_SUSPEND_PMIC, &v);
		over = until;
		return false;
	}
	tell("adsp: battmgr: unplug test: the input suspended, no charger reported for %llu s\n", (until - now) / NSEC_PER_SEC);
	battmgr_unplug.held = true;
	return true;
}

/*
 * What the battery gives while the system sleeps, in seconds instead of an hour of standby: the gauge's current is a
 * reading of its last second or so, and the one asked for right after a wake is still the sleep's.
 * kern.hakios.sleep_draw_looks=N (1; at most 8) looks N times, 250 ms apart, to see how long that holds.
 */
#define SLEEP_DRAW_LEAST_MS     5000            /* a shorter sleep's reading has the time awake before it in it */
#define SLEEP_DRAW_LOOKS_MOST   8
static struct {
	volatile uint32_t slept_ms;             /* a sleep just over, not looked at yet; 0: none */
	uint64_t woke_us;
	uint32_t sleeps;                        /* looked at so far, and their first readings, in the gauge's mA */
	int64_t sum_ma;
	int least_ma, most_ma;
	char line[160];
} sleep_draw;
static uint32_t sleep_draw_looks = 1;

SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_draw_looks, CTLFLAG_RW | CTLFLAG_LOCKED, &sleep_draw_looks, 0,
    "how many times the battery's current is read after a sleep, 250 ms apart (1-8)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, sleep_draw, CTLFLAG_RD | CTLFLAG_LOCKED, sleep_draw.line, 0,
    "what the battery gave in the system's sleeps of 5 s and more, by the gauge's current right after each");

/* woke_at: mach_absolute_time() at the sleep's end, which the readings' times are told from */
void hakios_battmgr_woke(uint64_t slept_ms, uint64_t woke_at);
void
hakios_battmgr_woke(uint64_t slept_ms, uint64_t woke_at)
{
	uint64_t ns = 0;

	if (!battmgr.runs || slept_ms < SLEEP_DRAW_LEAST_MS) {
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - woke_at, &ns);
	sleep_draw.woke_us = now_us() - ns / 1000;
	os_atomic_store(&sleep_draw.slept_ms, slept_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)slept_ms, release);
	battmgr.kick = true;
	thread_wakeup((event_t)&battmgr.wanted);
}

/* On battmgr_thread, before the round a wake asks for. */
static void
sleep_draw_look(void)
{
	uint32_t slept = os_atomic_load(&sleep_draw.slept_ms, acquire), looks = sleep_draw_looks, volt = 0;
	char line[240];
	int n = 0;

	if (slept == 0) {
		return;
	}
	os_atomic_store(&sleep_draw.slept_ms, 0, relaxed);
	looks = looks < 1 ? 1 : looks > SLEEP_DRAW_LOOKS_MOST ? SLEEP_DRAW_LOOKS_MOST : looks;
	for (uint32_t i = 0; i < looks && n >= 0 && (size_t)n < sizeof(line); i++) {
		uint32_t curr = 0;
		int ma;

		if (i > 0) {
			sleep_ms(250);
		}
		if (!battmgr_get(BATTMGR_BATTERY_GET, BATT_CURR_NOW, &curr)) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, "%sNO ANSWER", i ? ", " : "");
			break;
		}
		ma = (current_positive_discharging ? (int)curr : -(int)curr) / 1000;
		n += snprintf(line + n, sizeof(line) - (size_t)n, "%s%d mA at %llu ms", i ? ", " : "", ma,
		    (now_us() - sleep_draw.woke_us) / 1000);
		if (i == 0) {
			(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_VOLT_NOW, &volt);
			sleep_draw.least_ma = sleep_draw.sleeps == 0 || ma < sleep_draw.least_ma ? ma : sleep_draw.least_ma;
			sleep_draw.most_ma = sleep_draw.sleeps == 0 || ma > sleep_draw.most_ma ? ma : sleep_draw.most_ma;
			sleep_draw.sum_ma += ma;
			sleep_draw.sleeps++;
			snprintf(sleep_draw.line, sizeof(sleep_draw.line), "%d mA in the last sleep (%u ms); %u sleeps: %d on average, "
			    "%d to %d", ma, slept, sleep_draw.sleeps, (int)(sleep_draw.sum_ma / sleep_draw.sleeps),
			    sleep_draw.least_ma, sleep_draw.most_ma);
		}
	}
	tell("sleep: the battery gave, after a sleep of %u ms (the gauge's current, from the wake): %s; %u mV\n", slept, line,
	    volt / 1000);
}

/* An input left suspended (a kernel that ended within a test) is given back before the first round. */
static void
battmgr_unplug_leftover(void)
{
	uint32_t v = 0;

	if (oplus_charger && battmgr_get(BATTMGR_USB_GET, USB_SUSPEND_PMIC, &v) && v != 0) {
		v = 0;
		tell("adsp: battmgr: the input was left suspended: given back: %s\n",
		    battmgr_get(BATTMGR_USB_SET, USB_SUSPEND_PMIC, &v) ? "done" : "NO ANSWER");
	}
}

/* Some gauges report the charge counter in 1/100 uAh, unlike their full and design capacity fields
 * (Linux's qti_battery_charger.c divides the property by 100 for POWER_SUPPLY_PROP_CHARGE_COUNTER):
 * the board's adsp { } charge_counter_divisor says which. */
static uint32_t
battmgr_charge_uah(uint32_t raw)
{
	return (uint32_t)((raw + charge_counter_divisor / 2ull) / charge_counter_divisor);
}

/*
 * One round's look at the charging, with adsp { } oplus-charger (the block comment above): usb the USB_ONLINE value,
 * usb_type Linux's POWER_SUPPLY_USB_TYPE_* (0 unknown, 1 SDP, 2 DCP, 3 CDP; the rest counts as a charger, as Android has
 * it), pack_uv the battery's voltage (both cells).
 */
static void
battmgr_charge(uint32_t usb, uint32_t usb_type, uint32_t pack_uv)
{
	static uint32_t wanted = ~0u, last_type = ~0u, done_ma, tries;
	uint32_t icl = 0, vbus = 0, ibus = 0, en = ~0u, susp = ~0u, fcc = 0, adap = 0, v;
	uint32_t aicl_uv = pack_uv / 2 > 4100000 ? 4550000 : 4500000;
	unsigned i, step = 0;

	if (wanted == ~0u) {
		wanted = 1;
		PE_parse_boot_argn("battmgr_charge", &wanted, sizeof(wanted));
	}
	if (wanted == 0 || !oplus_charger) {
		return;
	}
	if (!usb) {
		if (last_type != ~0u) {
			tell("adsp: battmgr: charge: unplugged\n");
		}
		last_type = ~0u;
		done_ma = tries = 0;
		return;
	}
	if (usb_type != last_type) {
		last_type = usb_type;
		done_ma = tries = 0;
		(void)battmgr_get(BATTMGR_USB_GET, USB_INPUT_CURR_LIMIT, &icl);
		(void)battmgr_get(BATTMGR_USB_GET, USB_ADAP_TYPE, &adap);
		(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_CTRL_LIM, &fcc);
		(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_EN, &en);
		(void)battmgr_get(BATTMGR_USB_GET, USB_SUSPEND_PMIC, &susp);
		tell("adsp: battmgr: charge: plugged, type %u (adapter %u): input limit %u uA, charge limit %u uA, charging "
		    "enabled %d, input suspended %d\n", usb_type, adap, icl, fcc, (int)en, (int)susp);
		if (susp != 0 && susp != ~0u) {
			v = 0;
			tell("adsp: battmgr: charge: input un-suspended: %s\n",
			    battmgr_get(BATTMGR_USB_SET, USB_SUSPEND_PMIC, &v) ? "done" : "NO ANSWER");
		}
		if (en != 1) {
			v = 1;
			tell("adsp: battmgr: charge: charging enabled: %s\n",
			    battmgr_get(BATTMGR_BATTERY_SET, BATT_CHG_EN, &v) ? "done" : "NO ANSWER");
		}
	}
	if (usb_type == 0) {
		return;         /* unknown (the PD may still be finding out) */
	}
	/*
	 * Every known type, a computer's port too: Android does the same on this phone (2026-11-11, a PC's USB 3 port:
	 * 100 mA, then 500 .. 2000, AICL at 4.5 V, 1.85 A in). Until it is written the hardware stays at the port's
	 * default (900 mA): ~4.4 W in.
	 */
	if (done_ma != 0) {
		/* (set before: put back only if the PD has lowered it since) */
		if (!battmgr_get(BATTMGR_USB_GET, USB_INPUT_CURR_LIMIT, &icl) || icl + 50000 >= done_ma * 1000) {
			return;
		}
		tell("adsp: battmgr: charge: the input limit reads %u uA, not %u mA: set again\n", icl, done_ma);
	}
	if (tries >= 5) {
		return;
	}
	tries++;
	/* the battery's charge current as Android sets it in the normal band (dt temp_normal_fastchg_current_ma) */
	if (battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_CTRL_LIM, &fcc) && fcc > BATTMGR_FCC_MA * 1000) {
		v = BATTMGR_FCC_MA * 1000;
		tell("adsp: battmgr: charge: charge limit %u uA to %u mA: %s\n", fcc, BATTMGR_FCC_MA,
		    battmgr_get(BATTMGR_BATTERY_SET, BATT_CHG_CTRL_LIM, &v) ? "done" : "NO ANSWER");
	}
	/* (100 mA first, as Android: the PD then programs the hardware on every step) */
	v = 100000;
	(void)battmgr_get(BATTMGR_USB_SET, USB_INPUT_CURR_LIMIT, &v);
	sleep_ms(25);
	for (i = 0; i < sizeof(battmgr_icl_steps) / sizeof(battmgr_icl_steps[0]) && battmgr_icl_steps[i] <= BATTMGR_ICL_MAX_MA; i++) {
		v = battmgr_icl_steps[i] * 1000;
		if (!battmgr_get(BATTMGR_USB_SET, USB_INPUT_CURR_LIMIT, &v)) {
			tell("adsp: battmgr: charge: input limit %u mA: NO ANSWER\n", battmgr_icl_steps[i]);
			return;         /* (tried again next round) */
		}
		sleep_ms(i < 2 ? 50 : 90);
		if (battmgr_get(BATTMGR_USB_GET, USB_VOLT_NOW, &vbus) && vbus < BATTMGR_VBUS_GONE_UV) {
			/*
			 * No input at all, not an adapter sagging under the load: the charger detects the port again (each boot
			 * while the USB link comes up: VBUS ~25 mV, USB online 0 a moment later). Not a step to keep: the next
			 * round, or the plug that follows, ramps again.
			 */
			tell("adsp: battmgr: charge: VBUS %u uV at %u mA: no input (the port detected again), tried later\n", vbus,
			    battmgr_icl_steps[i]);
			tries--;
			return;
		}
		if (vbus < aicl_uv) {
			/* the adapter gives no more: the step before (the first one if it was the first) */
			tell("adsp: battmgr: charge: VBUS %u uV at %u mA, under %u: back a step\n", vbus, battmgr_icl_steps[i], aicl_uv);
			if (step == 0) {
				step = battmgr_icl_steps[0];
			}
			v = step * 1000;
			(void)battmgr_get(BATTMGR_USB_SET, USB_INPUT_CURR_LIMIT, &v);
			break;
		}
		step = battmgr_icl_steps[i];
	}
	if (step == 0) {
		return;
	}
	done_ma = step;
	sleep_ms(200);
	(void)battmgr_get(BATTMGR_USB_GET, USB_INPUT_CURR_LIMIT, &icl);
	(void)battmgr_get(BATTMGR_USB_GET, USB_VOLT_NOW, &vbus);
	(void)battmgr_get(BATTMGR_USB_GET, USB_CURR_NOW, &ibus);
	tell("adsp: battmgr: charge: input limit set to %u mA (try %u): reads %u uA; VBUS %u uV, %u uA in\n", step, tries, icl,
	    vbus, ibus);
}

/* One round's look at the battery's heat while plugged in, with adsp { } oplus-charger: battmgr_may_charge() carried out. */
static void
battmgr_charge_heat(uint32_t usb, int temperature, int cell_uv)
{
	static bool stopped;
	uint32_t v;
	bool may;

	if (!oplus_charger) {
		return;
	}
	if (!usb) {
		stopped = false;        /* (battmgr_charge() enables it at the next plug, and this looks again then) */
		return;
	}
	may = battmgr_may_charge(!stopped, temperature, cell_uv);
	if (may != stopped) {
		return;
	}
	v = may;
	if (!battmgr_get(BATTMGR_BATTERY_SET, BATT_CHG_EN, &v)) {
		tell("adsp: battmgr: charge: %s for the battery's heat: NO ANSWER\n", may ? "on again" : "off");
		return;                 /* (tried again next round) */
	}
	stopped = !may;
	tell("adsp: battmgr: charge: %s: the battery at %d hundredths of a degree, %d uV\n",
	    may ? "on again" : "off, too warm to charge further", temperature, cell_uv);
}

/* adsp { } oplus-charger: the port as a sink only, and OTG off (battmgr_sink=0: left as the firmware has it). */
static void
battmgr_sink(void)
{
	uint32_t sink = 1, mode = 1, otg = 0, role = ~0u;

	PE_parse_boot_argn("battmgr_sink", &sink, sizeof(sink));
	if (!oplus_charger || sink == 0) {
		return;
	}
	bool set_mode = battmgr_get(BATTMGR_USB_SET, USB_TYPEC_MODE, &mode);
	bool set_otg = battmgr_get(BATTMGR_USB_SET, USB_OTG_SWITCH, &otg);
	bool got = battmgr_get(BATTMGR_USB_GET, USB_TYPEC_MODE, &role);

	tell("adsp: battmgr: the USB port set to sink only: %s, OTG off: %s; it reads %d (0: sink)\n",
	    set_mode ? "done" : "NO ANSWER", set_otg ? "done" : "NO ANSWER", got ? (int)role : -1);
}

static void
battmgr_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct plug_watch watch;
	uint32_t look_ms = PLUG_LOOK_MS_DEFAULT;

	battmgr.runs = true;
	/* boot-arg battmgr_plug=MS: the port looked at that often between rounds; 0: not at all (this part's head) */
	PE_parse_boot_argn("battmgr_plug", &look_ms, sizeof(look_ms));
	look_ms = plug_watch_look_ms(look_ms);
	plug_watch_reset(&watch);
	for (unsigned ms = 0; ms < 15000 && battmgr.wanted && !glink.channel[CHANNEL_PMIC].open; ms += 10) {
		sleep_ms(10);
	}
	if (!glink.channel[CHANNEL_PMIC].open) {
		tell("adsp: battmgr: the DSP has not opened PMIC_RTR_ADSP_APPS: nothing is asked\n");
		battmgr.runs = false;
		thread_terminate(current_thread());
	}
	battmgr_sink();
	battmgr_unplug_leftover();
	{
		/* boot-arg battmgr=2: every property once, for the log (which number is which on this phone's firmware) */
		uint32_t mode = 1;

		PE_parse_boot_argn("battmgr", &mode, sizeof(mode));
		for (uint32_t p = 0; mode == 2 && p < 32; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_BATTERY_GET, p, &v);

			tell("adsp: battmgr: battery property %u: %s %u (%d)\n", p, ok ? "" : "NO ANSWER", v, (int)v);
		}
		for (uint32_t p = 0; mode == 2 && p < 12; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_USB_GET, p, &v);

			tell("adsp: battmgr: USB property %u: %s %u (%d)\n", p, ok ? "" : "NO ANSWER", v, (int)v);
		}
	}
	for (unsigned round = 0; battmgr.wanted && glink.up && glink.channel[CHANNEL_PMIC].open; round++) {
		uint64_t round_at = mach_absolute_time();
		struct hakios_battery_state b = { .size = sizeof(b) };
		uint32_t capacity = 0, status = 0, present = 0, volt = 0, curr = 0, temp = 0, usb = 0;
		uint32_t usb_type = 0, usb_volt = 0, usb_curr = 0, charge = 0;
		static uint32_t full, design, cycles;
		bool good = battmgr_get(BATTMGR_BATTERY_GET, BATT_CAPACITY, &capacity) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_STATUS, &status) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_PRESENT, &present) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_VOLT_NOW, &volt) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_CURR_NOW, &curr) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_TEMP, &temp) &&
		    battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &usb);

		if (good && oplus_charger) {
			static unsigned again;
			uint32_t role = 0, mode = 1;

			if (battmgr_get(BATTMGR_USB_GET, USB_TYPEC_MODE, &role) && role != 0 && again < 6) {
				again++;
				tell("adsp: battmgr: the USB port reads %u (a source): set to sink only again (%u): %s\n", role, again,
				    battmgr_get(BATTMGR_USB_SET, USB_TYPEC_MODE, &mode) ? "done" : "NO ANSWER");
			}
		}
		if (good) {
			uint32_t port = usb;

			if (battmgr_unplug_round(capacity)) {
				usb = 0;
			}
			/* (what may be missing without harm, and the capacities and the cycles only now and then: they hardly change) */
			(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_COUNTER, &charge);
			charge = battmgr_charge_uah(charge);
			if (usb || battmgr_unplug.held) {
				(void)battmgr_get(BATTMGR_USB_GET, USB_TYPE, &usb_type);
				(void)battmgr_get(BATTMGR_USB_GET, USB_VOLT_NOW, &usb_volt);
				(void)battmgr_get(BATTMGR_USB_GET, USB_CURR_NOW, &usb_curr);
			}
			snprintf(battmgr_unplug.port, sizeof(battmgr_unplug.port), "online %u type %u %u uV %d uA input %s", port,
			    usb_type, usb_volt, (int)usb_curr, battmgr_unplug.held ? "suspended" : "in use");
			if (!usb) {
				usb_type = usb_volt = usb_curr = 0;     /* (as the port with nothing on it is reported) */
			}
			battmgr_charge(usb, usb_type, volt);
			battmgr_charge_heat(usb, (int)temp, (int)volt);
			if (round % 30 == 0 || full == 0) {
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL, &full);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL_DESIGN, &design);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CYCLE_COUNT, &cycles);
			}
			if (charge > 0) {
				battmgr_gauge_uah = charge;
			}
			if (full > 0) {
				battmgr_gauge_full_uah = full;
			}
			b.percent_hundredths = (int32_t)capacity;
			b.voltage_uv = (int32_t)volt;
			b.current_ua = (int32_t)curr;
			b.temperature_hundredths = (int32_t)temp;
			b.present = present != 0;
			b.external = usb != 0;
			b.status = (int32_t)status;
			b.charge_uah = (int32_t)charge;
			b.full_uah = (int32_t)full;
			b.design_uah = (int32_t)design;
			if (current_positive_discharging) {
				/* (the 10 Pro's gauge: +110 mA while its charge counter fell 18 mAh in 10 minutes) */
				b.current_ua = -(int32_t)curr;
			}
			if (oplus_charger) {
				b.status = battmgr_status_of(b.external, b.current_ua, b.percent_hundredths);
			}
			if (pack_uah != 0) {
				/*
				 * A gauge whose charges are not in the pack's units (the 10 Pro's learnt 1859000 against a design of
				 * 4000000, for a pack of 5000 mAh): the charge is the percentage of the pack, the full charge not given.
				 */
				b.charge_uah = (int32_t)((int64_t)pack_uah * (int32_t)capacity / 10000);
				b.full_uah = 0;
				b.design_uah = (int32_t)pack_uah;
			}
			b.cycles = (int32_t)cycles;
			b.usb_type = (int32_t)usb_type;
			b.usb_voltage_uv = (int32_t)usb_volt;
			b.usb_current_ua = (int32_t)usb_curr;
			hakios_battery_report(&b);
		}
		if (round < 3 || round % 6 == 0 || !good) {
			tell("adsp: battmgr: %s capacity %u (hundredths of a percent), status %u, present %u, %d uV, %d uA, temperature %d "
			    "(hundredths of a degree), charge %u uAh, USB online %u (type %u, %u uV, %u uA)\n",
			    good ? "the DSP says:" : "NO ANSWER to all of", capacity, status, present, (int)volt, (int)curr, (int)temp,
			    charge, usb, usb_type, usb_volt, usb_curr);
			if (round % 30 == 0 && good) {
				tell("adsp: battmgr: full charge %u uAh, as designed %u uAh, %u cycles\n", full, design, cycles);
			}
		}
		/*
		 * The wait for the next round, cut short when a look at the port finds it is not as this round read it, and
		 * when a round after such a change is due (board/plug_watch_core.h)
		 */
		plug_watch_round(&watch, good ? usb != 0 : -1);
		if (battmgr.wanted && glink.up) {
			bool off = hakios_screen_off != NULL && hakios_screen_off();
			uint32_t wait_s = (off && battmgr_off_seconds >= 2 && battmgr_off_seconds <= 600) ?
			    battmgr_off_seconds : BATTMGR_SECONDS;

			if (!off && look_ms != 0) {
				for (unsigned ms = 0, next_look = look_ms;
				    ms < wait_s * 1000 && battmgr.wanted && glink.up && !battmgr.kick; ms += 50) {
					assert_wait_timeout((event_t)&battmgr.wanted, THREAD_UNINT, 50, NSEC_PER_MSEC);
					if (!battmgr.wanted || battmgr.kick) {
						clear_wait(current_thread(), THREAD_AWAKENED);
						break;
					}
					(void)thread_block(THREAD_CONTINUE_NULL);
					if (!battmgr.wanted || battmgr.kick) {
						break;
					}
					if (ms + 50 >= next_look) {
						uint32_t online = 0;
						bool answered = battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &online);

						next_look += look_ms;
						if (plug_watch_look(&watch, answered ? online != 0 && !battmgr_unplug.held : -1,
						    now_us() / 1000)) {
							if (watch.changes <= 20) {
								tell("adsp: battmgr: %s the USB port between two rounds: asked again at once\n",
								    online ? "something plugged into" : "nothing on");
							}
							break;
						}
					}
					if (plug_watch_due(&watch, now_us() / 1000)) {
						break;
					}
				}
			} else {
				if (off && hakios_assert_wait_net != NULL) {
					(void)hakios_assert_wait_net((event_t)&battmgr.wanted, wait_s * 1000);
				} else {
					assert_wait_timeout((event_t)&battmgr.wanted, THREAD_UNINT, wait_s * 1000, NSEC_PER_MSEC);
				}
				if (!battmgr.wanted || battmgr.kick) {
					clear_wait(current_thread(), THREAD_AWAKENED);
				} else {
					(void)thread_block(THREAD_CONTINUE_NULL);
				}
			}
			if (battmgr.kick) {
				uint64_t ns = 0;

				battmgr.kick = false;
				battmgr_kick_count++;
				sleep_draw_look();
				absolutetime_to_nanoseconds(mach_absolute_time() - round_at, &ns);
				if (ns < NSEC_PER_SEC) {
					delay_for_interval((uint32_t)((NSEC_PER_SEC - ns) / NSEC_PER_MSEC) + 1, NSEC_PER_MSEC);
				}
			}
		}
	}
	if (battmgr_unplug.held && glink.up && glink.channel[CHANNEL_PMIC].open) {
		uint32_t v = 0;                 /* (the DSP and this kernel end: the next one gets a phone that charges) */

		(void)battmgr_get(BATTMGR_USB_SET, USB_SUSPEND_PMIC, &v);
	}
	battmgr_unplug.held = false;
	battmgr.runs = false;
	thread_terminate(current_thread());
}

static void
battmgr_start(void)
{
	thread_t thread;

	uint32_t wanted = 1;            /* (on with adsp=1 unless battmgr=0) */

	PE_parse_boot_argn("battmgr", &wanted, sizeof(wanted));
	if (wanted == 0 || battmgr.runs) {
		return;
	}
	/*
	 * The DSP and resident loader can both report.  battery.c arbitrates them: the DSP wins while
	 * it is speaking, and the loader's cache is the fallback if the DSP goes quiet.  This matters
	 * when a UEFI has no Qualcomm charger protocols: the loader cache stays unknown, but the DSP
	 * can still provide real fuel-gauge readings.
	 */
	battmgr.wanted = true;
	if (kernel_thread_start(battmgr_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
battmgr_stop(void)
{
	battmgr.wanted = false;
	thread_wakeup((event_t)&battmgr.wanted);
	for (unsigned ms = 0; ms < 2000 && battmgr.runs; ms++) {
		sleep_ms(1);
	}
}

/* ---- the doorbells' interrupt (adsp { } interrupt) --------------------------------------------------- */

/*
 * The IPCC block of the DSP's doorbells interrupts the processors (the 10 Pro's qcom,ipcc@ed18000: interrupts <0 0xe5 4>,
 * SPI 229, level) for as long as a signal it listens for (IPCC_ENABLE: the DSP's GLINK and SMP2P) is uncleared. With
 * adsp { } interrupt the handler masks the line and wakes the link's thread; the thread clears what rang (doorbells())
 * and unmasks it. So the thread sleeps until the DSP says something instead of looking every millisecond. A wait also
 * ends by itself after LINK_NET_MS, as a net: work that such a wait finds is counted, a ring the line did not bring. A
 * ring of another processor's that stays uncleared (nobody here clears it, so the line would not go low) keeps the
 * line masked and the thread looking every millisecond while it is there. More than LINK_IRQ_STORM interrupts in a
 * second give the line up for this boot. adsp_irq=0: never taken (the millisecond look).
 */
#define LINK_NET_MS             100
#define LINK_NET_OFF_MS         1000
#define LINK_IRQ_STORM          5000

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern void hakios_sleep_wake_source(uint32_t intid) __attribute__((weak));     /* psci_idle.c */

static volatile bool link_wanted, link_runs;

static struct {
	uint32_t intid;                 /* the board's; 0: none */
	bool attached, given_up, foreign_now;
	volatile uint32_t on, rang;
	uint32_t count, period_count, by_line, by_net, net_found, foreign;
	uint64_t period, second;
} link_irq;

/*
 * What the DSP sends, by channel, and what came first after a doorbell with the screen off: a dark wake by the DSP
 * (kern.hakios.sleeps: "by the DSP") is one of these. For QRTR, the sender and the QMI message of the last few.
 * kern.hakios.adsp_rx.
 */
static uint32_t adsp_rx_n[CHANNELS], adsp_rx_first_off[CHANNELS], adsp_rx_smp2p_off, adsp_rx_empty_off;
static const char * const adsp_channel_name[CHANNELS] = { "QRTR", "APR", "battery manager", "pcie_drv", "FastRPC" };

void hakios_adsp_note_sleep(void);
void
hakios_adsp_note_sleep(void)
{
	uint32_t n = adsp_wake_n++, s = adsp_sent_n;
	struct adsp_wake_note *w = &adsp_wake[n % ADSP_WAKE_RING];
	uint64_t now = mach_absolute_time();

	bzero(w, sizeof(*w));
	w->marked_at = now;
	w->got_channel = CHANNELS;
	for (uint32_t i = 0; i < 2 && i < s; i++) {
		uint32_t k = (s - 1 - i) % ADSP_SENT_RING;

		w->sent_channel[i] = adsp_sent[k].channel;
		memcpy(w->sent_word[i], adsp_sent[k].word, sizeof(w->sent_word[i]));
		w->sent_ms[i] = (uint32_t)adsp_abs_ms(now - adsp_sent[k].at);
	}
	strlcpy(w->aop, adsp_aop_sent, sizeof(w->aop));
	w->aop_ms = adsp_aop_sent_at ? (uint32_t)adsp_abs_ms(now - adsp_aop_sent_at) : 0;
	adsp_ring_log[n % ADSP_RING_LOG][0] = adsp_ring_log[n % ADSP_RING_LOG][1] = 0;
	adsp_ring_marked_at = now;
	os_atomic_store(&adsp_ring_armed, n + 1, release);
	os_atomic_store(&adsp_wake_armed, n + 1, release);
}

void hakios_adsp_note_wake(bool by_dsp);
void
hakios_adsp_note_wake(bool by_dsp)
{
	if (adsp_wake_n != 0) {
		adsp_wake[(adsp_wake_n - 1) % ADSP_WAKE_RING].by_dsp = by_dsp;
	}
}

static int
sysctl_adsp_wakes SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t room = 12288;      /* (24 lines of ~340) */
	char *text = kalloc_data(room, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	int at = 0, error;
	uint32_t n = adsp_wake_n;

	for (uint32_t i = n > ADSP_WAKE_RING ? n - ADSP_WAKE_RING : 0; i < n && (size_t)at < room - 512; i++) {
		struct adsp_wake_note *w = &adsp_wake[i % ADSP_WAKE_RING];
		const char *gc;

		w->ring_who = adsp_ring_log[i % ADSP_RING_LOG][0];
		w->ring_ms = adsp_ring_log[i % ADSP_RING_LOG][1];
		gc = w->got_channel < CHANNELS ? adsp_channel_name[w->got_channel] : "none";

		at += snprintf(text + at, room - (size_t)at, "sleep %u%s: sent %s %08x %08x %08x %u ms before, %s %08x %08x %08x "
		    "%u ms before; first after: %s %08x %08x %08x (%u bytes) %u ms after; glink's own before it %u, the first %s %u %#x "
		    "%u ms after; first ring %#x %u ms after; the AOP told \"%s\" %u ms before\n", i, w->by_dsp ? " WOKEN BY THE DSP" : "",
		    adsp_channel_name[w->sent_channel[0] % CHANNELS], w->sent_word[0][0], w->sent_word[0][1], w->sent_word[0][2],
		    w->sent_ms[0], adsp_channel_name[w->sent_channel[1] % CHANNELS], w->sent_word[1][0], w->sent_word[1][1],
		    w->sent_word[1][2], w->sent_ms[1], gc, w->got_word[0], w->got_word[1], w->got_word[2], w->length, w->got_ms,
		    w->ctl_n, w->ctl_n ? glink_name((uint16_t)w->ctl_cmd) : "-", w->ctl_p1, w->ctl_p2, w->ctl_ms, w->ring_who, w->ring_ms,
		    w->aop, w->aop_ms);
	}
	at = MIN(at, (int)room - 1);    /* (snprintf says what it would have written) */
	error = SYSCTL_OUT(req, text, (size_t)at + 1);
	kfree_data(text, room);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, adsp_wakes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_adsp_wakes, "A",
    "the last sleeps: what the DSP was sent last before each, and what it sent first after");
#define ADSP_QRTR_RING 12
static struct { uint32_t node, port, type, msg; } adsp_qrtr_first[ADSP_QRTR_RING];
static uint32_t adsp_qrtr_first_n;

static int
sysctl_adsp_rx SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[1024];
	int at = 0;

	at += snprintf(text + at, sizeof(text) - (size_t)at, "received:");
	for (unsigned c = 0; c < CHANNELS; c++)
		at += snprintf(text + at, sizeof(text) - (size_t)at, " %s %u", adsp_channel_name[c], adsp_rx_n[c]);
	at += snprintf(text + at, sizeof(text) - (size_t)at, "; first after a doorbell, screen off:");
	for (unsigned c = 0; c < CHANNELS; c++)
		at += snprintf(text + at, sizeof(text) - (size_t)at, " %s %u", adsp_channel_name[c], adsp_rx_first_off[c]);
	at += snprintf(text + at, sizeof(text) - (size_t)at, ", its state words %u, nothing %u; QRTR first (node:port type msg)",
	    adsp_rx_smp2p_off, adsp_rx_empty_off);
	for (uint32_t k = adsp_qrtr_first_n > ADSP_QRTR_RING ? adsp_qrtr_first_n - ADSP_QRTR_RING : 0;
	    k < adsp_qrtr_first_n && at < (int)sizeof(text) - 32; k++) {
		at += snprintf(text + at, sizeof(text) - (size_t)at, " %u:%u %u %#x", adsp_qrtr_first[k % ADSP_QRTR_RING].node,
		    adsp_qrtr_first[k % ADSP_QRTR_RING].port, adsp_qrtr_first[k % ADSP_QRTR_RING].type,
		    adsp_qrtr_first[k % ADSP_QRTR_RING].msg);
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, adsp_rx, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_adsp_rx, "A",
    "what the audio DSP sent, by channel, and what came first after a doorbell with the screen off (a DSP wake)");

/* In interrupt context. */
static void
link_irq_arrived(__unused void *context, uint32_t intid)
{
	uint64_t now = mach_absolute_time();

	gic_v3_spi_mask(intid);
	link_irq.count++;
	if (now - link_irq.period >= link_irq.second) {
		link_irq.period = now;
		link_irq.period_count = 0;
	}
	if (++link_irq.period_count > LINK_IRQ_STORM) {
		__atomic_store_n(&link_irq.on, 0, __ATOMIC_RELEASE);      /* (left masked; the thread says so) */
	}
	__atomic_store_n(&link_irq.rang, 1, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&link_irq.rang);
}

static void
link_irq_start(void)
{
	uint32_t wanted = 1;

	if (link_irq.intid == 0 || link_irq.attached || link_irq.given_up) {
		return;
	}
	PE_parse_boot_argn("adsp_irq", &wanted, sizeof(wanted));
	if (wanted == 0) {
		tell("adsp: link: the doorbells' interrupt is not used (adsp_irq=0): the link's thread looks every millisecond\n");
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &link_irq.second);
	link_irq.foreign_now = false;
	__atomic_store_n(&link_irq.rang, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&link_irq.on, 1, __ATOMIC_RELEASE);
	/* (attaching enables the line: a ring already there comes at once, and only wakes the thread) */
	if (gic_v3_spi_attach(link_irq.intid, false, link_irq_arrived, NULL) != KERN_SUCCESS) {
		__atomic_store_n(&link_irq.on, 0, __ATOMIC_RELEASE);
		tell("adsp: link: THE DOORBELLS' INTERRUPT (GIC %u) CANNOT BE TAKEN: the link's thread looks every millisecond\n",
		    link_irq.intid);
		return;
	}
	link_irq.attached = true;
	tell("adsp: link: the doorbells' interrupt (GIC %u, level) wakes the link's thread; a net every %u ms\n", link_irq.intid,
	    LINK_NET_MS);
	/*
	 * And the system while it sleeps (COMMON-PORT.md "System sleep", step 3): the battery manager's notices (a charger
	 * plugged in or pulled out) ring these doorbells. Its handler runs once the sleep is over (a dark wake), the link's
	 * thread reads the notice, the battery manager's round tells battery.c, and a charger plugged in lights the display.
	 */
	if (hakios_sleep_wake_source != NULL) {
		hakios_sleep_wake_source(link_irq.intid);
	}
}

/* The doorbells' interrupt while it wakes the system (GenericARMPE.cpp names such a wake); 0: none. */
uint32_t hakios_adsp_wake_intid(void);
uint32_t
hakios_adsp_wake_intid(void)
{
	return link_irq.attached ? link_irq.intid : 0;
}

static void
link_irq_stop(void)
{
	if (link_irq.attached) {
		gic_v3_spi_detach(link_irq.intid);
		link_irq.attached = false;
		tell("adsp: link: the doorbells' interrupt: %u taken; waits ended by it %u, by the net %u (of those %u found work); "
		    "another's ring left uncleared %u times; the always-on processor's rings cleared %u\n", link_irq.count,
		    link_irq.by_line, link_irq.by_net, link_irq.net_found, link_irq.foreign, doorbell.aop);
	}
	__atomic_store_n(&link_irq.on, 0, __ATOMIC_RELEASE);
}

/* Until the DSP may have said something. True if a ring (or the millisecond look) ended it, false if the net did. */
static bool
link_wait(void)
{
	bool off;

	if (!link_irq.attached || !__atomic_load_n(&link_irq.on, __ATOMIC_ACQUIRE) || link_irq.foreign_now) {
		sleep_us(1000);
		return true;
	}
	off = hakios_screen_off != NULL && hakios_screen_off();
	if (off && hakios_assert_wait_net != NULL) {
		(void)hakios_assert_wait_net((event_t)&link_irq.rang, LINK_NET_OFF_MS);
	} else {
		assert_wait_timeout((event_t)&link_irq.rang, THREAD_UNINT, off ? LINK_NET_OFF_MS : LINK_NET_MS, NSEC_PER_MSEC);
	}
	if (__atomic_exchange_n(&link_irq.rang, 0, __ATOMIC_ACQUIRE) != 0 || !link_wanted) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		link_irq.by_line++;
		return true;
	}
	(void)thread_block(THREAD_CONTINUE_NULL);
	if (__atomic_exchange_n(&link_irq.rang, 0, __ATOMIC_ACQUIRE) != 0) {
		link_irq.by_line++;
		return true;
	}
	link_irq.by_net++;
	return false;
}

/* After doorbells(): the line on again, unless a ring that is not the audio DSP's is left (it would hold the line high). */
static void
link_irq_rearm(void)
{
	uint32_t who;

	if (!link_irq.attached) {
		return;
	}
	if (!__atomic_load_n(&link_irq.on, __ATOMIC_ACQUIRE)) {
		if (!link_irq.given_up) {
			link_irq.given_up = true;
			tell("adsp: link: MORE THAN %u DOORBELL INTERRUPTS IN A SECOND: the line is given up for this boot; the link's "
			    "thread looks every millisecond\n", LINK_IRQ_STORM);
		}
		return;
	}
	who = rd(ipcc.base + IPCC_RECEIVED);
	/* (a ring of the DSP's, or the always-on processor's we clear, since doorbells(): the line brings it again at once) */
	if (who != IPCC_NOBODY && who >> 16 != IPCC_LPASS && !(who >> 16 == IPCC_AOP && clear_aop_rings)) {
		if (!link_irq.foreign_now && link_irq.foreign < 4) {
			tell("adsp: link: a ring of another processor's is left uncleared (%#x): the line stays masked and the link's "
			    "thread looks every millisecond while it is there\n", who);
		}
		link_irq.foreign++;
		link_irq.foreign_now = true;
		return;
	}
	link_irq.foreign_now = false;
	gic_v3_spi_unmask(link_irq.intid);
}

/* ---- the link's thread ----------------------------------------------------------------------------- */

static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct smp2p words, last;
	struct glink_packet *packet;
	bool gave_up = false;

	link_thread_is = current_thread();
	bzero(&last, sizeof(last));
	dsp_words(&last);
	while (link_wanted) {
		bool rung = link_wait(), found = false;
		bool off_ring = rung && hakios_screen_off != NULL && hakios_screen_off();

		doorbells();
		link_irq_rearm();
		if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
			last = words;
			found = true;
			if (off_ring) {
				adsp_rx_smp2p_off++;
				off_ring = false;
			}
			dsp_listen(&words);
			if ((dsp_state(&words) & DSP_FATAL) && !gave_up) {
				gave_up = true;
				/*
				 * (whoever sends to it would wait five seconds for an intent it never gives, and a question over APR
				 * for an answer that never comes -- the sound's and the microphones' way down, a command after another,
				 * and the battery's every round: they fail at once from here, as on Linux once the DSP has crashed)
				 */
				lck_mtx_lock(&glink_lock);
				glink.given_up = true;
				lck_mtx_unlock(&glink_lock);
				printf("adsp: link: THE AUDIO DSP SAYS IT HAS GIVEN UP (\"slave-kernel\" = %#x)\n", dsp_state(&words));
				show_crash_reason();
			}
		}
		for (;; found = true) {
			unsigned from = CHANNELS;

			lck_mtx_lock(&glink_lock);
			glink_pump();
			packet = NULL;
			for (unsigned c = 0; c < CHANNELS && packet == NULL; c++) {
				struct glink_channel *channel = &glink.channel[c];

				if ((packet = channel->first) != NULL) {
					channel->first = packet->next;
					channel->last = channel->first == NULL ? NULL : channel->last;
					from = c;
				}
			}
			lck_mtx_unlock(&glink_lock);
			if (packet == NULL) {
				break;
			}
			adsp_rx_n[from]++;
			{
				uint32_t armed = adsp_wake_armed;

				if (armed != 0 && os_atomic_cmpxchg(&adsp_wake_armed, armed, 0, relaxed)) {
					struct adsp_wake_note *w = &adsp_wake[(armed - 1) % ADSP_WAKE_RING];

					w->got_channel = from;
					w->length = packet->length;
					bzero(w->got_word, sizeof(w->got_word));
					memcpy(w->got_word, packet->data, MIN(packet->length, sizeof(w->got_word)));
					w->got_ms = (uint32_t)adsp_abs_ms(mach_absolute_time() - w->marked_at);
				}
			}
			if (off_ring) {
				struct qrtr_header h;
				uint32_t at = 0;

				off_ring = false;
				adsp_rx_first_off[from]++;
				if (from == CHANNEL_QRTR && qrtr_frame(packet->data, packet->length, &h, &at) == QRTR_FRAME_OK) {
					uint32_t k = adsp_qrtr_first_n++ % ADSP_QRTR_RING;

					adsp_qrtr_first[k].node = h.from_node;
					adsp_qrtr_first[k].port = h.from_port;
					adsp_qrtr_first[k].type = h.type;
					/* (a QMI datagram: type, transaction, then the message's id) */
					adsp_qrtr_first[k].msg = at + 5 <= packet->length ?
					    (uint32_t)packet->data[at + 3] | (uint32_t)packet->data[at + 4] << 8 : ~0u;
				}
			}
			if (from == CHANNEL_QRTR) {
				lck_mtx_lock(&qrtr_calling);
				qrtr_input(packet->data, packet->length);
				lck_mtx_unlock(&qrtr_calling);
			} else if (from == CHANNEL_PMIC) {
				battmgr_input(packet->data, packet->length);
			} else if (from == CHANNEL_PCIE) {
				pcie_drv_input(packet->data, packet->length);
			} else if (from == CHANNEL_FASTRPC) {
				hakios_fastrpc_input(packet->data, packet->length);
			} else if (gpr) {
				gpr_input(packet->data, packet->length);
			} else {
				apr_input(packet->data, packet->length);
			}
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		if (!rung && found) {
			link_irq.net_found++;
		}
		if (off_ring) {
			adsp_rx_empty_off++;
		}
		lck_mtx_lock(&qrtr_calling);
		qrtr_fresh();
		lck_mtx_unlock(&qrtr_calling);
	}
	link_runs = false;
	thread_terminate(current_thread());
}

static void
link_stop(void)
{
	struct glink_packet *packet;

	if (link_runs) {
		link_wanted = false;
		thread_wakeup((event_t)&link_irq.rang);
		for (unsigned ms = 0; ms < 2000 && link_runs; ms++) {
			sleep_ms(1);
		}
		if (!link_runs) {
			link_irq_stop();
		}
		printf("adsp: link: %s; GLINK said %u and heard %u messages, QRTR sent %u and received %u datagrams, APR %u and %u "
		    "packets; its doorbells heard: GLINK %u, SMP2P %u\n", link_runs ? "THE THREAD DOES NOT END" : "down", glink.said,
		    glink.heard, qrtr_out, qrtr_in, apr_out, apr_in, doorbell.glink, doorbell.smp2p);
	}
	lck_mtx_lock(&glink_lock);
	glink.up = false;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->open = false;
		while ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		channel->last = NULL;
	}
	lck_mtx_unlock(&glink_lock);
	lck_mtx_lock(&qrtr_lock);
	bzero(qrtr_servers, sizeof(qrtr_servers));
	lck_mtx_unlock(&qrtr_lock);
	qrtr_peer = 0;
}

/* ---- step 8: GLINK's queues, looked at -------------------------------------------------------------- */

static bool
step_queues(void)
{
	struct glink_message message;
	uint32_t head, tail;

	announce("find GLINK's descriptor and the two queues, and read what the audio DSP has put into its own");
	if (!glink_find()) {
		printf("adsp: %u: GLINK's items are not all there, or not of a shape this knows (descriptor %#x, ours %#x of %u bytes, "
		    "the DSP's %#x of %u)\n", step, glink.descriptor, glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	head = smem_word(glink.descriptor + GLINK_THEIR_HEAD);
	tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);
	printf("adsp: %u: our queue: %u bytes at %#lx, written to %#x, read by the DSP to %#x; the DSP's: %u bytes at %#lx, written "
	    "to %#x, read by us to %#x\n", step, glink.ours_size, SMEM_PHYS + glink.ours, smem_word(glink.descriptor + GLINK_OUR_HEAD),
	    smem_word(glink.descriptor + GLINK_OUR_TAIL), glink.theirs_size, SMEM_PHYS + glink.theirs, head, tail);
	for (uint32_t at = 0, shown = 0; at + sizeof(message) <= head && head < glink.theirs_size && tail == 0 && shown < 8; shown++) {
		char name[33] = "";
		uint32_t length = sizeof(message);

		glink_peek(&message, at, sizeof(message));
		if (message.command == GLINK_OPEN) {
			glink_peek(name, at + 8, message.param2 < 32 ? message.param2 : 32);
			length += message.param2;
		}
		printf("adsp: %u:   in the DSP's queue at %#x: %s %u %#x %s\n", step, at, glink_name(message.command), message.param1,
		    message.param2, printable(name, sizeof(name), name, sizeof(name)));
		if (message.command != GLINK_VERSION && message.command != GLINK_OPEN) {
			break;
		}
		at += (length + 7) & ~7u;
	}
	return true;
}

/* ---- step 9: GLINK, spoken -------------------------------------------------------------------------- */

static bool
step_link(void)
{
	thread_t thread;
	uint64_t began;

	if (!dsp_started || glink.descriptor == 0) {
		return false;
	}
	if (link_runs) {
		/* (link_stop() went on after two seconds without it: a second thread would read the same queue as the first) */
		printf("adsp: %u: the link's thread from before has not ended: GLINK is not taken up again\n", step);
		return false;
	}
	announce("take up GLINK with the audio DSP: our version, then whatever its messages call for; a thread of ours listens "
	    "from here on, every millisecond");
	snprintf(last_write, sizeof(last_write), "step %u took up GLINK", step);
	lck_mtx_lock(&glink_lock);
	glink.features = GLINK_INTENT_REUSE;
	glink.agreed = glink.broken = glink.given_up = false;
	glink.said = glink.heard = 0;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->asked = channel->acknowledged = channel->open = false;
		channel->theirs = channel->our_intent_count = channel->openings = 0;
		bzero(channel->their_intents, sizeof(channel->their_intents));
	}
	apr_in = apr_out = 0;
	audio_up = false;
	bzero(glink.others, sizeof(glink.others));
	glink.trace = 60;
	glink.up = true;
	qrtr_hellos = qrtr_in = qrtr_out = qrtr_lookups = qrtr_hello_answered = 0;
	doorbell.since = began = now_us();
	glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
	lck_mtx_unlock(&glink_lock);
	link_wanted = link_runs = true;
	link_irq_start();
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		link_irq_stop();
		printf("adsp: %u: no thread\n", step);
		return false;
	}
	thread_deallocate(thread);
	for (unsigned ms = 0; ms < 5000 && !glink.channel[CHANNEL_QRTR].open && !glink.broken; ms++) {
		sleep_ms(1);
	}
	if (gpr && glink.agreed) {
		/*
		 * GPR's channel is opened from our side (Linux: the qcom,gpr node under qcom,glink makes the rpmsg device, which
		 * opens "adsp_apps"); the DSP answers with its own open once its audio services run, and the channel is open
		 * both ways from then on (glink_pump()).
		 */
		struct glink_channel *channel = &glink.channel[CHANNEL_APR];
		uint32_t size = (uint32_t)strlen(channel->name) + 1;
		char name[33];

		lck_mtx_lock(&glink_lock);
		if (!channel->asked) {
			bzero(name, sizeof(name));
			strlcpy(name, channel->name, sizeof(name));
			glink_say(GLINK_OPEN, channel->ours, size, name, (size + 7) & ~7u);
			channel->asked = true;
		}
		lck_mtx_unlock(&glink_lock);
		printf("adsp: %u: \"%s\" opened from our side as channel %u (GPR's)\n", step, channel->name, channel->ours);
	}
	sleep_ms(50);
	printf("adsp: %u: %llu ms after our version: versions %s (features %#x); the channel \"IPCRTR\" is %s, \"%s\" %s; "
	    "the DSP also opened \"%s\" \"%s\" \"%s\" \"%s\"\n", step, (now_us() - began) / 1000, glink.agreed ? "agreed" :
	    "NOT AGREED", glink.features, glink.channel[CHANNEL_QRTR].open ? "OPEN" : "NOT OPEN", glink.channel[CHANNEL_APR].name,
	    glink.channel[CHANNEL_APR].open ? "OPEN" : "NOT OPEN", glink.others[0], glink.others[1], glink.others[2], glink.others[3]);
	return glink.channel[CHANNEL_QRTR].open;
}

/* ---- step 10: QRTR ---------------------------------------------------------------------------------- */

static bool
step_qrtr(void)
{
	unsigned services = 0;

	if (!glink.channel[CHANNEL_QRTR].open) {
		return false;
	}
	/* boot-arg adsp_listen=N: for how many seconds (default 3) the services the DSP tells of are written down */
	PE_parse_boot_argn("adsp_listen", &listen_seconds, sizeof(listen_seconds));
	announce("listen to QRTR on the channel: the DSP's hello (answered from the link's thread), and the services it tells of");
	for (unsigned ms = 0; ms < listen_seconds * 1000; ms++) {
		sleep_ms(1);
	}
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	printf("adsp: %u: after %u s: %s; the DSP is node %u and has told of %u services; it looked for %u of ours; QRTR received %u "
	    "and sent %u datagrams\n", step, listen_seconds, qrtr_hellos ? "HELLO BOTH WAYS" : "NO HELLO FROM THE DSP", qrtr_peer,
	    services, qrtr_lookups, qrtr_in, qrtr_out);
	return qrtr_hellos != 0;
}

/* ---- step 11: APR ---------------------------------------------------------------------------------- */

/*
 * With GPR: its channel open both ways (the DSP opens its side once its audio services run), then APM asked whether
 * the framework is ready (APM_CMD_GET_SPF_STATE; the answer's word is 1 when it is), again and again until it is or
 * adsp_apr_wait seconds pass.
 */
static bool
step_gpr(void)
{
	uint32_t wait_seconds = 10, asked = 0, state = 0;
	uint64_t began = now_us(), opened;
	struct hakios_apr_answer answer;

	PE_parse_boot_argn("adsp_apr_wait", &wait_seconds, sizeof(wait_seconds));
	announce("wait for the audio DSP to open GPR's channel (adsp_apps) from its side, then ask APM whether the audio "
	    "framework (SPF) is ready, again and again");
	while (!glink.channel[CHANNEL_APR].open && now_us() - began < wait_seconds * 1000000ull) {
		sleep_ms(1);
	}
	opened = now_us();
	if (!glink.channel[CHANNEL_APR].open) {
		tell("adsp: %u: GPR: THE CHANNEL \"adsp_apps\" IS NOT OPEN after %u s (we asked: %s, the DSP acknowledged: %s, the DSP "
		    "opened its side: %s)\n", step, wait_seconds, glink.channel[CHANNEL_APR].asked ? "yes" : "no",
		    glink.channel[CHANNEL_APR].acknowledged ? "yes" : "no", glink.channel[CHANNEL_APR].theirs ? "yes" : "no");
		return false;
	}
	bzero(&answer, sizeof(answer));
	while (now_us() - began < wait_seconds * 1000000ull) {
		asked++;
		if (gpr_ask(GPR_PORT_APM, APM_CMD_GET_SPF_STATE, NULL, 0, 500, &answer) && answer.opcode == APM_CMD_RSP_GET_SPF_STATE) {
			state = answer.words[0];
			if (state == 1) {
				break;
			}
		}
		sleep_ms(200);
	}
	audio_up = state == 1;
	tell("adsp: %u: GPR: the channel open %llu ms after we asked; %s after %u questions (the last answer: opcode %#x, %u bytes, "
	    "%#x %#x)\n", step, (opened - began) / 1000, state == 1 ? "SPF IS READY" : "SPF DOES NOT SAY IT IS READY", asked,
	    answer.opcode, answer.length, answer.words[0], answer.words[1]);
	return state == 1;
}

static bool
step_apr(void)
{
	uint32_t wait_seconds = 10, asked = 0, state = 0;
	uint64_t began = now_us();

	if (gpr) {
		return step_gpr();
	}

	/* boot-arg adsp_apr_wait=N: for how many seconds (default 10) the core service is asked whether the audio services are up */
	PE_parse_boot_argn("adsp_apr_wait", &wait_seconds, sizeof(wait_seconds));
	announce("ask the audio DSP's core service over APR whether the audio services are up (again and again, as Android "
	    "does), then which services it has");
	for (unsigned ms = 0; ms < 3000 && !glink.channel[CHANNEL_APR].open; ms++) {
		sleep_ms(1);
	}
	if (!glink.channel[CHANNEL_APR].open) {
		printf("adsp: %u: the channel \"apr_audio_svc\" is not open: the DSP has not opened it\n", step);
		return false;
	}
	while (now_us() - began < wait_seconds * 1000000ull) {
		asked++;
		if (apr_ask(APR_SVC_ADSP_CORE, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0, 500) &&
		    apr_answer.opcode == AVCS_CMDRSP_ADSP_EVENT_GET_STATE) {
			state = apr_answer.words[0];
			if (state == 1) {
				break;
			}
		}
		sleep_ms(200);
	}
	audio_up = state == 1;
	printf("adsp: %u: %s after %llu ms and %u questions (the last answer: opcode %#x, %u bytes, %#x)\n", step, state == 1 ?
	    "THE AUDIO SERVICES ARE UP" : "THE AUDIO SERVICES DO NOT SAY THEY ARE UP", (now_us() - began) / 1000, asked,
	    apr_answer.opcode, apr_answer.length, apr_answer.words[0]);
	if (apr_ask(APR_SVC_ADSP_CORE, AVCS_GET_VERSIONS, NULL, 0, 1000)) {
		char line[400];
		int at = 0;

		for (uint32_t i = 0; i < apr_answer.length / 4 && i < 64 && at < (int)sizeof(line) - 12; i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %#x", apr_answer.words[i]);
		}
		printf("adsp: %u: the services and their versions (opcode %#x, %u bytes):%s\n", step, apr_answer.opcode,
		    apr_answer.length, line);
	} else {
		printf("adsp: %u: no answer to the question of the services' versions\n", step);
	}
	return state == 1;
}

/* ---- the steps, and their end ----------------------------------------------------------------------- */

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_header, step_image, step_our_item, step_start, step_queues, step_link,
	step_qrtr, step_apr,
};

static bool keep;                       /* the DSP and the link stay up while the system runs (adsp_keep, adsp=1) */

static void
steps_over(uint32_t done)
{
	lck_mtx_lock(&dsp_lock);
	/* (with GPR the battery needs only the link and QRTR, step 10: the DSP stays for it if GPR's step fails) */
	if (dsp_started && keep && (done == last_step || (gpr && done >= 10))) {
		printf("adsp: THE AUDIO DSP STAYS ON while the system runs%s\n", link_runs ? ", and the link with it" : "");
	} else if (dsp_started) {
		dsp_shutdown("the steps are over");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* When the run ends in order: a DSP that runs is shut down, for the next kernel to start again. */
void
hakios_adsp_stop(void)
{
	battmgr_stop();
	if (!hakios_board_has(HAKIOS_HAS_SENSORS_SLPI)) {
		hakios_ssc_dsp_down();                 /* (the sensors' streams stopped and their port given back first) */
		hakios_fastrpc_dsp_down();             /* (and the sensors' domain no longer served) */
	}
	hakios_sound_dsp_down();               /* the amplifiers, the stream and the port first, while the DSP still listens */
	hakios_mic_dsp_down();                 /* ... and the microphones' path: its stream, its votes and clocks, the codec */
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		unsigned services = 0;
		uint32_t node = qrtr_peer;
		bool down;

		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			services += qrtr_servers[i].there;
		}
		down = dsp_shutdown("the run is about to end");
		/* (said again at the end: a long run's log keeps its beginning and its end, and the middle may be gone) */
		tell("adsp: the audio DSP is off: it had been up%s (node %u, %u services; audio services %s), it %s, and TrustZone %s\n",
		    node ? " and linked" : ", NOT LINKED", node, services, audio_up ? "up" : "NOT UP", stopped_by_its_word ?
		    "stopped when asked" : "DID NOT SAY IT HAD STOPPED", down ? "has shut it down" : "DID NOT SHUT IT DOWN");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* The same on a panic's way back to the loader: one processor, interrupts off, no lock, no sleep. */
void
hakios_adsp_quiesce(void)
{
	hakios_sound_quiesce();                /* the amplifiers off, whatever the DSP's state */
	if (!dsp_started) {
		return;
	}
	leaving = true;
	new_from = ~0u;
	dsp_shutdown("the kernel is on its way back to the loader");
}

static void
run_steps(void)
{
	uint32_t done = 0;

	for (step = 1; step <= last_step; step++) {
		if (!steps[step - 1]()) {
			printf("adsp: step %u: FAILED; the steps after it are not attempted\n", step);
			break;
		}
		printf("adsp: step %u: done\n", step);
		done = step;
	}
	step = done;
	new_from = STEPS + 1;
	steps_over(done);
	printf("adsp: over after step %u; %s\n", done, last_write);
}

static void
whole_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began = now_us();
	unsigned services = 0;

	/* (the firmware may be on the root file system, which is not mounted yet when this begins: a minute at most) */
	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	run_steps();
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	if ((step == STEPS || (gpr && step >= 10)) && dsp_started) {
		uint32_t wait_s = 0;

		tell("adsp: THE AUDIO DSP IS UP AND LINKED%s, %llu ms after the kernel began on it (the root's waited for included): "
		    "node %u, %u services; it stays on\n", step != STEPS ? ", ITS AUDIO SERVICES NOT UP" : gpr ?
		    ", its audio framework ready (GPR)" : ", its audio services up (APR)", (now_us() - began) / 1000, qrtr_peer, services);
		battmgr_start();                /* (how the battery is, from the DSP; battmgr=0: not asked) */
		/* boot-arg audio_wait=S: pause this many seconds (+15) before starting the sound path (for testing) */
		if (PE_parse_boot_argn("audio_wait", &wait_s, sizeof(wait_s)) && wait_s != 0) {
			sleep_ms((wait_s + 15) * 1000);
		}
		if (step == STEPS) {
			hakios_sound_dsp_up();         /* (boot-arg sound=N: the speakers' path, board/sound.c) */
			hakios_mic_dsp_up();           /* (boot-arg mic=N: the microphones' path, board/mic.c; APR's or GPR's) */
		}
		if (!hakios_board_has(HAKIOS_HAS_SENSORS_SLPI)) {
			hakios_fastrpc_dsp_up();        /* (boot-arg sensors=1: its sensors' domain served its files: board/fastrpc.c) */
			hakios_ssc_dsp_up(&qrtr_ops);   /* (boot-arg sensors=1: the motion sensors, from its sensor hub: board/ssc.c) */
		}
	} else {
		tell("adsp: THE AUDIO DSP DID NOT COME UP: step %u failed (%s); see the kernel's own log for the steps\n", step + 1,
		    last_write);
	}
	adsp_init_done = true;
	thread_terminate(current_thread());
}

/* Called while the system starts (bsd/dev/board/drivers.c), after the Wi-Fi's start has been set going. */
void
hakios_adsp_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on = 0;
	thread_t thread;

	PE_parse_boot_argn("adsp_step", &last_step, sizeof(last_step));
	if (last_step == 0 && (!PE_parse_boot_argn("adsp", &on, sizeof(on)) || on != 1)) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_ADSP) || board->adsp.firmware == NULL || board->adsp.memory == 0 ||
	    board->adsp.memory_size == 0) {
		printf("adsp: adsp=1 and adsp_step=N are for a phone's audio DSP: this board's board.dts lists no \"adsp\" with "
		    "an adsp { } section\n");
		return;
	}
	if (board->rpmh.cmd_db == 0 || board->rpmh.rsc == 0 || board->ipc.aoss == 0 || board->ipc.ipcc == 0 ||
	    board->ipc.smem == 0 || board->ipc.smem_lock == 0) {
		printf("adsp: disabled: the SoC file does not say where RPMh and the way to the other processors are (rpmh { }, "
		    "ipc { }): the DSP's supplies are asked for there, and the DSP is talked to through it\n");
		return;
	}
	rsc.phys = board->rpmh.rsc;
	aoss.phys = board->ipc.aoss;
	ipcc.phys = board->ipc.ipcc;
	smem_lock.phys = board->ipc.smem_lock;
	adsp_firmware = board->adsp.firmware;
	adsp_memory = board->adsp.memory;
	adsp_memory_size = board->adsp.memory_size;
	if (board->adsp.charge_counter_divisor != 0) {
		charge_counter_divisor = board->adsp.charge_counter_divisor;
	}
	gpr = board->adsp.gpr;
	if (gpr) {
		glink.channel[CHANNEL_APR].name = "adsp_apps";  /* (dt: qcom,gpr under qcom,glink, intents 20 x 512) */
	}
	link_irq.intid = board->adsp.interrupt;
	batt_shift = board->adsp.battery_linux_numbers ? 0 : 1;
	current_positive_discharging = board->adsp.current_positive_discharging;
	pack_uah = board->adsp.pack_uah;
	oplus_charger = board->adsp.oplus_charger;
	clear_aop_rings = !hakios_board_has(HAKIOS_HAS_WIFI_WCN6750);
	if (last_step == 0) {
		/* all of it, on a thread of its own, and left up */
		last_step = STEPS;
		keep = true;
		quiet = !option("adsp_loud");      /* (adsp_loud=1: every step's lines in the loader's log too) */
		pause_ms = 0;
		listen_seconds = 1;
		new_from = STEPS + 1;
		if (kernel_thread_start(whole_thread, NULL, &thread) != KERN_SUCCESS) {
			printf("adsp: no thread: the audio DSP is not brought up\n");
			return;
		}
		thread_deallocate(thread);
		tell("adsp: the audio DSP is being brought up beside the system's start (adsp=1)\n");
		return;
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	keep = option("adsp_keep");
	new_from = last_step;
	PE_parse_boot_argn("adsp_new", &new_from, sizeof(new_from));
	PE_parse_boot_argn("adsp_pause", &pause_ms, sizeof(pause_ms));
	printf("adsp: steps up to %u; those from %u on are new and wait %u ms after each announcement\n", last_step, new_from,
	    pause_ms);
	run_steps();
	if (option("adsp_return")) {
		printf("adsp: back to the loader (adsp_return)\n");
		loader_return();
	}
	printf("adsp: the system goes on starting\n");
}
