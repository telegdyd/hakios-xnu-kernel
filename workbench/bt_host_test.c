/*
 * Darwin's side of Bluetooth (drivers/board/bt_host.c), run as a host program: its kernel control
 * com.apple.uart.sk.bluetooth, called as XNU's sockets call it, in front of a controller that keeps what it is sent.
 * Skywalk is a stand-in that never opens a channel (fakekernel/skywalk), so what reaches the controller is what was
 * written to the socket. What is tested: one socket at a time -- a second is refused while one is connected, and the
 * first one's half-written packet is not touched by it; what comes from a socket that is not the connected one is
 * refused, and changes nothing.
 *
 *   bt_host_test SCENARIO      one scenario a process: the file keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"
#include <sys/kern_control.h>
#include <sys/board/bt.h>

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* an mbuf: the bytes of one write, in one piece */
struct fake_mbuf {
	const uint8_t   *data;
	size_t          length;
};
mbuf_t mbuf_next(mbuf_t m __unused) { return NULL; }
size_t mbuf_len(mbuf_t m) { return m->length; }
void *mbuf_data(mbuf_t m) { return __DECONST(void *, m->data); }
void mbuf_freem(mbuf_t m __unused) { }

void read_random(void *buffer, u_int size) { memset(buffer, 0x5a, size); }

/* the service bluetoothd finds the controller by (iokit/Kernel/BoardBluetooth.cpp): nothing here */
int board_bt_publish(void) { return 0; }
void board_bt_unpublish(void) { }

/* ---- the kernel control, kept as registered, and a socket's calls into it as XNU makes them -------------------- */

static struct kern_ctl_reg registered;

errno_t
ctl_register(struct kern_ctl_reg *reg, kern_ctl_ref *ref)
{
	registered = *reg;
	*ref = &registered;
	return 0;
}

errno_t ctl_deregister(kern_ctl_ref ref __unused) { return 0; }

/* a socket of UNIT connects: 0 or the control's errno -- and, refused, its disconnect called all the same, with its own
 * unit (XNU's ctl_connect does so) */
static errno_t
connect_unit(u_int32_t unit)
{
	struct sockaddr_ctl address = { .sc_len = sizeof(address), .sc_unit = unit };
	void *context = NULL;
	errno_t error = registered.ctl_connect(&registered, &address, &context);

	if (error != 0) {
		(void)registered.ctl_disconnect(&registered, unit, context);
	}
	return error;
}

static errno_t disconnect_unit(u_int32_t unit) { return registered.ctl_disconnect(&registered, unit, NULL); }

static errno_t
write_unit(u_int32_t unit, const uint8_t *bytes, size_t length)
{
	struct fake_mbuf m = { bytes, length };

	return registered.ctl_send(&registered, unit, NULL, &m, 0);
}

/* ---- the controller: what it is sent, kept; it says nothing ------------------------------------------------- */

static pthread_mutex_t sent_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t sent_bytes[1024];
static volatile unsigned sent_length, sent_packets;

static int
controller_send(const uint8_t *h4, unsigned length)
{
	pthread_mutex_lock(&sent_lock);
	if (length <= sizeof(sent_bytes) - sent_length) {
		memcpy(sent_bytes + sent_length, h4, length);
		sent_length += length;
	}
	sent_packets++;
	pthread_mutex_unlock(&sent_lock);
	return 0;
}

static int
controller_receive(uint8_t *h4 __unused, unsigned room __unused, unsigned wait_ms)
{
	usleep(wait_ms * 1000);
	return 0;
}

static const struct board_bt_controller controller_model = {
	.name = "the model", .send = controller_send, .receive = controller_receive,
};

/* ---- a controller that can be powered off/on, woken from IBS and reset, for the power and crash scenarios ------- */

static volatile unsigned power_off_calls, power_on_calls, reset_calls, wake_calls;
static volatile int power_on_result, reset_result;
static volatile bool model_in_ibs;

static int model_power_off(void) { power_off_calls++; return 0; }
static int model_power_on(void) { power_on_calls++; return power_on_result; }
static int model_reset(void) { reset_calls++; return reset_result; }
static void model_wake(void) { wake_calls++; model_in_ibs = false; }
static bool model_asleep(void) { return model_in_ibs; }

static const struct board_bt_controller power_model = {
	.name = "the power model", .send = controller_send, .receive = controller_receive,
	.power_off = model_power_off, .power_on = model_power_on, .reset = model_reset, .wake = model_wake,
	.asleep = model_asleep,
};

