/*
 * The sensor processor (SLPI, Qualcomm's "SSC"): started from the board's slpi { } description, linked over GLINK/QRTR,
 * serving the service registry locator (QMI service 64) for slpir.jsn and slpius.jsn, then handing the FastRPC channel
 * to board/fastrpc.c and the QRTR router to board/ssc.c.
 *
 * Boot arguments:
 *   slpi=1        start SLPI beside the system (after ADSP finishes starting), keep it running, start FastRPC and SSC
 *   slpi_step=N   run steps 1..N synchronously and stop (for bring-up diagnostics)
 *   slpi_keep=1   with slpi_step=N, leave SLPI running at the end
 *   slpi_wait=S   seconds to wait for SMP2P ready/handover (default 10)
 *
 * Steps:
 *   1  survey     SMEM partition (0, pid), SMP2P items, GLINK items, crash reason
 *   2  firmware   read slpi.mdt + slpi.bNN from modem FAT partition; check & relocate (e.g. 0x88000000 -> 0x87f00000)
 *   3  wait-adsp  wait for ADSP startup to settle (so AOSS mailbox & lcx/lmx rails are coordinated)
 *   4  header     shut down any previously-running SLPI; SCM_PAS_INIT_IMAGE + SCM_PAS_MEM_SETUP (PAS id)
 *   5  image      write relocated segments to slpi_region, read back to verify
 *   6  smp2p      create/fill our SMP2P item ("master-kernel", "sleepstate"), reset GLINK marks
 *   7  start      refcounted lcx/lmx vote, AOP load_state "slpi: on", SCM_PAS_AUTH_AND_RESET, wait ready+handover
 *   8  queues     find GLINK descriptor (478) and queues (479, 480) in SMEM partition (0, pid)
 *   9  link       GLINK version handshake, open IPCRTR and fastrpcglink-apps-dsp, start link thread
 *  10  qrtr       QRTR hello, list services, host service locator (QMI service 64) for slpir.jsn & slpius.jsn
 *  11  sensors    start FastRPC (board/fastrpc.c) and SSC client (board/ssc.c)
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <sys/board/input.h>
#include <sys/board/motion.h>
#include <sys/board/qrtr.h>
#include "board.h"
#include "cache.h"
#include "scm.h"
#include "time.h"

#define HAKIOS_MMIO_EXACT
#include "mmio.h"
#include "smem.h"
#include "smp2p.h"
#include "ipc.h"
#include "ipcc.h"
#include "mdt.h"
#include "glink_queue.h"
#include "qrtr_frame.h"

#define fat_alloc(size)         kalloc_data((size), Z_WAITOK)
#define fat_free(pointer, size) kfree_data((pointer), (size))
#include "fatfile.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);
extern int hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *buffer, uint64_t length, uint64_t *read_out);
extern lck_mtx_t hakios_smem_alloc_lock;
extern bool hakios_lpass_rails_vote(bool on);
extern bool hakios_adsp_is_done(void);
extern bool hakios_adsp_mailbox_send(const char *text);

#define STEPS                   11
#define SMEM_US                 0u
#define LOCK_OWNER              0x000
#define LOCK_US                 1u
#define MAX_SEGMENTS            48

#define ITEM_GLINK_DESC         478u
#define ITEM_GLINK_OURS         479u
#define ITEM_GLINK_THEIRS       480u

#define DSP_FATAL               (1u << 0)
#define DSP_READY               (1u << 1)
#define DSP_HANDOVER            (1u << 2)
#define DSP_STOP_ACK            (1u << 3)
#define DSP_STOP                (1u << 0)
#define OUR_ENTRY_STOP          "master-kernel"
#define PROC_AWAKE              (1u << 12)  /* Qualcomm smp2p_sleepstate.c */
#define OUR_ENTRY_SLEEP         "sleepstate"

#define GLINK_INTENT_REUSE      (1u << 0)
#define QMI_REQUEST             0u
#define QMI_RESPONSE            2u
#define SERVREG_SERVICE         64u
#define SERVREG_INSTANCE        257u
#define SERVREG_GET_DOMAIN_LIST 0x21u
#define SERVREG_PFR             0x24u

static LCK_GRP_DECLARE(slpi_lock_group, "hakios-slpi");
static LCK_MTX_DECLARE(say_lock, &slpi_lock_group);
static LCK_MTX_DECLARE(dsp_lock, &slpi_lock_group);
static LCK_MTX_DECLARE(glink_lock, &slpi_lock_group);
static LCK_MTX_DECLARE(qrtr_lock, &slpi_lock_group);

static struct {
	uint32_t memory, memory_size;
	uint32_t pas, pid, ipcc_client;
	uint32_t smp2p_in, smp2p_out, crash_item;
	uint32_t fastrpc_stream, fastrpc_iova;
	uint32_t smem_phys, smem_size, smem_lock_phys, ipcc_phys;
} cfg;

static uint32_t step, last_step;
static bool keep, quiet, leaving;
static char last_write[96] = "nothing written";
static bool dsp_started, rails_asked, image_written, stopped_by_its_word;
static bool smp2p_agreed, smp2p_restart_acks, smp2p_restart_acked;
static uint32_t our_item;
static volatile uint8_t *smem;
static vm_offset_t ipcc_base, smem_lock_base;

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

/* ---- SMEM / SMP2P / IPCC helpers ---------------------------------------------------------------- */

static struct hakios_smem
smem_area(void)
{
	if (smem == NULL) {
		smem = (volatile uint8_t *)ml_io_map_unmappable(cfg.smem_phys, cfg.smem_size, VM_WIMG_WCOMB);
	}
	return (struct hakios_smem){ smem, cfg.smem_size };
}

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_peek(&area, offset, to, size);
}

static void
smem_poke(uint32_t offset, uint32_t value)
{
	(void)smem_area();
	wr((vm_offset_t)smem + offset, value);
}

static uint32_t
smem_word(uint32_t offset)
{
	(void)smem_area();
	return rd((vm_offset_t)smem + offset);
}

static uint32_t
slpi_smem_item(uint32_t item, uint32_t *size)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_item(&area, SMEM_US, (uint16_t)cfg.pid, item, size);
}

static uint32_t
slpi_smem_partition(uint32_t *cacheline, uint32_t *size)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_partition(&area, SMEM_US, (uint16_t)cfg.pid, cacheline, size);
}

static void
need_ipcc(void)
{
	if (ipcc_base == 0) {
		ipcc_base = ml_io_map(cfg.ipcc_phys, 0x1000);
	}
}

static bool
dsp_words(struct smp2p *words)
{
	uint32_t size = 0, at = slpi_smem_item(cfg.smp2p_in, &size);

	if (at == 0 || size < sizeof(*words)) {
		return false;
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
		char name[17];

		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%#x;",
		    printable(name, sizeof(name), words->entry[i].name, 16), words->entry[i].value);
	}
	say("slpi: %u: %s: v%u feat %#x %u->%u flags %#x (%u/%u):%s\n", step, prefix,
	    words->version & 0xff, words->version >> 8, words->local, words->remote,
	    words->flags, words->valid, words->total, line);
}

static void
show_crash_reason(void)
{
	char text[129];
	uint32_t size = 0, at = slpi_smem_item(cfg.crash_item, &size);

	if (at == 0 || size == 0) {
		tell("slpi: %u: crash reason (item %u): not there\n", step, cfg.crash_item);
		return;
	}
	bzero(text, sizeof(text));
	smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	printable(text, sizeof(text), text, sizeof(text));
	if (text[0] == 0) {
		tell("slpi: %u: crash reason (item %u, %u bytes): empty\n", step, cfg.crash_item, size);
	} else {
		tell("slpi: %u: SLPI CRASH REASON (item %u): \"%s\"\n", step, cfg.crash_item, text);
	}
}

static struct hakios_ipcc_ring ring = { .name = "the sensor DSP" };

/* (on a phone whose doorbells' interrupt is not taken: board/ipcc.c) */
static void
doorbells(void)
{
	need_ipcc();
	for (unsigned i = 0; i < 8 && !hakios_ipcc_taken(); i++) {
		uint32_t who = rd(ipcc_base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY || who >> 16 != cfg.ipcc_client) {
			return;
		}
		wr(ipcc_base + IPCC_CLEAR, who);
		ring.glink += (who & 0xffff) == IPCC_GLINK;
		ring.smp2p += (who & 0xffff) == IPCC_SMP2P;
	}
}

/* ---- FAT firmware reading (modem partition) ----------------------------------------------------- */

static LCK_MTX_DECLARE(fat_lock, &slpi_lock_group);
static struct fat_volume fat_volume;
static int fat_opened = -1;

static int
fat_partition_read(__unused void *context, uint64_t offset, uint8_t *buffer, uint64_t length)
{
	return hakios_ufs_read_partition("modem", offset, buffer, length, NULL);
}

