/*
 * The doorbells of the chip's other processors (drivers/board/ipcc.c), run as a host program: the kernel's interfaces are
 * workbench/fakekernel, the block (IPCC) and its level interrupt a model: every ring is kept and named one at a time
 * until it is cleared, and the line is up while one is left.
 *
 *   ipcc_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#define IPCC_AT         0x00408000u
#define INTID           261u

static uint32_t pending[128];
static unsigned pending_count, handled, attaches, detaches, masks;
static bool stuck;              /* the line is up with no ring behind it */
static void (*handler)(void *, uint32_t);
static pthread_mutex_t block = PTHREAD_MUTEX_INITIALIZER;

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t value;

	pthread_mutex_lock(&block);
	value = address == IPCC_AT + 0x10 && pending_count != 0 ? pending[0] : 0xffffffffu;
	pthread_mutex_unlock(&block);
	return value;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	pthread_mutex_lock(&block);
	for (unsigned i = 0; address == IPCC_AT + 0x1c && i < pending_count; i++) {
		if (pending[i] == value) {
			memmove(&pending[i], &pending[i + 1], (pending_count - i - 1) * sizeof(pending[0]));
			pending_count--;
			break;
		}
	}
	pthread_mutex_unlock(&block);
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*call)(void *, uint32_t), void *context __unused)
{
	attaches += intid == INTID && !edge;
	handler = call;
	return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid) { masks += intid == INTID; stuck = false; }
void gic_v3_spi_detach(uint32_t intid) { detaches += intid == INTID; handler = NULL; }

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/ipcc.c"
#undef printf

static struct hakios_board made;
const struct hakios_board *hakios_board(void) { return &made; }

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static struct hakios_ipcc_ring audio = { .name = "audio", .client = 3 }, modem = { .name = "modem", .client = 2 };

static void
phone(void)
{
	made.ipc.ipcc = IPCC_AT;
	made.adsp.interrupt = INTID;
}

/* the line is up: the processor takes the interrupt until it is not */
static void
line(void)
{
	for (unsigned n = 0; handler != NULL && (pending_count != 0 || stuck) && n < 20000; n++) {
		handled++;
		handler(NULL, INTID);
	}
}

static void
ring_from(uint32_t client, uint32_t signal)
{
	pthread_mutex_lock(&block);
	pending[pending_count++] = client << 16 | signal;
	pthread_mutex_unlock(&block);
}

static uint64_t
ms_since(uint64_t then)
{
	return (mach_absolute_time() - then) / NSEC_PER_MSEC;
}

struct waiter {
	struct hakios_ipcc_ring *ring;
	pthread_t thread;
	uint32_t retry;
	uint64_t ended;
	bool rung;
};

static void *
waits(void *parameter)
{
	struct waiter *w = parameter;

	w->rung = hakios_ipcc_wait(w->ring, w->retry);
	w->ended = mach_absolute_time();
	return NULL;
}

/* a ring wakes the thread of the processor it is from, and no other */
static void
a_ring_wakes_its_own(void)
{
	struct waiter a = { .ring = &audio }, m = { .ring = &modem };
	uint64_t then;

	hakios_ipcc_listen(&audio);
	hakios_ipcc_listen(&modem);
	hakios_ipcc_listen(&modem);     /* (twice is once) */
	CHECK(attaches == 1 && hakios_ipcc_taken() && hakios_ipcc_intid() == INTID, "%u attached", attaches);
	pthread_create(&a.thread, NULL, waits, &a);
	pthread_create(&m.thread, NULL, waits, &m);
	usleep(20000);
	then = mach_absolute_time();
	ring_from(2, 0);
	line();
	pthread_join(m.thread, NULL);
	CHECK(m.ended - then < 40 * NSEC_PER_MSEC, "woken by the net, %llu ms after the ring",
	    (unsigned long long)((m.ended - then) / NSEC_PER_MSEC));
	CHECK(m.rung && modem.glink == 1 && modem.smp2p == 0 && modem.by_ring == 1, "the modem's: %u %u", modem.glink, modem.smp2p);
	pthread_join(a.thread, NULL);
	CHECK(!a.rung && audio.glink == 0 && audio.by_ring == 0 && audio.by_net == 1, "the audio DSP's was woken");
	CHECK(pending_count == 0, "%u rings left", pending_count);
}

/* one that comes between two waits ends the next at once, and only that */
static void
a_ring_before_the_wait_is_kept(void)
{
	uint64_t then;

	hakios_ipcc_listen(&audio);
	ring_from(3, 2);
	ring_from(3, 0);
	line();
	then = mach_absolute_time();
	CHECK(hakios_ipcc_wait(&audio, 0) && ms_since(then) < 50, "%llu ms", (unsigned long long)ms_since(then));
	CHECK(audio.glink == 1 && audio.smp2p == 1, "%u %u", audio.glink, audio.smp2p);
	CHECK(!hakios_ipcc_wait(&audio, 0) && audio.by_net == 1, "a second wait for the same rings");
}

/* the always-on processor's, or a processor's whose driver does not run: cleared, or the line stays up */
static void
nobodys_ring_is_cleared(void)
{
	hakios_ipcc_listen(&audio);
	ring_from(0, 0);
	ring_from(4, 0);
	ring_from(3, 0);
	line();
	CHECK(pending_count == 0 && handled == 1, "%u left after %u interrupts", pending_count, handled);
	CHECK(doors.unclaimed == 2 && audio.glink == 1, "%u of nobody's, %u of the audio DSP's", doors.unclaimed, audio.glink);
}