/* a controller that says what the test puts in front of it (a Hardware Error or a Qualcomm dump event) */
static pthread_mutex_t script_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t script_bytes[64];
static unsigned script_length;
static bool script_ready;

static void
script_add(const uint8_t *bytes, unsigned length)
{
	pthread_mutex_lock(&script_lock);
	if (length <= sizeof(script_bytes)) {
		memcpy(script_bytes, bytes, length);
		script_length = length;
		script_ready = true;
	}
	pthread_mutex_unlock(&script_lock);
}

static int
scripted_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	int n = 0;

	pthread_mutex_lock(&script_lock);
	if (script_ready && script_length <= room && script_length <= sizeof(script_bytes)) {
		memcpy(h4, script_bytes, script_length);
		n = (int)script_length;
		script_ready = false;
		script_length = 0;
	}
	pthread_mutex_unlock(&script_lock);
	if (n == 0) {
		usleep((wait_ms > 5 ? 5 : wait_ms) * 1000);
	}
	return n;
}

static const struct board_bt_controller script_model = {
	.name = "the scripted model", .send = controller_send, .receive = scripted_receive,
	.power_off = model_power_off, .power_on = model_power_on, .reset = model_reset, .wake = model_wake,
	.asleep = model_asleep,
};

/* (statics of the file under test are the test's to read) */
#include "board/bt_host.c"

/* what the controller was sent: exactly these bytes? */
static bool
sent_exactly(const uint8_t *bytes, unsigned length)
{
	bool same;

	pthread_mutex_lock(&sent_lock);
	same = sent_length == length && memcmp(sent_bytes, bytes, length) == 0;
	pthread_mutex_unlock(&sent_lock);
	return same;
}

/* an ACL packet of 5 data bytes (never answered here: it goes to the controller as it is) */
static const uint8_t acl[] = { BT_H4_ACL, 0x01, 0x20, 5, 0, 0x10, 0x11, 0x22, 0x33, 0x44 };