static uint8_t *
modem_fat_file(const char *name, uint64_t *size)
{
	char path[128];
	uint8_t *data = NULL;
	int error;

	snprintf(path, sizeof(path), "image/%s", name);
	lck_mtx_lock(&fat_lock);
	if (fat_opened != 0) {
		error = fat_open(&fat_volume, fat_partition_read, NULL);
		if (error != fat_opened) {
			tell("slpi: %u: modem FAT partition: %s (%d)\n", step, error == 0 ? "opened" : "failed", error);
		}
		fat_opened = error;
	}
	lck_mtx_unlock(&fat_lock);
	if (fat_opened != 0) {
		return NULL;
	}
	error = fat_file(&fat_volume, path, cfg.memory_size, &data, size);
	if (error != 0 || *size == 0) {
		if (data != NULL) {
			kfree_data(data, *size ? *size : 1);
		}
		return NULL;
	}
	return data;
}

static struct {
	uint8_t *header;
	uint64_t header_size;
	struct {
		uint32_t at, file_size, memory_size;
		uint8_t *file;
	} seg[MAX_SEGMENTS];
	unsigned count;
	uint32_t span;
} image;

static void
image_forget(void)
{
	if (image.header != NULL) {
		kfree_data(image.header, image.header_size);
	}
	for (unsigned s = 0; s < image.count; s++) {
		if (image.seg[s].file != NULL) {
			kfree_data(image.seg[s].file, image.seg[s].file_size);
		}
	}
	bzero(&image, sizeof(image));
}

/* ---- step 1: survey SMEM ------------------------------------------------------------------------ */

static bool
step_survey(void)
{
	struct smp2p words;
	uint32_t cl = 0, sz = 0, part = slpi_smem_partition(&cl, &sz);

	say("slpi: 1: SMEM partition (0, %u): %#x (%u bytes)\n", cfg.pid, part, sz);
	if (dsp_words(&words)) {
		show_words("SLPI SMP2P already present", &words);
	}
	say("slpi: 1: items: ours(%u)=%s glink(%u/%u/%u)=%s/%s/%s\n",
	    cfg.smp2p_out, slpi_smem_item(cfg.smp2p_out, &sz) ? "yes" : "no",
	    ITEM_GLINK_DESC, ITEM_GLINK_OURS, ITEM_GLINK_THEIRS,
	    slpi_smem_item(ITEM_GLINK_DESC, &sz) ? "yes" : "no",
	    slpi_smem_item(ITEM_GLINK_OURS, &sz) ? "yes" : "no",
	    slpi_smem_item(ITEM_GLINK_THEIRS, &sz) ? "yes" : "no");
	show_crash_reason();
	return part != 0;
}

/* ---- step 2: load & validate slpi.mdt + slpi.bNN ------------------------------------------------ */

static bool
step_firmware(void)
{
	struct elf_segment seg;
	uint64_t size = 0, total_files = 0;
	uint32_t count, hashes = 0, lowest = ~0u, highest = 0, base;

	image_forget();
	image.header = modem_fat_file("slpi.mdt", &size);
	if (image.header == NULL) {
		tell("slpi: 2: slpi.mdt not found in modem partition\n");
		return false;
	}
	image.header_size = size;
	count = mdt_segment_count(image.header, size, MAX_SEGMENTS, PAGE_SIZE);
	if (count == 0) {
		tell("slpi: 2: invalid slpi.mdt (%llu bytes)\n", size);
		goto fail;
	}
	base = mdt_image_base(image.header, count, cfg.memory);
	for (uint32_t i = 0; i < count; i++) {
		mdt_segment(image.header, i, &seg);
		if (!mdt_loaded(&seg)) {
			continue;
		}
		if (!mdt_within(&seg, base, cfg.memory_size)) {
			tell("slpi: 2: seg %u (%#x + %#x) outside window base %#x size %#x\n",
			    i, seg.paddr, seg.memory_size, base, cfg.memory_size);
			goto fail;
		}
		for (uint32_t j = 0; j < image.count; j++) {
			if (!mdt_apart(seg.paddr - base, seg.memory_size, image.seg[j].at, image.seg[j].memory_size)) {
				tell("slpi: 2: seg %u overlaps seg %u\n", i, j);
				goto fail;
			}
		}
		image.seg[image.count].at = seg.paddr - base;
		image.seg[image.count].file_size = seg.file_size;
		image.seg[image.count].memory_size = seg.memory_size;
		image.seg[image.count].file = NULL;
		if (seg.file_size != 0) {
			char name[20];
			uint64_t fsz = 0;

			snprintf(name, sizeof(name), "slpi.b%02u", i);
			image.seg[image.count].file = modem_fat_file(name, &fsz);
			if (image.seg[image.count].file == NULL || fsz != seg.file_size) {
				tell("slpi: 2: %s missing or wrong size (%llu vs %u)\n", name, fsz, seg.file_size);
				if (image.seg[image.count].file != NULL) {
					kfree_data(image.seg[image.count].file, fsz);
					image.seg[image.count].file = NULL;
				}
				goto fail;
			}
			total_files += fsz;
		}
		lowest = seg.paddr < lowest ? seg.paddr : lowest;
		highest = seg.paddr + seg.memory_size > highest ? seg.paddr + seg.memory_size : highest;
		image.count++;
	}
	if (image.count == 0 || lowest != base || !mdt_header_whole(image.header, count, size, &hashes)) {
		tell("slpi: 2: header check failed (segs=%u lowest=%#x base=%#x hashes=%u size=%llu)\n",
		    image.count, lowest, base, hashes, size);
		goto fail;
	}
	image.span = ((highest + 0xfffu) & ~0xfffu) - base;
	tell("slpi: 2: slpi image whole: %u segs, %llu bytes files, span %#x in %#x at %#x%s\n",
	    image.count, total_files, image.span, cfg.memory_size, cfg.memory,
	    base != cfg.memory ? " (relocated)" : "");
	return true;
fail:
	image_forget();
	return false;
}

/* ---- step 3: wait for ADSP startup -------------------------------------------------------------- */

static bool
step_wait_adsp(void)
{
	uint32_t waited = 0;

	if (!hakios_board_has(HAKIOS_HAS_ADSP)) {
		return true;
	}
	while (!hakios_adsp_is_done() && waited < 15000) {
		sleep_ms(50);
		waited += 50;
	}
	say("slpi: 3: ADSP %s after %u ms\n", hakios_adsp_is_done() ? "done" : "still busy (continuing)", waited);
	return true;
}

/* ---- TrustZone / shutdown ----------------------------------------------------------------------- */

static int32_t
slpi_scm(const char *what, uint64_t fn, uint64_t args, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t *answer)
{
	int result;

	fn |= SCM_64 | SCM_SIP;
	snprintf(last_write, sizeof(last_write), "step %u scm %s", step, what);
	result = hakios_scm_call(fn, args, a1, a2, a3, answer);
	say("slpi: %u: scm %s -> %d (answer %#llx)\n", step, what, result, *answer);
	return result;
}

static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t size = 0, at = slpi_smem_item(cfg.smp2p_out, &size), value_at, state;
	uint64_t asked, now;
	int entry;

	if (at == 0 || size < sizeof(ours) || !smem_peek(at, &ours, sizeof(ours)) ||
	    ours.magic != SMP2P_MAGIC || (entry = smp2p_entry(&ours, OUR_ENTRY_STOP)) < 0) {
		return false;
	}
	if (!dsp_words(&theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		return false;
	}
	state = dsp_state(&theirs);
	if (state & DSP_STOP_ACK) {
		return true;
	}
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		return false;
	}
	need_ipcc();
	value_at = at + SMP2P_AT_VALUE((uint32_t)entry);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	hakios_barrier();
	wr(ipcc_base + IPCC_SEND, cfg.ipcc_client << 16 | IPCC_SMP2P);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (dsp_words(&theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	state = dsp_words(&theirs) ? dsp_state(&theirs) : 0;
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	hakios_barrier();
	return (state & DSP_STOP_ACK) != 0;
}

static void link_stop(void);

static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;
	bool voted;

	tell("slpi: %u: shutdown (%s)\n", step, why);
	if (!leaving) {
		link_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 1500 : 4000);
	voted = !leaving && !rails_asked && hakios_lpass_rails_vote(true);
	result = slpi_scm("pas_shutdown", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, cfg.pas, 0, 0, &answer);
	if (voted) {
		hakios_lpass_rails_vote(false);
	}
	if (result != 0 || answer != 0) {
		tell("slpi: %u: PAS shutdown failed (%d, %#llx)\n", step, result, answer);
		return false;
	}
	need_ipcc();
	wr(ipcc_base + IPCC_DISABLE, cfg.ipcc_client << 16 | IPCC_SMP2P);
	wr(ipcc_base + IPCC_DISABLE, cfg.ipcc_client << 16 | IPCC_GLINK);
	doorbells();
	if (!leaving) {
		hakios_ipcc_unlisten(&ring);
	}
	dsp_started = false;
	if (!leaving) {
		hakios_adsp_mailbox_send("{class: image, res: load_state, name: slpi, val: off}");
	}
	if (rails_asked) {
		hakios_lpass_rails_vote(false);
		rails_asked = false;
	}
	tell("slpi: %u: SLPI shut down (stop_ack=%s)\n", step, stopped_by_its_word ? "yes" : "no");
	return true;
}