/* more than one interrupt hears: the line is still up, and the next hears the rest */
static void
many_rings_are_all_heard(void)
{
	hakios_ipcc_listen(&audio);
	for (unsigned i = 0; i < 100; i++) {
		ring_from(3, 0);
	}
	line();
	CHECK(audio.glink == 100 && pending_count == 0 && handled == 4, "%u heard in %u interrupts", audio.glink, handled);
}

/* without a ring: the net, or sooner for a driver with something left; a kick ends a wait as a ring does */
static void
a_wait_ends_without_a_ring(void)
{
	struct waiter w = { .ring = &audio };
	uint64_t then = mach_absolute_time(), took;

	hakios_ipcc_listen(&audio);
	CHECK(!hakios_ipcc_wait(&audio, 0), "a ring?");
	took = ms_since(then);
	CHECK(took >= 95 && audio.by_net == 1, "the net after %llu ms", (unsigned long long)took);
	then = mach_absolute_time();
	CHECK(!hakios_ipcc_wait(&audio, 1) && ms_since(then) < 60, "%llu ms", (unsigned long long)ms_since(then));
	CHECK(audio.by_net == 1, "a wait the driver asked to be short is not the net's");
	pthread_create(&w.thread, NULL, waits, &w);
	usleep(10000);
	hakios_ipcc_kick(&audio);
	pthread_join(w.thread, NULL);
	CHECK(w.rung, "not ended by the kick");
}

static void
the_line_is_given_back_with_the_last(void)
{
	hakios_ipcc_listen(&audio);
	hakios_ipcc_listen(&modem);
	hakios_ipcc_unlisten(&modem);
	CHECK(detaches == 0 && hakios_ipcc_taken(), "given back while the audio DSP is listened to");
	ring_from(2, 0);
	line();
	CHECK(modem.glink == 0 && pending_count == 0, "a ring of one no longer listened to");
	hakios_ipcc_unlisten(&audio);
	CHECK(detaches == 1 && !hakios_ipcc_taken() && hakios_ipcc_intid() == 0, "%u given back", detaches);
	hakios_ipcc_listen(&audio);
	CHECK(attaches == 2 && hakios_ipcc_taken() && audio.glink == 0, "not taken again");
}

/* a line that is up with no ring behind it is given up, and whoever waits looks for itself */
static void
a_stuck_line_is_given_up(void)
{
	uint64_t then;

	hakios_ipcc_listen(&audio);
	stuck = true;
	line();
	CHECK(masks == 1 && handled <= IDLE_STORM + 1 && !hakios_ipcc_taken(), "%u interrupts, masked %u times", handled, masks);
	then = mach_absolute_time();
	CHECK(hakios_ipcc_wait(&audio, 0) && ms_since(then) < 50, "%llu ms", (unsigned long long)ms_since(then));
	hakios_ipcc_unlisten(&audio);
	hakios_ipcc_listen(&audio);
	CHECK(attaches == 1 && !hakios_ipcc_taken(), "taken again in the same boot");
}

/* ... but a second of ordinary work with an empty interrupt now and then is no such thing */
static void
an_empty_interrupt_is_no_storm(void)
{
	hakios_ipcc_listen(&audio);
	for (unsigned i = 0; i < 1000; i++) {
		handler(NULL, INTID);
		ring_from(3, 0);
		line();
	}
	CHECK(hakios_ipcc_taken() && audio.glink == 1000 && doors.idle == 1000, "%u heard, %u empty", audio.glink, doors.idle);
}

static void
not_taken(void)
{
	uint64_t then = mach_absolute_time();

	hakios_ipcc_listen(&audio);
	CHECK(attaches == 0 && !hakios_ipcc_taken() && hakios_ipcc_intid() == 0, "taken");
	CHECK(hakios_ipcc_wait(&audio, 0) && ms_since(then) < 50, "%llu ms", (unsigned long long)ms_since(then));
	hakios_ipcc_unlisten(&audio);
	CHECK(detaches == 0, "given back what was not taken");
}

static void
off_by_its_word(void)
{
	boot_args = "adsp_irq=0";
	not_taken();
}

static void
off_on_a_board_without(void)
{
	made.adsp.interrupt = 0;
	not_taken();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a-ring-wakes-its-own", a_ring_wakes_its_own },
		{ "a-ring-before-the-wait-is-kept", a_ring_before_the_wait_is_kept },
		{ "nobodys-ring-is-cleared", nobodys_ring_is_cleared },
		{ "many-rings-are-all-heard", many_rings_are_all_heard },
		{ "a-wait-ends-without-a-ring", a_wait_ends_without_a_ring },
		{ "the-line-is-given-back-with-the-last", the_line_is_given_back_with_the_last },
		{ "a-stuck-line-is-given-up", a_stuck_line_is_given_up },
		{ "an-empty-interrupt-is-no-storm", an_empty_interrupt_is_no_storm },
		{ "off-by-its-word", off_by_its_word },
		{ "off-on-a-board-without", off_on_a_board_without },
	};

	phone();
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			puts(scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			printf("%s: %s\n", scenarios[i].name, failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