static void
started(void)
{
	CHECK(board_bt_start(&controller_model) == 0 && registered.ctl_connect != NULL, "started: %s", log_text);
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* bluetoothd has the socket and is half-way through a packet: a second socket is refused, and the packet arrives whole */
static void
a_second_socket(void)
{
	started();
	CHECK(connect_unit(1) == 0, "the first socket connects");
	CHECK(write_unit(1, acl, 6) == 0, "the start of a packet");
	CHECK(connect_unit(2) == EBUSY, "a second socket is refused while the first is connected");
	CHECK(logged("refused: unit 1 has it"), "said: %s", log_text);
	CHECK(write_unit(1, acl + 6, sizeof(acl) - 6) == 0, "the rest of the packet, from the first socket (still connected)");
	EVENTUALLY(sent_exactly(acl, sizeof(acl)), 2000, "the controller is sent the packet, whole (%u bytes in %u packets)",
	    sent_length, sent_packets);
	/* once the first has gone, another may have it */
	CHECK(disconnect_unit(1) == 0 && connect_unit(2) == 0, "the first gone, the second connects");
	CHECK(connect_unit(3) == EBUSY, "and a third is refused while it is there");
	CHECK(write_unit(2, acl, sizeof(acl)) == 0, "the second's packet");
	EVENTUALLY(sent_packets == 2, 2000, "it reaches the controller (%u packets)", sent_packets);
}

/* what comes from a socket that is not the connected one -- a write, the UART's settings -- is refused, and changes nothing */
static void
not_the_connected_socket(void)
{
	struct program_termios set = { .c_cflag = CS8, .c_ispeed = 115200, .c_ospeed = 115200 }, got;
	size_t length = sizeof(got);

	started();
	CHECK(write_unit(1, acl, sizeof(acl)) == ENOTCONN, "nothing connected: a write is refused");
	CHECK(connect_unit(1) == 0, "the first socket connects");
	CHECK(write_unit(2, acl, sizeof(acl)) == ENOTCONN, "a write from another unit is refused");
	CHECK(registered.ctl_setopt(&registered, 2, NULL, (int)OPTION_TIOCSETA, &set, sizeof(set)) == ENOTCONN,
	    "the UART's settings from another unit are refused");
	CHECK(registered.ctl_getopt(&registered, 2, NULL, (int)OPTION_TIOCGETA, &got, &length) == ENOTCONN && length == 0,
	    "and asking for them");
	length = sizeof(got);
	CHECK(registered.ctl_getopt(&registered, 1, NULL, (int)OPTION_TIOCGETA, &got, &length) == 0 && length == sizeof(got) &&
	    got.c_ispeed == 3000000, "the connected socket's settings are as they were (%llu baud)",
	    (unsigned long long)got.c_ispeed);
	usleep(100000);
	CHECK(sent_length == 0, "nothing reaches the controller (%u bytes)", sent_length);
	/* a refused unit's disconnect does not let the connected one go */
	CHECK(disconnect_unit(2) == 0 && write_unit(1, acl, sizeof(acl)) == 0, "the connected socket's write");
	EVENTUALLY(sent_exactly(acl, sizeof(acl)), 2000, "only it reaches the controller (%u bytes)", sent_length);
}

/* the kernel control is root or bluetoothd/BlueTool/hcitest, and nothing else of mobile */
static void
access_control(void)
{
	fake_uid = 501;
	fake_proc_name = "bluetoothd";
	CHECK(board_bt_start(&controller_model) == 0 && registered.ctl_connect != NULL, "started: %s", log_text);
	CHECK(connect_unit(1) == 0, "mobile bluetoothd connects");
	CHECK(disconnect_unit(1) == 0, "and disconnects");
	fake_proc_name = "SpringBoard";
	CHECK(connect_unit(2) == EPERM, "another mobile process is refused");
	CHECK(logged("refused: EPERM"), "said: %s", log_text);
	fake_proc_name = "BlueTool";
	CHECK(connect_unit(3) == 0, "BlueTool connects");
	CHECK(disconnect_unit(3) == 0, "BlueTool disconnects");
	fake_proc_name = "hcitest";
	CHECK(connect_unit(4) == 0, "hcitest connects");
	CHECK(disconnect_unit(4) == 0, "hcitest disconnects");
	fake_uid = 0;
	fake_proc_name = "SpringBoard";
	CHECK(connect_unit(5) == 0, "root connects under any name");
}

/* power follows the client: off bt_off_ms after the last one, back on with the next, and the /dev nodes ask directly */
static void
power_follow(void)
{
	boot_args = "bt_off_ms=100";
	fake_uid = 0;
	CHECK(board_bt_start(&power_model) == 0 && registered.ctl_connect != NULL, "started: %s", log_text);
	CHECK(connect_unit(1) == 0, "a client connects");
	model_in_ibs = true;
	CHECK(fake_dev_write("btwake", "w", 1) == 0, "btwake write");
	EVENTUALLY(wake_calls == 1, 2000, "an asleep controller is woken (%u)", wake_calls);
	usleep(200000);
	CHECK(power_off_calls == 0, "a connected client keeps it on (%u)", power_off_calls);
	CHECK(disconnect_unit(1) == 0, "the client goes away");
	EVENTUALLY(power_off_calls == 1, 2000, "the last client gone, power off (%u)", power_off_calls);
	usleep(50000);
	CHECK(!powered, "the controller is marked off");
	CHECK(connect_unit(2) == 0, "a new client connects");
	EVENTUALLY(power_on_calls == 1, 2000, "which powers it on (%u)", power_on_calls);
	usleep(50000);
	CHECK(powered, "the controller is on again");
	CHECK(fake_dev_write("btpoweroff", "p", 1) == 0, "btpoweroff write");
	EVENTUALLY(power_off_calls == 2, 2000, "powers it off at once (%u)", power_off_calls);
	usleep(50000);
	CHECK(!powered, "while the client is still connected");
	CHECK(fake_dev_write("btwake", "w", 1) == 0, "btwake write");
	EVENTUALLY(power_on_calls == 2, 2000, "powers it on again (%u)", power_on_calls);
	usleep(50000);
	CHECK(powered, "the controller is on");
}

/* a failed power_on marks it dead: a host command gets a local Command Complete, status 0x03 */
static void
dead_answers(void)
{
	static const uint8_t reset_cmd[] = { BT_H4_COMMAND, 0x03, 0x0c, 0x00 };
	static const uint8_t expect[] = { BT_H4_EVENT, 0x0e, 4, 1, 0x03, 0x0c, 0x03 };

	boot_args = "bt_off_ms=100";
	fake_uid = 0;
	power_on_result = EIO;
	CHECK(board_bt_start(&power_model) == 0, "started: %s", log_text);
	CHECK(connect_unit(1) == 0, "a client connects");
	CHECK(disconnect_unit(1) == 0, "and leaves");
	EVENTUALLY(power_off_calls == 1, 2000, "power off (%u)", power_off_calls);
	usleep(50000);
	CHECK(connect_unit(2) == 0, "a later client connects");
	EVENTUALLY(power_on_calls == 1, 2000, "power_on is tried again (%u)", power_on_calls);
	usleep(100000);
	CHECK(dead, "the controller is marked dead: %s", log_text);
	channel_open = true;            /* (let the local answer reach the queue this test can read) */
	CHECK(write_unit(2, reset_cmd, sizeof(reset_cmd)) == 0, "a command is written");
	usleep(100000);
	CHECK(rx_ring_queue.count == sizeof(expect), "a local answer is queued (%u bytes)", rx_ring_queue.count);
	if (rx_ring_queue.count == sizeof(expect)) {
		uint8_t event[sizeof(expect)];

		CHECK(bt_ring_take(&rx_ring_queue, event) == sizeof(expect), "it is taken");
		CHECK(memcmp(event, expect, sizeof(expect)) == 0, "command complete, status 0x03");
	}
}

/* a controller Hardware Error event starts the recovery worker (reset, same address, session flushed) */
static void
crash_hardware_error(void)
{
	static const uint8_t hardware_error[] = { BT_H4_EVENT, 0x10, 0x01, 0x00 };

	boot_args = "bt_off_ms=600000";
	fake_uid = 0;
	CHECK(board_bt_start(&script_model) == 0, "started: %s", log_text);
	CHECK(connect_unit(1) == 0, "a client connects");
	channel_open = true;            /* (let the forwarded event reach the queue this test can read) */
	script_add(hardware_error, sizeof(hardware_error));
	EVENTUALLY(reset_calls == 1, 2000, "reset after Hardware Error (%u)", reset_calls);
	usleep(50000);
	CHECK(logged("crash recovery #1: reset ok"), "said: %s", log_text);
	CHECK(powered && !dead, "the controller is live again");
	CHECK(rx_ring_queue.count == sizeof(hardware_error), "the Hardware Error event is still queued (%u bytes)",
	    rx_ring_queue.count);
	if (rx_ring_queue.count == sizeof(hardware_error)) {
		uint8_t event[sizeof(hardware_error)];

		CHECK(bt_ring_take(&rx_ring_queue, event) == sizeof(hardware_error), "it is taken");
		CHECK(memcmp(event, hardware_error, sizeof(hardware_error)) == 0, "and still whole");
	}
}

/* a Qualcomm memory dump vendor event (0xff, payload 0x0108) starts the same recovery; bluetoothd is then told
 * with an HCI Hardware Error event, not the dump itself */
static void
crash_vendor_dump(void)
{
	static const uint8_t dump[] = { BT_H4_EVENT, 0xff, 0x04, 0x01, 0x08, 0x00, 0x00 };
	static const uint8_t hardware_error[] = { BT_H4_EVENT, 0x10, 0x01, 0x00 };

	boot_args = "bt_off_ms=600000";
	fake_uid = 0;
	CHECK(board_bt_start(&script_model) == 0, "started: %s", log_text);
	CHECK(connect_unit(1) == 0, "a client connects");
	channel_open = true;
	script_add(dump, sizeof(dump));
	EVENTUALLY(reset_calls == 1, 2000, "reset after the vendor dump (%u)", reset_calls);
	usleep(50000);
	CHECK(logged("crash recovery #1: reset ok"), "said: %s", log_text);
	CHECK(rx_ring_queue.count == sizeof(hardware_error), "a Hardware Error event is queued (%u bytes)",
	    rx_ring_queue.count);
	if (rx_ring_queue.count == sizeof(hardware_error)) {
		uint8_t event[sizeof(hardware_error)];

		CHECK(bt_ring_take(&rx_ring_queue, event) == sizeof(hardware_error), "it is taken");
		CHECK(memcmp(event, hardware_error, sizeof(hardware_error)) == 0, "the dump became a Hardware Error");
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a_second_socket", a_second_socket }, { "not_the_connected_socket", not_the_connected_socket },
		{ "access_control", access_control }, { "power_follow", power_follow }, { "dead_answers", dead_answers },
		{ "crash_hardware_error", crash_hardware_error }, { "crash_vendor_dump", crash_vendor_dump },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