/* ---- step 4: PAS init_image + mem_setup --------------------------------------------------------- */

static bool
step_header(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	if (image.count == 0) {
		return false;
	}
	if (dsp_words(&words)) {
		show_words("SLPI running before us", &words);
		if (!dsp_shutdown("prior instance")) {
			return false;
		}
		if (!stopped_by_its_word && !option("slpi_again")) {
			tell("slpi: 4: prior SLPI did not ack stop (pass slpi_again=1 to force)\n");
			return false;
		}
	}
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)page, image.header, image.header_size);
	hakios_cache_flush(page, page + PAGE_SIZE);
	hakios_barrier();
	result = slpi_scm("pas_init_image", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, cfg.pas, kvtophys(page), 0, &answer);
	kmem_free(kernel_map, page, PAGE_SIZE);
	if (result != 0 || answer != 0) {
		tell("slpi: 4: TrustZone rejected SLPI header (ret %d, ans %#llx, pa was %#llx)\n",
		    result, answer, (unsigned long long)kvtophys(page));
		return false;
	}
	result = slpi_scm("pas_mem_setup", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, cfg.pas, cfg.memory, image.span, &answer);
	if (result != 0 || answer != 0) {
		tell("slpi: 4: TrustZone rejected mem_setup (%#x, %#x): ret %d ans %#llx\n",
		    cfg.memory, image.span, result, answer);
		return false;
	}
	tell("slpi: 4: TrustZone accepted SLPI header and region (%#x + %#x)\n", cfg.memory, image.span);
	return true;
}

/* ---- step 5: write image to memory -------------------------------------------------------------- */

static uint64_t
seg_word(unsigned s, uint32_t at)
{
	uint64_t w = 0;

	for (unsigned b = 0; b < 8 && at + b < image.seg[s].file_size; b++) {
		w |= (uint64_t)image.seg[s].file[at + b] << (8 * b);
	}
	return w;
}

static bool
step_image(void)
{
	volatile uint64_t *mem;
	uint64_t written = 0, cleared = 0, wrong = 0;

	if (image.count == 0) {
		return false;
	}
	mem = (volatile uint64_t *)ml_io_map_unmappable(cfg.memory, cfg.memory_size, VM_WIMG_WCOMB);
	for (unsigned s = 0; s < image.count; s++) {
		volatile uint64_t *to = mem + image.seg[s].at / 8;

		for (uint32_t i = 0; i < image.seg[s].memory_size; i += 8) {
			to[i / 8] = seg_word(s, i);
		}
		written += image.seg[s].file_size;
		cleared += image.seg[s].memory_size - image.seg[s].file_size;
	}
	hakios_barrier();
	for (unsigned s = 0; s < image.count; s++) {
		volatile uint64_t *from = mem + image.seg[s].at / 8;

		for (uint32_t i = 0; i < image.seg[s].memory_size; i += 8) {
			wrong += from[i / 8] != seg_word(s, i);
		}
	}
	ml_io_unmap((vm_offset_t)mem, cfg.memory_size);
	tell("slpi: 5: wrote %u segs (%llu B data, %llu B zero, %llu wrong)\n", image.count, written, cleared, wrong);
	image_written = (wrong == 0);
	image_forget();
	return image_written;
}

/* ---- step 6: our SMP2P item --------------------------------------------------------------------- */

static bool
make_item(uint32_t partition, uint32_t partition_size, uint32_t id, const uint32_t *words, uint32_t bytes)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (bytes + 7) & ~7u, need_bytes = sizeof(entry) + item_size;
	uint32_t owner = ~0u, at;
	bool made = false;

	lck_mtx_lock(&hakios_smem_alloc_lock);
	if (smem_lock_base == 0) {
		smem_lock_base = ml_io_map(cfg.smem_lock_phys, 0x1000);
	}
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock_base + LOCK_OWNER, LOCK_US);
		owner = rd(smem_lock_base + LOCK_OWNER);
		if (owner == LOCK_US) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != LOCK_US) {
		lck_mtx_unlock(&hakios_smem_alloc_lock);
		return false;
	}
	if (!smem_peek(partition, &header, sizeof(header)) || header.size != partition_size ||
	    header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY ||
		    entry.item == id || (uint64_t)at + sizeof(entry) + entry.padding_header + entry.size > header.free_uncached) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached || need_bytes > header.free_cached - at) {
		goto out;
	}
	/* Publish only after the entire record is initialized, including reserved words and padding. */
	for (uint32_t i = 0; i < item_size; i += 4) {
		smem_poke(partition + at + sizeof(entry) + i, words && i < bytes ? words[i / 4] : 0);
	}
	smem_poke(partition + at, SMEM_CANARY | id << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, item_size - (uint32_t)bytes);
	smem_poke(partition + at + 12, 0);
	hakios_barrier();
	smem_poke(partition + __offsetof(struct smem_partition, free_uncached), at + need_bytes);
	hakios_barrier();
	made = true;
out:
	wr(smem_lock_base + LOCK_OWNER, 0);
	lck_mtx_unlock(&hakios_smem_alloc_lock);
	return made;
}

/* Android's Oplus sensor-devinfo publishes board data separately from the FastRPC registry.
 * Only create an absent item. Leave any boot firmware's existing record untouched. */
static void
oplus_sensor_info(const uint32_t *words)
{
	struct hakios_smem area = smem_area();
	struct smem_item found;
	uint32_t cl, size, part = hakios_smem_partition(&area, SMEM_GLOBAL, SMEM_GLOBAL, &cl, &size);
	const uint32_t bytes = HAKIOS_OPLUS_SENSOR_WORDS * sizeof(uint32_t);

	if (part && hakios_smem_items_of(&area, part, cl, &found, 1, 130)) {
		tell("slpi: Oplus SMEM 130 already present (%u bytes), unchanged\n", found.size);
	} else if (part && make_item(part, size, 130, words, bytes)) {
		tell("slpi: Oplus SMEM 130 published (%u bytes, light and proximity)\n", bytes);
	} else {
		tell("slpi: cannot publish Oplus SMEM 130\n");
	}
}

static bool
step_our_item(void)
{
	uint32_t cl = 0, sz = 0, part = slpi_smem_partition(&cl, &sz), name[4] = { 0 };
	struct smp2p ours;
	const uint32_t partition_size = sz;

	if (part == 0) {
		return false;
	}
	our_item = slpi_smem_item(cfg.smp2p_out, &sz);
	if (our_item == 0 || sz < sizeof(ours)) {
		if (!make_item(part, partition_size, cfg.smp2p_out, NULL, sizeof(ours))) {
			tell("slpi: 6: failed to allocate SMP2P item %u\n", cfg.smp2p_out);
			return false;
		}
		our_item = slpi_smem_item(cfg.smp2p_out, &sz);
	}
	if (our_item == 0) {
		return false;
	}
	for (uint32_t at = 0; at < sizeof(ours); at += 4) {
		smem_poke(our_item + at, 0);
	}
	hakios_barrier();
	smem_poke(our_item, SMP2P_MAGIC);
	smem_poke(our_item + SMP2P_AT_PROCESSORS, SMEM_US | cfg.pid << 16);
	bzero(name, sizeof(name));
	strlcpy((char *)name, OUR_ENTRY_STOP, sizeof(name));
	for (uint32_t w = 0; w < 4; w++) {
		smem_poke(our_item + SMP2P_AT_NAME(0) + 4 * w, name[w]);
	}
	bzero(name, sizeof(name));
	strlcpy((char *)name, OUR_ENTRY_SLEEP, sizeof(name));
	for (uint32_t w = 0; w < 4; w++) {
		smem_poke(our_item + SMP2P_AT_NAME(1) + 4 * w, name[w]);
	}
	smem_poke(our_item + SMP2P_AT_VALUE(1), PROC_AWAKE);
	smem_poke(our_item + SMP2P_AT_COUNTS, 16 | 2u << 16);
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	hakios_barrier();
	smp2p_agreed = smp2p_restart_acks = smp2p_restart_acked = false;
	need_ipcc();
	wr(ipcc_base + IPCC_SEND, cfg.ipcc_client << 16 | IPCC_SMP2P);
	if (hakios_board()->slpi.oplus_alsps) {
		oplus_sensor_info(hakios_board()->slpi.oplus_alsps);
	}
	say("slpi: 6: SMP2P item %u ready at %#lx\n", cfg.smp2p_out, (unsigned long)cfg.smem_phys + our_item);
	return true;
}

/* NO_WAKEUP clients depend on the AP state, including on dark wakes. Entry 0 is stop. */
void hakios_slpi_awake(bool awake);
void
hakios_slpi_awake(bool awake)
{
	if (!dsp_started || our_item == 0 || ipcc_base == 0) {
		return;
	}
	smem_poke(our_item + SMP2P_AT_VALUE(1), awake ? PROC_AWAKE : 0);
	hakios_barrier();
	wr(ipcc_base + IPCC_SEND, cfg.ipcc_client << 16 | IPCC_SMP2P);
}

static void
dsp_listen(const struct smp2p *theirs)
{
	struct smp2p ours;

	if (our_item == 0 || !smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!smp2p_agreed && (theirs->version & 0xff) == (ours.version & 0xff)) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if (features != ours.version >> 8) {
			smem_poke(our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		smp2p_restart_acks = (features & SMP2P_RESTART_ACKS) != 0;
		smp2p_agreed = true;
	}
	if (smp2p_restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != smp2p_restart_acked) {
		smp2p_restart_acked = !smp2p_restart_acked;
		smem_poke(our_item + SMP2P_AT_FLAGS,
		    (ours.flags & ~SMP2P_RESTART_ACK) | (smp2p_restart_acked ? SMP2P_RESTART_ACK : 0));
		hakios_barrier();
		wr(ipcc_base + IPCC_SEND, cfg.ipcc_client << 16 | IPCC_SMP2P);
	}
}

/* ---- step 7: start SLPI ------------------------------------------------------------------------- */

static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, limit;
	uint32_t wait_seconds = 10, state = 0;
	int32_t result;
	bool have, ready = false, handed_over = false, fatal = false;

	if (!image_written) {
		return false;
	}
	PE_parse_boot_argn("slpi_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	need_ipcc();
	ring.client = cfg.ipcc_client;
	hakios_ipcc_listen(&ring);
	wr(ipcc_base + IPCC_ENABLE, cfg.ipcc_client << 16 | IPCC_SMP2P);
	wr(ipcc_base + IPCC_ENABLE, cfg.ipcc_client << 16 | IPCC_GLINK);
	lck_mtx_lock(&dsp_lock);
	if (!hakios_lpass_rails_vote(true)) {
		lck_mtx_unlock(&dsp_lock);
		tell("slpi: 7: failed to vote lcx/lmx\n");
		return false;
	}
	rails_asked = true;
	if (!hakios_adsp_mailbox_send("{class: image, res: load_state, name: slpi, val: on}")) {
		hakios_lpass_rails_vote(false);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		tell("slpi: 7: AOP mailbox send failed\n");
		return false;
	}
	result = slpi_scm("pas_auth_and_reset", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, cfg.pas, 0, 0, &answer);
	image_written = false;
	started = now_us();
	if (result != 0 || answer != 0) {
		tell("slpi: 7: AUTH_AND_RESET failed (%d, %#llx)\n", result, answer);
		hakios_adsp_mailbox_send("{class: image, res: load_state, name: slpi, val: off}");
		hakios_lpass_rails_vote(false);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			last = words;
			have = true;
			dsp_listen(&words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && !ready) {
				ready = true;
				tell("slpi: 7: READY after %llu ms (state %#x)\n", (now - started) / 1000, state);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				tell("slpi: 7: HANDOVER after %llu ms (releasing proxy rail vote)\n", (now - started) / 1000);
				lck_mtx_lock(&dsp_lock);
				if (rails_asked) {
					hakios_lpass_rails_vote(false);
					rails_asked = false;
				}
				lck_mtx_unlock(&dsp_lock);
			}
			/* (READY may come a look after HANDOVER: a DSP that had said only that was shut down, 4 starts in 189, and the SoC
			 * did not reach CX collapse until the next boot) */
			if (ready && handed_over) {
				break;
			}
			if (state & DSP_FATAL) {
				fatal = true;
				tell("slpi: 7: FATAL after %llu ms (state %#x)\n", (now - started) / 1000, state);
				show_crash_reason();
				break;
			}
		}
		sleep_ms(5);
	}
	if (!ready && !fatal) {
		tell("slpi: 7: timeout waiting for READY (state %#x, glink_db=%u smp2p_db=%u)\n",
		    state, ring.glink, ring.smp2p);
	}
	return ready && !fatal;
}

/* ---- GLINK over SMEM (minimal, clean, reuses glink_queue.h) ------------------------------------- */

#define MAX_INTENTS             64
enum { CH_QRTR = 0, CH_FASTRPC = 1, CH_COUNT = 2 };

struct slpi_pkt {
	struct slpi_pkt *next;
	uint32_t len;
	uint8_t data[];
};

struct slpi_chan {
	const char *name;
	uint16_t ours, theirs;
	bool asked, acked, open;
	struct {
		uint32_t id, size;
		bool in_use;
	} their_intents[MAX_INTENTS];
	uint32_t their_count, our_next_id, tx_pkts, rx_pkts, rx_bytes, done_cnt;
	struct {
		uint32_t size, count;
	} want[3];
	struct slpi_pkt *head, *tail;
};

static struct {
	uint32_t desc, ours, ours_size, theirs, theirs_size;
	bool up, agreed, broken;
	uint32_t features, trace, alloc_wait, ack_wait, ctrl_full;
	struct slpi_chan ch[CH_COUNT];
	char others[4][32];
	uint32_t others_n;
} gl = {
	.ch = {
		[CH_QRTR] = { .name = "IPCRTR", .ours = 1, .want = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
		[CH_FASTRPC] = { .name = "fastrpcglink-apps-dsp", .ours = 2, .want = { { 0x40, 16 }, { 0x200, 24 }, { 0x1000, 12 } } },
	},
};

static void
glink_ring(void)
{
	need_ipcc();
	wr(ipcc_base + IPCC_SEND, cfg.ipcc_client << 16 | IPCC_GLINK);
}

static void
glink_say(uint16_t cmd, uint16_t p1, uint32_t p2, const void *extra, uint32_t extra_len)
{
	struct glink_message m = { cmd, p1, p2 };
	uint32_t head = smem_word(gl.desc + GLINK_OUR_HEAD);
	uint32_t tail = smem_word(gl.desc + GLINK_OUR_TAIL);
	uint32_t need = ((uint32_t)sizeof(m) + extra_len + 7) & ~7u;
	uint32_t moved;

	if (glink_queue_room(head, tail, gl.ours_size) < need) {
		gl.ctrl_full++;
		return;
	}
	moved = glink_queue_put(smem + gl.ours, gl.ours_size, head, &m, sizeof(m), extra, extra_len);
	hakios_barrier();
	smem_poke(gl.desc + GLINK_OUR_HEAD, glink_queue_after(head, moved, gl.ours_size));
	hakios_barrier();
	glink_ring();
}

static struct slpi_chan *
ch_by_theirs(uint16_t id)
{
	for (unsigned i = 0; i < CH_COUNT; i++) {
		if (gl.ch[i].theirs == id && gl.ch[i].theirs != 0) {
			return &gl.ch[i];
		}
	}
	return NULL;
}

static struct slpi_chan *
ch_by_ours(uint16_t id)
{
	for (unsigned i = 0; i < CH_COUNT; i++) {
		if (gl.ch[i].ours == id) {
			return &gl.ch[i];
		}
	}
	return NULL;
}

static void
ch_offer_intents(struct slpi_chan *c)
{
	uint32_t words[2 * 16];
	uint32_t n = 0;

	for (unsigned g = 0; g < 3; g++) {
		for (unsigned k = 0; k < c->want[g].count && n < 16; k++) {
			words[2 * n] = c->want[g].size;
			words[2 * n + 1] = ++c->our_next_id;
			n++;
		}
		if (n > 0) {
			glink_say(GLINK_INTENT, c->ours, n, words, n * 8);
			n = 0;
		}
	}
}

static void
glink_pump_rx(bool link_worker)
{
	for (unsigned iter = 0; iter < 64 && gl.up; iter++) {
		uint32_t head = smem_word(gl.desc + GLINK_THEIR_HEAD);
		uint32_t tail = smem_word(gl.desc + GLINK_THEIR_TAIL);
		uint32_t unread = glink_queue_unread(head, tail, gl.theirs_size);
		struct glink_message m;
		uint32_t piece = 0;
		uint64_t whole;

		if (unread < sizeof(m)) {
			break;
		}
		hakios_barrier(); /* read the published head before the message */
		glink_queue_peek(smem + gl.theirs, gl.theirs_size, tail, 0, &m, sizeof(m));
		if (m.command == GLINK_DATA || m.command == GLINK_DATA_MORE) {
			if (unread < 16) {
				break;
			}
			glink_queue_peek(smem + gl.theirs, gl.theirs_size, tail, 8, &piece, 4);
		}
		whole = glink_message_length(&m, piece);
		if (whole > unread) {
			break;
		}
		switch (m.command) {
		case GLINK_VERSION:
			glink_say(GLINK_VERSION_ACK, m.param1, m.param2 & gl.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			gl.agreed = true;
			for (unsigned i = 0; i < CH_COUNT; i++) {
				struct slpi_chan *c = &gl.ch[i];
				char name[32] = "";
				uint32_t len = (uint32_t)strlen(c->name) + 1;

				if (!c->asked) {
					strlcpy(name, c->name, sizeof(name));
					glink_say(GLINK_OPEN, c->ours, len, name, (len + 7) & ~7u);
					c->asked = true;
				}
			}
			break;
		case GLINK_OPEN: {
			char name[33] = "";
			uint32_t nlen = m.param2 < 32 ? m.param2 : 32;
			bool matched = false;

			glink_queue_peek(smem + gl.theirs, gl.theirs_size, tail, 8, name, nlen);
			name[nlen] = 0;
			for (unsigned i = 0; i < CH_COUNT; i++) {
				struct slpi_chan *c = &gl.ch[i];

				if (strcmp(name, c->name) == 0) {
					c->theirs = m.param1;
					glink_say(GLINK_OPEN_ACK, m.param1, 0, NULL, 0);
					if (c->acked) {
						c->open = true;
						ch_offer_intents(c);
					}
					matched = true;
					break;
				}
			}
			if (!matched && gl.others_n < 4) {
				printable(gl.others[gl.others_n++], sizeof(gl.others[0]), name, nlen);
			}
			break;
		}
		case GLINK_OPEN_ACK: {
			struct slpi_chan *c = ch_by_ours(m.param1);

			if (c != NULL) {
				c->acked = true;
				if (c->theirs != 0) {
					c->open = true;
					ch_offer_intents(c);
				}
			}
			break;
		}
		case GLINK_INTENT: {
			struct slpi_chan *c = ch_by_theirs(m.param1);

			if (c != NULL) {
				uint32_t added = 0;

				for (uint32_t k = 0; k < m.param2 && c->their_count < MAX_INTENTS; k++) {
					uint32_t pair[2];

					glink_queue_peek(smem + gl.theirs, gl.theirs_size, tail, 8 + 8 * k, pair, 8);
					c->their_intents[c->their_count].size = pair[0];
					c->their_intents[c->their_count].id = pair[1];
					c->their_intents[c->their_count].in_use = false;
					c->their_count++;
					added++;
				}
				if (c->their_count <= 4) {
					say("slpi: glink: \"%s\" got %u intents (total %u)\n", c->name, added, c->their_count);
				}
			}
			break;
		}
		case GLINK_DONE:
		case GLINK_DONE_REUSE: {
			struct slpi_chan *c = ch_by_theirs(m.param1);

			if (c != NULL) {
				c->done_cnt++;
				for (uint32_t i = 0; i < c->their_count; i++) {
					if (c->their_intents[i].in_use && c->their_intents[i].id == m.param2) {
						c->their_intents[i].in_use = false;
						if (m.command == GLINK_DONE) {
							/* DONE retires this intent. Reclaim its slot for the next grant. */
							c->their_count--;
							c->their_intents[i] = c->their_intents[c->their_count];
						}
						break;
					}
				}
			}
			break;
		}
		case GLINK_INTENT_REQUEST: {
			struct slpi_chan *c = ch_by_theirs(m.param1);

			if (c != NULL) {
				uint32_t pair[2] = { m.param2 ? m.param2 : 0x1000, ++c->our_next_id };

				glink_say(GLINK_INTENT, c->ours, 1, pair, 8);
				glink_say(GLINK_INTENT_REQUEST_ACK, c->ours, 1, NULL, 0);
			}
			break;
		}
		case GLINK_READ_NOTIFY:
			glink_ring();
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE: {
			struct slpi_chan *c = ch_by_theirs(m.param1);
			uint32_t iid = m.param2;

			if (c != NULL) {
				/* Reserve DONE_REUSE before consuming data. Only this mutex's
				 * holder writes the TX queue. Retry with the RX tail unchanged. */
				if (glink_queue_room(smem_word(gl.desc + GLINK_OUR_HEAD),
				    smem_word(gl.desc + GLINK_OUR_TAIL), gl.ours_size) < sizeof(m)) {
					gl.ack_wait++;
					return;
				}
				if (piece > 0 && piece <= 65536) {
					struct slpi_pkt *p = kalloc_data(sizeof(*p) + piece, Z_NOWAIT);

					if (p == NULL) {
						gl.alloc_wait++;
						if (!link_worker) {
							return;
						}
						p = kalloc_data(sizeof(*p) + piece, Z_WAITOK);
						if (p == NULL) {
							return;
						}
					}
					c->rx_pkts++;
					c->rx_bytes += piece;
					if (c->rx_pkts <= 4) {
						say("slpi: glink: \"%s\" rx #%u (%u bytes, iid %u)\n", c->name, c->rx_pkts, piece, iid);
					}
					p->next = NULL;
					p->len = piece;
					glink_queue_peek(smem + gl.theirs, gl.theirs_size, tail, 16, p->data, piece);
					if (c->tail != NULL) {
						c->tail->next = p;
					} else {
						c->head = p;
					}
					c->tail = p;
				}
				glink_say(GLINK_DONE_REUSE, c->ours, iid, NULL, 0);
			}
			break;
		}
		default:
			break;
		}
		smem_poke(gl.desc + GLINK_THEIR_TAIL, glink_queue_after(tail, (uint32_t)whole, gl.theirs_size));
		hakios_barrier();
	}
}

static int
glink_send(struct slpi_chan *c, const void *data, uint32_t len)
{
	uint32_t hdr[2] = { len, 0 };
	uint32_t iid = 0;
	int found = -1;
	bool asked = false;

	lck_mtx_lock(&glink_lock);
	for (unsigned waited = 0;; waited++) {
		glink_pump_rx(false);
		if (!gl.up || !c->open) {
			lck_mtx_unlock(&glink_lock);
			return ENOTCONN;
		}
		found = -1;
		for (uint32_t i = 0; i < c->their_count; i++) {
			if (!c->their_intents[i].in_use && c->their_intents[i].size >= len) {
				if (found < 0 || c->their_intents[i].size < c->their_intents[found].size) {
					found = (int)i;
				}
			}
		}
		if (found >= 0) {
			uint32_t head = smem_word(gl.desc + GLINK_OUR_HEAD);
			uint32_t tail = smem_word(gl.desc + GLINK_OUR_TAIL);
			uint32_t need = (16 + len + 7) & ~7u;

			if (glink_queue_room(head, tail, gl.ours_size) >= need) {
				break;
			}
		} else if (!asked) {
			glink_say(GLINK_INTENT_REQUEST, c->ours, len, NULL, 0);
			asked = true;
		}
		if (waited >= 5000) {
			uint32_t head = smem_word(gl.desc + GLINK_OUR_HEAD);
			uint32_t tail = smem_word(gl.desc + GLINK_OUR_TAIL);
			uint32_t free_n = 0, max_sz = 0;
			struct smp2p w;
			uint32_t st = dsp_words(&w) ? dsp_state(&w) : 0;

			for (uint32_t i = 0; i < c->their_count; i++) {
				if (!c->their_intents[i].in_use) {
					free_n++;
					if (c->their_intents[i].size > max_sz) {
						max_sz = c->their_intents[i].size;
					}
				}
			}
			tell("slpi: glink: \"%s\" tx timeout (len %u, int %u free %u max %u done %u h=%u t=%u slpi_state=%#x)\n",
			    c->name, len, c->their_count, free_n, max_sz, c->done_cnt, head, tail, st);
			if (st & DSP_FATAL) {
				show_crash_reason();
			}
			lck_mtx_unlock(&glink_lock);
			return found < 0 ? EAGAIN : ENOBUFS;
		}
		lck_mtx_unlock(&glink_lock);
		sleep_ms(1);
		lck_mtx_lock(&glink_lock);
	}
	c->their_intents[found].in_use = true;
	iid = c->their_intents[found].id;
	{
		struct glink_message m = { GLINK_DATA, c->ours, iid };
		uint32_t head = smem_word(gl.desc + GLINK_OUR_HEAD);
		uint32_t need = (16 + len + 7) & ~7u;

		glink_queue_put(smem + gl.ours, gl.ours_size, head, &m, sizeof(m), hdr, 8);
		glink_queue_put(smem + gl.ours, gl.ours_size, glink_queue_after(head, 16, gl.ours_size),
		    data, len, NULL, 0);
		hakios_barrier();
		smem_poke(gl.desc + GLINK_OUR_HEAD, glink_queue_after(head, need, gl.ours_size));
		hakios_barrier();
		glink_ring();
		c->tx_pkts++;
		if (c->tx_pkts <= 4) {
			say("slpi: glink: \"%s\" tx #%u (%u bytes, iid %u)\n", c->name, c->tx_pkts, len, iid);
		}
	}
	lck_mtx_unlock(&glink_lock);
	return 0;
}

/* ---- step 8: find GLINK queues ------------------------------------------------------------------ */

static bool
step_queues(void)
{
	uint32_t dsz = 0, osz = 0, tsz = 0;

	gl.desc = slpi_smem_item(ITEM_GLINK_DESC, &dsz);
	gl.ours = slpi_smem_item(ITEM_GLINK_OURS, &osz);
	gl.theirs = slpi_smem_item(ITEM_GLINK_THEIRS, &tsz);
	if (gl.desc == 0 || gl.ours == 0 || gl.theirs == 0 || !glink_queues_usable(osz, tsz)) {
		tell("slpi: 8: GLINK items invalid (desc=%#x ours=%#x/%u theirs=%#x/%u)\n",
		    gl.desc, gl.ours, osz, gl.theirs, tsz);
		return false;
	}
	gl.ours_size = osz;
	gl.theirs_size = tsz;
	say("slpi: 8: GLINK queues ready (ours %u B, theirs %u B)\n", osz, tsz);
	return true;
}

/* ---- QRTR + service locator (QMI service 64) ---------------------------------------------------- */

struct hakios_qrtr_port {
	uint32_t number;
	bool used;
	hakios_qrtr_receive_t rx;
	hakios_qrtr_server_t srv;
	void *ctx;
};

#define MAX_PORTS               8
#define MAX_SERVERS             64
static struct hakios_qrtr_port qports[MAX_PORTS];
static uint32_t qrtr_peer;
static bool qrtr_hello_seen;
static struct {
	bool used;
	uint32_t service, instance, node, port;
} qservers[MAX_SERVERS];

static struct {
	char service[48], domain[48];
	uint32_t instance;
} servreg_map[16];
static unsigned servreg_maps;
static struct hakios_qrtr_port *servreg_port;

static int
qrtr_tx_raw(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port, const void *data, uint32_t len)
{
	uint8_t buf[256];
	uint32_t aligned = (len + 3) & ~3u;
	uint8_t *out = buf;
	struct qrtr_header h = {
		.version = 1, .type = type,
		.from_node = QRTR_US, .from_port = from_port,
		.confirm = 0, .size = len,
		.to_node = to_node, .to_port = to_port,
	};
	int err;

	if (sizeof(h) + aligned > sizeof(buf)) {
		out = kalloc_data(sizeof(h) + aligned, Z_WAITOK | Z_ZERO);
		if (out == NULL) {
			return ENOMEM;
		}
	} else {
		bzero(buf, sizeof(h) + aligned);
	}
	memcpy(out, &h, sizeof(h));
	if (len != 0 && data != NULL) {
		memcpy(out + sizeof(h), data, len);
	}
	err = glink_send(&gl.ch[CH_QRTR], out, (uint32_t)sizeof(h) + aligned);
	if (out != buf) {
		kfree_data(out, sizeof(h) + aligned);
	}
	return err;
}

static struct hakios_qrtr_port *
slpi_qrtr_open(hakios_qrtr_receive_t rx, hakios_qrtr_server_t srv, void *ctx)
{
	struct hakios_qrtr_port *p = NULL;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned i = 0; i < MAX_PORTS; i++) {
		if (!qports[i].used) {
			p = &qports[i];
			p->used = true;
			p->number = 0x4000u + i;
			p->rx = rx;
			p->srv = srv;
			p->ctx = ctx;
			break;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	return p;
}

static int
slpi_qrtr_send(struct hakios_qrtr_port *p, uint32_t node, uint32_t port, const void *data, size_t len)
{
	if (p == NULL || !p->used) {
		return EINVAL;
	}
	return qrtr_tx_raw(QRTR_DATA, p->number, node, port, data, (uint32_t)len);
}

static int
slpi_qrtr_lookup(struct hakios_qrtr_port *p, uint32_t service, __unused uint32_t version, __unused uint32_t instance)
{
	if (p == NULL || !p->used) {
		return EINVAL;
	}
	for (unsigned i = 0; i < MAX_SERVERS; i++) {
		if (qservers[i].used && qservers[i].service == service && p->srv != NULL) {
			p->srv(p->ctx, true, service, qservers[i].instance & 0xff, qservers[i].instance >> 8,
			    qservers[i].node, qservers[i].port);
		}
	}
	return 0;
}

static void
slpi_qrtr_close(struct hakios_qrtr_port *p)
{
	if (p == NULL) {
		return;
	}
	lck_mtx_lock(&qrtr_lock);
	p->used = false;
	p->rx = NULL;
	p->srv = NULL;
	lck_mtx_unlock(&qrtr_lock);
}

static const struct hakios_qrtr_ops slpi_qrtr_ops = {
	.open = slpi_qrtr_open,
	.send = slpi_qrtr_send,
	.lookup = slpi_qrtr_lookup,
	.close = slpi_qrtr_close,
};

static const char *
jsn_str(const char *from, const char *end, const char *key, char *out, size_t out_size)
{
	char q[48];
	const char *at;

	snprintf(q, sizeof(q), "\"%s\"", key);
	at = strnstr(from, q, (size_t)(end - from));
	if (at == NULL) {
		return NULL;
	}
	at += strlen(q);
	while (at < end && (*at == ':' || *at == ' ' || *at == '\t' || *at == '\n' || *at == '\r')) {
		at++;
	}
	if (at >= end) {
		return NULL;
	}
	if (*at == '"') {
		const char *cl = at + 1;
		while (cl < end && *cl != '"') {
			cl++;
		}
		if (cl >= end) {
			return NULL;
		}
		snprintf(out, out_size, "%.*s", (int)(cl - at - 1), at + 1);
		return cl + 1;
	}
	{
		const char *cl = at;
		while (cl < end && ((*cl >= '0' && *cl <= '9') || *cl == '-')) {
			cl++;
		}
		snprintf(out, out_size, "%.*s", (int)(cl - at), at);
		return cl;
	}
}

static void
servreg_load(void)
{
	static const char *const files[] = { "slpir.jsn", "slpius.jsn" };

	servreg_maps = 0;
	for (unsigned f = 0; f < 2; f++) {
		char soc[24], domain[24], sub[24], inst[16], prov[24], svc[24], full[48];
		uint64_t size = 0;
		uint8_t *data = modem_fat_file(files[f], &size);
		const char *text, *end, *at;

		if (data == NULL) {
			tell("slpi: 10: servreg: %s not found\n", files[f]);
			continue;
		}
		text = (const char *)data;
		end = text + size;
		if (jsn_str(text, end, "soc", soc, sizeof(soc)) &&
		    jsn_str(text, end, "domain", domain, sizeof(domain)) &&
		    jsn_str(text, end, "subdomain", sub, sizeof(sub)) &&
		    jsn_str(text, end, "qmi_instance_id", inst, sizeof(inst))) {
			snprintf(full, sizeof(full), "%s/%s/%s", soc, domain, sub);
			at = text;
			while (servreg_maps < 16 &&
			    (at = jsn_str(at, end, "provider", prov, sizeof(prov))) != NULL &&
			    jsn_str(at, end, "service", svc, sizeof(svc)) != NULL) {
				snprintf(servreg_map[servreg_maps].service, sizeof(servreg_map[0].service), "%s/%s", prov, svc);
				strlcpy(servreg_map[servreg_maps].domain, full, sizeof(servreg_map[0].domain));
				servreg_map[servreg_maps].instance = (uint32_t)strtoul(inst, NULL, 10);
				servreg_maps++;
			}
		}
		kfree_data(data, size);
	}
	tell("slpi: 10: servreg loaded %u entries from slpir.jsn / slpius.jsn\n", servreg_maps);
}

static void
servreg_rx(__unused void *ctx, uint32_t node, uint32_t port, const void *data, size_t len)
{
	const uint8_t *m = data;
	uint8_t ans[512];
	uint16_t msg, tlen = 0;
	unsigned at = 14, found = 0;
	char wanted[64] = "";

	if (len < 7 || m[0] != QMI_REQUEST) {
		return;
	}
	msg = (uint16_t)(m[3] | m[4] << 8);
	bzero(ans, sizeof(ans));
	ans[0] = QMI_RESPONSE;
	ans[1] = m[1];
	ans[2] = m[2];
	ans[3] = m[3];
	ans[4] = m[4];
	ans[7] = 0x02;
	ans[8] = 4;
	if (msg == SERVREG_PFR) {
		ans[5] = 7;
		slpi_qrtr_send(servreg_port, node, port, ans, 14);
		return;
	}
	if (msg != SERVREG_GET_DOMAIN_LIST) {
		ans[10] = 1;
		ans[12] = 0x26;
		ans[5] = 7;
		slpi_qrtr_send(servreg_port, node, port, ans, 14);
		return;
	}
	for (unsigned off = 7; off + 3 <= len;) {
		uint8_t t = m[off];
		uint16_t sz = (uint16_t)(m[off + 1] | m[off + 2] << 8);
		if (off + 3 + sz > len) {
			break;
		}
		if (t == 0x01 && sz > 0 && sz < sizeof(wanted)) {
			memcpy(wanted, m + off + 3, sz);
			wanted[sz] = 0;
		}
		off += 3 + sz;
	}
	/* TLV 0x10: total domains, TLV 0x11: db_rev, TLV 0x12: domain list */
	for (unsigned i = 0; i < servreg_maps; i++) {
		if (strcmp(servreg_map[i].service, wanted) == 0) {
			found++;
		}
	}
	if (found == 0) {
		ans[10] = 1;
		ans[12] = 0x30;
		ans[5] = 7;
		slpi_qrtr_send(servreg_port, node, port, ans, 14);
		return;
	}
	ans[at++] = 0x10; ans[at++] = 2; ans[at++] = 0;
	ans[at++] = (uint8_t)found; ans[at++] = 0;
	ans[at++] = 0x11; ans[at++] = 4; ans[at++] = 0;
	ans[at++] = 1; ans[at++] = 0; ans[at++] = 0; ans[at++] = 0;
	unsigned list_at = at;
	ans[at++] = 0x12; ans[at++] = 0; ans[at++] = 0;
	ans[at++] = (uint8_t)found;
	for (unsigned i = 0; i < servreg_maps; i++) {
		uint8_t dlen;
		if (strcmp(servreg_map[i].service, wanted) != 0) {
			continue;
		}
		dlen = (uint8_t)strlen(servreg_map[i].domain);
		if (at + 1 + dlen + 4 + 1 + 2 > sizeof(ans)) {
			break;
		}
		ans[at++] = dlen;
		memcpy(ans + at, servreg_map[i].domain, dlen);
		at += dlen;
		ans[at++] = (uint8_t)(servreg_map[i].instance);
		ans[at++] = (uint8_t)(servreg_map[i].instance >> 8);
		ans[at++] = (uint8_t)(servreg_map[i].instance >> 16);
		ans[at++] = (uint8_t)(servreg_map[i].instance >> 24);
		ans[at++] = 0;          /* service_data_valid = false */
		ans[at++] = 0; ans[at++] = 0;
	}
	tlen = (uint16_t)(at - list_at - 3);
	ans[list_at + 1] = (uint8_t)tlen;
	ans[list_at + 2] = (uint8_t)(tlen >> 8);
	ans[5] = (uint8_t)(at - 7);
	ans[6] = (uint8_t)((at - 7) >> 8);
	say("slpi: 10: servreg answered \"%s\" (%u domain(s))\n", wanted, found);
	slpi_qrtr_send(servreg_port, node, port, ans, at);
}

static void
qrtr_publish_servreg(void)
{
	struct qrtr_control c;

	if (servreg_port == NULL) {
		servreg_port = slpi_qrtr_open(servreg_rx, NULL, NULL);
	}
	if (servreg_port == NULL) {
		return;
	}
	bzero(&c, sizeof(c));
	c.command = QRTR_NEW_SERVER;
	c.words[0] = SERVREG_SERVICE;
	c.words[1] = SERVREG_INSTANCE;
	c.words[2] = QRTR_US;
	c.words[3] = servreg_port->number;
	qrtr_tx_raw(QRTR_NEW_SERVER, QRTR_CONTROL, qrtr_peer, QRTR_CONTROL, &c, sizeof(c));
}

static uint32_t qrtr_rx_logged;

static void
qrtr_rx(const uint8_t *data, uint32_t len)
{
	struct qrtr_header h;
	uint32_t at = 0;
	enum qrtr_frame_result fr = qrtr_frame(data, len, &h, &at);

	if (fr != QRTR_FRAME_OK) {
		if (qrtr_rx_logged++ < 16) {
			tell("slpi: qrtr: bad frame (%d, len %u, byte0 %#x)\n", (int)fr, len, len ? data[0] : 0);
		}
		return;
	}
	if (qrtr_rx_logged++ < 16) {
		say("slpi: qrtr: rx type=%u from=%u:%#x to=%u:%#x size=%u\n",
		    h.type, h.from_node, h.from_port, h.to_node, h.to_port, h.size);
	}
	if (h.type == QRTR_RESUME_TX) {
		return;
	}
	if (h.confirm) {
		struct qrtr_control resume = { .command = QRTR_RESUME_TX, .words = { h.to_node, h.to_port } };

		qrtr_tx_raw(QRTR_RESUME_TX, h.to_port, h.from_node, h.from_port, &resume, sizeof(resume));
	}
	if (h.type == QRTR_HELLO) {
		struct qrtr_control c = { .command = QRTR_HELLO };

		qrtr_peer = h.from_node;
		if (!qrtr_hello_seen) {
			qrtr_hello_seen = true;
			qrtr_tx_raw(QRTR_HELLO, QRTR_CONTROL, qrtr_peer, QRTR_CONTROL, &c, sizeof(c));
			qrtr_publish_servreg();
		}
		return;
	}
	if (h.type == QRTR_NEW_LOOKUP && h.size >= 12) {
		struct qrtr_control c = { 0 };

		memcpy(&c, data + at, h.size < sizeof(c) ? h.size : sizeof(c));
		tell("slpi: qrtr: lookup svc=%u inst=%#x\n", c.words[0], c.words[1]);
		if (c.words[0] == SERVREG_SERVICE && servreg_port != NULL) {
			qrtr_publish_servreg();
		}
		return;
	}
	if (h.type == QRTR_BYE || (h.type == QRTR_DEL_SERVER && h.size >= 20)) {
		struct qrtr_control c = { 0 };

		if (h.type == QRTR_DEL_SERVER) {
			memcpy(&c, data + at, 20);
		} else {
			qrtr_hello_seen = false;
		}
		for (unsigned i = 0; i < MAX_SERVERS; i++) {
			lck_mtx_lock(&qrtr_lock);
			__typeof__(qservers[0]) old = qservers[i];
			bool drop = old.used && (h.type == QRTR_BYE ? old.node == h.from_node :
			    old.service == c.words[0] && old.instance == c.words[1] &&
			    old.node == c.words[2] && old.port == c.words[3]);
			if (drop) {
				qservers[i].used = false;
			}
			lck_mtx_unlock(&qrtr_lock);
			if (drop) {
				for (unsigned j = 0; j < MAX_PORTS; j++) {
					if (qports[j].used && qports[j].srv != NULL) {
						qports[j].srv(qports[j].ctx, false, old.service, old.instance & 0xff,
						    old.instance >> 8, old.node, old.port);
					}
				}
			}
		}
		return;
	}
	if (h.type == QRTR_NEW_SERVER && h.size >= 20) {
		struct qrtr_control c;
		memcpy(&c, data + at, 20);
		if (c.words[2] == 0 && c.words[3] == 0) {
			return;
		}
		lck_mtx_lock(&qrtr_lock);
		for (unsigned i = 0; i < MAX_SERVERS; i++) {
			if (qservers[i].used && qservers[i].service == c.words[0] &&
			    qservers[i].node == c.words[2] && qservers[i].port == c.words[3]) {
				lck_mtx_unlock(&qrtr_lock);
				return;
			}
		}
		for (unsigned i = 0; i < MAX_SERVERS; i++) {
			if (!qservers[i].used) {
				qservers[i].used = true;
				qservers[i].service = c.words[0];
				qservers[i].instance = c.words[1];
				qservers[i].node = c.words[2];
				qservers[i].port = c.words[3];
				break;
			}
		}
		lck_mtx_unlock(&qrtr_lock);
		tell("slpi: qrtr: service %u (inst %#x) at node %u port %u\n",
		    c.words[0], c.words[1], c.words[2], c.words[3]);
		for (unsigned i = 0; i < MAX_PORTS; i++) {
			if (qports[i].used && qports[i].srv != NULL) {
				qports[i].srv(qports[i].ctx, true, c.words[0], c.words[1] & 0xff,
				    c.words[1] >> 8, c.words[2], c.words[3]);
			}
		}
		return;
	}
	if (h.type == QRTR_DATA) {
		for (unsigned i = 0; i < MAX_PORTS; i++) {
			if (qports[i].used && qports[i].number == h.to_port && qports[i].rx != NULL) {
				qports[i].rx(qports[i].ctx, h.from_node, h.from_port, data + at, h.size);
				break;
			}
		}
	}
}

/* ---- link thread -------------------------------------------------------------------------------- */

static volatile bool link_wanted, link_runs;

static int
sysctl_slpi_status SYSCTL_HANDLER_ARGS
{
	char line[384];
	struct smp2p words;
	struct slpi_chan *c = &gl.ch[CH_QRTR];

#pragma unused(oidp, arg1, arg2)
	bool live = dsp_started && our_item != 0;
	uint32_t state = live && dsp_words(&words) ? dsp_state(&words) : 0;
	uint32_t awake = live ? smem_word(our_item + SMP2P_AT_VALUE(1)) : 0;
	lck_mtx_lock(&glink_lock);
	snprintf(line, sizeof(line), "started=%u state=%#x sleepstate=%#x link=%u open=%u tx=%u done=%u rx=%u "
	    "intents=%u fastrpc_rx=%u glink_bells=%u smp2p_bells=%u "
	    "frpc_tx=%u frpc_done=%u alloc_wait=%u ack_wait=%u ctrl_full=%u",
	    dsp_started, state, awake, link_runs, c->open, c->tx_pkts, c->done_cnt, c->rx_pkts,
	    c->their_count, gl.ch[CH_FASTRPC].rx_pkts, ring.glink, ring.smp2p,
	    gl.ch[CH_FASTRPC].tx_pkts, gl.ch[CH_FASTRPC].done_cnt, gl.alloc_wait, gl.ack_wait, gl.ctrl_full);
	lck_mtx_unlock(&glink_lock);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, slpi_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_slpi_status, "A", "SLPI SMP2P and GLINK state");

static void
link_thread(__unused void *param, __unused wait_result_t wr)
{
	bool left = false;

	while (link_wanted) {
		bool rung = hakios_ipcc_wait(&ring, left ? 1 : 0), busy = false;

		doorbells();
		lck_mtx_lock(&glink_lock);
		glink_pump_rx(true);
		/* (what is not read yet, no room for its answer or more than one look takes: read soon, without a ring) */
		left = gl.up && glink_queue_unread(smem_word(gl.desc + GLINK_THEIR_HEAD), smem_word(gl.desc + GLINK_THEIR_TAIL),
		    gl.theirs_size) != 0;
		lck_mtx_unlock(&glink_lock);
		for (unsigned c = 0; c < CH_COUNT; c++) {
			for (;;) {
				struct slpi_pkt *p;

				lck_mtx_lock(&glink_lock);
				p = gl.ch[c].head;
				if (p != NULL) {
					gl.ch[c].head = p->next;
					if (gl.ch[c].head == NULL) {
						gl.ch[c].tail = NULL;
					}
				}
				lck_mtx_unlock(&glink_lock);
				if (p == NULL) {
					break;
				}
				busy = true;
				if (c == CH_QRTR) {
					qrtr_rx(p->data, p->len);
				} else if (c == CH_FASTRPC) {
					hakios_fastrpc_input(p->data, p->len);
				}
				kfree_data(p, sizeof(*p) + p->len);
			}
		}
		ring.net_found += !rung && busy;
	}
	link_runs = false;
	thread_terminate(current_thread());
}

static void
link_stop(void)
{
	if (!link_runs) {
		return;
	}
	link_wanted = false;
	hakios_ipcc_kick(&ring);
	for (unsigned ms = 0; ms < 2000 && link_runs; ms++) {
		sleep_ms(1);
	}
	lck_mtx_lock(&glink_lock);
	gl.up = false;
	for (unsigned c = 0; c < CH_COUNT; c++) {
		gl.ch[c].open = false;
		while (gl.ch[c].head != NULL) {
			struct slpi_pkt *p = gl.ch[c].head;
			gl.ch[c].head = p->next;
			kfree_data(p, sizeof(*p) + p->len);
		}
		gl.ch[c].tail = NULL;
	}
	lck_mtx_unlock(&glink_lock);
}

static bool
step_link(void)
{
	thread_t th;

	if (!dsp_started || gl.desc == 0 || link_runs) {
		return false;
	}
	lck_mtx_lock(&glink_lock);
	gl.features = GLINK_INTENT_REUSE;
	gl.agreed = gl.broken = false;
	gl.others_n = 0;
	for (unsigned c = 0; c < CH_COUNT; c++) {
		gl.ch[c].asked = gl.ch[c].acked = gl.ch[c].open = false;
		gl.ch[c].theirs = 0;
		gl.ch[c].their_count = 0;
		gl.ch[c].tx_pkts = gl.ch[c].rx_pkts = gl.ch[c].rx_bytes = 0;
	}
	servreg_load();
	gl.up = true;
	glink_say(GLINK_VERSION, GLINK_VERSION_1, gl.features, NULL, 0);
	lck_mtx_unlock(&glink_lock);
	link_wanted = link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &th) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		return false;
	}
	thread_deallocate(th);
	for (unsigned ms = 0; ms < 5000 && !gl.ch[CH_QRTR].open; ms++) {
		sleep_ms(1);
	}
	tell("slpi: 9: GLINK agreed=%d IPCRTR=%s fastrpc=%s others=%s,%s\n",
	    gl.agreed, gl.ch[CH_QRTR].open ? "OPEN" : "closed",
	    gl.ch[CH_FASTRPC].open ? "OPEN" : "closed", gl.others[0], gl.others[1]);
	return gl.ch[CH_QRTR].open;
}

static bool
step_qrtr(void)
{
	struct qrtr_control hello = { .command = QRTR_HELLO };

	if (!qrtr_hello_seen) {
		qrtr_tx_raw(QRTR_HELLO, QRTR_CONTROL, 0xffffffffu, QRTR_CONTROL, &hello, sizeof(hello));
	}
	for (unsigned ms = 0; ms < 3000; ms += 50) {
		sleep_ms(50);
	}
	tell("slpi: 10: QRTR hello=%s peer=%u rx_logged=%u\n", qrtr_hello_seen ? "yes" : "no", qrtr_peer, qrtr_rx_logged);
	return qrtr_hello_seen;
}

static bool
slpi_frpc_open(void)
{
	return gl.up && gl.ch[CH_FASTRPC].open;
}

static int
slpi_frpc_send(const void *msg, uint32_t len)
{
	return glink_send(&gl.ch[CH_FASTRPC], msg, len);
}

static struct hakios_fastrpc_ops slpi_frpc_ops = {
	.open = slpi_frpc_open,
	.send = slpi_frpc_send,
	.lib_path = "/usr/lib/qcom/slpi/",
};

static bool
step_sensors(void)
{
	slpi_frpc_ops.stream = cfg.fastrpc_stream;
	slpi_frpc_ops.stream_bits = (uint64_t)(cfg.fastrpc_stream & 0xfu) << 32;
	slpi_frpc_ops.iova_base = cfg.fastrpc_iova;
	hakios_fastrpc_dsp_up_ops(&slpi_frpc_ops, true);
	hakios_ssc_dsp_up_ex(&slpi_qrtr_ops, true);
	tell("slpi: 11: FastRPC (stream %#x, iova %#llx) and SSC started\n",
	    slpi_frpc_ops.stream, slpi_frpc_ops.iova_base);
	return true;
}

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_wait_adsp, step_header, step_image,
	step_our_item, step_start, step_queues, step_link, step_qrtr, step_sensors,
};

static void
run_steps(void)
{
	uint32_t done = 0;

	for (step = 1; step <= last_step; step++) {
		if (!steps[step - 1]()) {
			tell("slpi: step %u FAILED (%s)\n", step, last_write);
			break;
		}
		done = step;
	}
	step = done;
	if (dsp_started && !(keep && done == last_step)) {
		dsp_shutdown("steps over");
	}
}

static void
slpi_thread(__unused void *param, __unused wait_result_t wr)
{
	run_steps();
	thread_terminate(current_thread());
}

void
hakios_slpi_stop(void)
{
	hakios_ssc_dsp_down();
	hakios_fastrpc_dsp_down();
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		dsp_shutdown("system stopping");
	}
	lck_mtx_unlock(&dsp_lock);
}

void
hakios_slpi_quiesce(void)
{
	if (!dsp_started) {
		return;
	}
	leaving = true;
	dsp_shutdown("panic");
}

void
hakios_slpi_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on = 0;
	thread_t th;

	PE_parse_boot_argn("slpi_step", &last_step, sizeof(last_step));
	if (last_step == 0 && (!PE_parse_boot_argn("slpi", &on, sizeof(on)) || on == 0)) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_SENSORS_SLPI) || board->slpi.memory == 0 || board->slpi.memory_size == 0) {
		tell("slpi: board has no sensors-slpi\n");
		return;
	}
	cfg.memory = board->slpi.memory;
	cfg.memory_size = board->slpi.memory_size;
	cfg.pas = board->slpi.pas ? board->slpi.pas : 12;
	cfg.pid = board->slpi.pid ? board->slpi.pid : 3;
	cfg.ipcc_client = board->slpi.ipcc_client ? board->slpi.ipcc_client : 4;
	cfg.smp2p_in = board->slpi.smp2p_in ? board->slpi.smp2p_in : 481;
	cfg.smp2p_out = board->slpi.smp2p_out ? board->slpi.smp2p_out : 430;
	cfg.crash_item = board->slpi.crash_item ? board->slpi.crash_item : 424;
	cfg.fastrpc_stream = board->slpi.fastrpc_stream ? board->slpi.fastrpc_stream : 0x541;
	cfg.fastrpc_iova = board->slpi.fastrpc_iova ? board->slpi.fastrpc_iova : 0x80000000u;
	cfg.smem_phys = board->ipc.smem;
	cfg.smem_size = board->ipc.smem_size;
	cfg.smem_lock_phys = board->ipc.smem_lock;
	cfg.ipcc_phys = board->ipc.ipcc;
	if (last_step == 0) {
		last_step = STEPS;
		keep = true;
		quiet = !option("slpi_loud");
		if (kernel_thread_start(slpi_thread, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
			tell("slpi: starting SLPI beside system (slpi=1)\n");
		}
		return;
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	keep = option("slpi_keep");
	run_steps();
}
