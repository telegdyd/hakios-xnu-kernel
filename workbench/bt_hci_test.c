/*
 * Bluetooth's H4 packets and what is answered or changed between bluetoothd and the controller
 * (drivers/board/bt_hci.h), as it is: a packet's length from its first bytes, the answers given in the
 * kernel with the data bluetoothd's parsers read, what goes to the controller untouched, and the
 * controller's packets as bluetoothd is to see them; the legacy LE commands carried out as extended ones
 * and the extended advertising reports given back as legacy reports.
 *
 *   bt_hci_test SCENARIO
 */
#include "fakekernel.h"
#include "board/bt_hci.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint8_t event[300];

/* a command: its opcode, then its parameters */
static unsigned
command(uint8_t *c, uint16_t op, const uint8_t *parameters, uint8_t length)
{
	c[0] = BT_H4_COMMAND;
	c[1] = (uint8_t)op;
	c[2] = (uint8_t)(op >> 8);
	c[3] = length;
	if (length != 0) {
		memcpy(c + 4, parameters, length);
	}
	return 4u + length;
}

/* the event is a Command Complete for OP, status 0, with DATA bytes after it */
static bool
completes(unsigned length, uint16_t op, unsigned data)
{
	return length == 7 + data && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] == 4 + data && event[3] == 1 &&
	       event[4] == (uint8_t)op && event[5] == (uint8_t)(op >> 8) && event[6] == 0;
}

/* ---- legacy LE translation (bt_le_*): a send that keeps what it was given, and answers ---- */

#define LE_SENT_MAX             16u
static uint8_t le_sent[LE_SENT_MAX][64];
static unsigned le_sent_length[LE_SENT_MAX];
static unsigned le_sent_count;
static bool le_send_fails;

static int
le_send(void *context, const uint8_t *packet, unsigned length)
{
	(void)context;
	if (le_send_fails || le_sent_count >= LE_SENT_MAX || length > sizeof(le_sent[0])) {
		return -1;
	}
	memcpy(le_sent[le_sent_count], packet, length);
	le_sent_length[le_sent_count] = length;
	le_sent_count++;
	return 0;
}

static void
le_fresh(struct bt_le *le)
{
	le_sent_count = 0;
	le_send_fails = false;
	bt_le_init(le, le_send, NULL);
}

static bool
le_sent_is(unsigned i, const uint8_t *want, unsigned length)
{
	return i < le_sent_count && le_sent_length[i] == length && memcmp(le_sent[i], want, length) == 0;
}

static bool
le_answer_is(const uint8_t *out, unsigned outlen, uint16_t op, uint8_t status)
{
	return outlen == 7 && out[0] == BT_H4_EVENT && out[1] == 0x0e && out[2] == 4 && out[3] == 1 &&
	       out[4] == (uint8_t)op && out[5] == (uint8_t)(op >> 8) && out[6] == status;
}

static bool
le_status_is(const uint8_t *out, unsigned outlen, uint16_t op, uint8_t status)
{
	return outlen == 7 && out[0] == BT_H4_EVENT && out[1] == 0x0f && out[2] == 4 && out[3] == status && out[4] == 1 &&
	       out[5] == (uint8_t)op && out[6] == (uint8_t)(op >> 8);
}

/* a Command Complete for OP, STATUS from the controller, through bt_le_rx */
static int
le_answer(struct bt_le *le, uint16_t op, uint8_t status, uint8_t *out, unsigned room, unsigned *outlen, uint64_t now)
{
	uint8_t ev[7] = { BT_H4_EVENT, 0x0e, 4, 1, 0, 0, 0 };

	ev[4] = (uint8_t)op;
	ev[5] = (uint8_t)(op >> 8);
	ev[6] = status;
	return bt_le_rx(le, ev, sizeof(ev), BT_Q_DEFAULT, out, room, outlen, now);
}

/* one report of an LE Extended Advertising Report event; its bytes (24 + the data's) */
static unsigned
le_ext_report(uint8_t *b, uint16_t event_type, uint8_t address_type, const uint8_t *address, uint8_t rssi,
    const uint8_t *data, uint8_t dl)
{
	unsigned at = 0;

	b[at++] = (uint8_t)event_type;
	b[at++] = (uint8_t)(event_type >> 8);
	b[at++] = address_type;
	memcpy(b + at, address, 6);
	at += 6;
	b[at++] = 0x01;                 /* primary PHY */
	b[at++] = 0x01;                 /* secondary PHY */
	b[at++] = 0xff;                 /* advertising SID */
	b[at++] = 0x7f;                 /* TX power */
	b[at++] = rssi;
	b[at++] = 0x00;                 /* periodic advertising interval */
	b[at++] = 0x00;
	b[at++] = 0x00;                 /* direct address type */
	memset(b + at, 0, 6);           /* direct address */
	at += 6;
	b[at++] = dl;
	if (dl != 0) {
		memcpy(b + at, data, dl);
		at += dl;
	}
	return at;
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* each type's length from its header, and nothing until there is enough of the header to say */
static void
lengths(void)
{
	static const struct { uint8_t b[5]; unsigned have, length; } cases[] = {
		{ { 1, 0x03, 0x0c, 0 }, 4, 4 }, { { 1, 0x01, 0xfc, 6 }, 4, 10 }, { { 1, 0x01, 0xfc }, 3, 0 },
		{ { 2, 0x01, 0x20, 0x10, 0x01 }, 5, 5 + 0x110 }, { { 2, 0x01, 0x20, 0x10 }, 4, 0 },
		{ { 3, 0x01, 0x00, 60 }, 4, 64 },
		{ { 4, 0x0e, 4 }, 3, 7 }, { { 4, 0x0e }, 2, 0 }, { { 4, 0x3e, 255 }, 3, 258 },
		{ { 5, 0x01, 0x00, 0xff, 0xff }, 5, 5 + 0x3fff }, { { 5, 0, 0, 0x10, 0x40 }, 5, 5 + 0x10 },
		{ { 6, 0, 0, 0, 0 }, 5, 0 }, { { 0, 0, 0, 0, 0 }, 5, 0 }, { { 1 }, 0, 0 },
	};

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		CHECK(bt_h4_length(cases[i].b, cases[i].have) == cases[i].length, "case %u: %u, not %u", i, bt_h4_length(cases[i].b,
		    cases[i].have), cases[i].length);
	}
	CHECK(bt_h4_length((const uint8_t[]){ 5, 0, 0, 0xff, 0xff }, 5) <= BT_H4_MOST, "nothing is longer than the longest");
}

/* what a host wrote, as a run of bytes: the whole packet at its head, nothing until it is all there, and a run that is
 * no host's thrown away */
static void
from_host(void)
{
	static const uint8_t reset[] = { 1, 0x03, 0x0c, 0, 2, 0x01, 0x20, 3, 0, 7, 8, 9 };
	uint8_t big[] = { 2, 0x01, 0x20, 0xff, 0x3f };

	CHECK(bt_h4_from_host(reset, 0, 100) == 0, "nothing: nothing yet");
	CHECK(bt_h4_from_host((const uint8_t[]){ 4 }, 0, 100) == 0, "nothing, whatever is in the queue past it");
	CHECK(bt_h4_from_host(reset, 3, 100) == 0, "a header not all there: nothing yet");
	CHECK(bt_h4_from_host(reset, 4, 100) == 4 && bt_h4_from_host(reset, 12, 100) == 4, "HCI_Reset, whatever comes after it");
	CHECK(bt_h4_from_host(reset + 4, 7, 100) == 0 && bt_h4_from_host(reset + 4, 8, 100) == 8, "an ACL packet once it is whole");
	CHECK(bt_h4_from_host((const uint8_t[]){ 4, 0x0e, 0 }, 3, 100) == -1, "an event: no host's");
	CHECK(bt_h4_from_host((const uint8_t[]){ 4 }, 1, 100) == -1, "the start of one, already");
	CHECK(bt_h4_from_host((const uint8_t[]){ 9, 0, 0, 0 }, 4, 100) == 0, "a type there is not, too few bytes to say");
	CHECK(bt_h4_from_host((const uint8_t[]){ 9, 0, 0, 0, 0 }, 5, 100) == -1, "a type there is not");
	CHECK(bt_h4_from_host(big, 5, 0x3fff + 5) == 0, "longest ACL, room for it: waited for");
	CHECK(bt_h4_from_host(big, 5, 0x3fff + 4) == -1, "no room for it: never whole");
}

/* the commands that go to the controller as they are */
static void
to_the_controller(void)
{
	uint8_t c[64];
	static const uint16_t ops[] = { 0x0c03, 0x1001, 0x1002, 0x0c13, 0x200b, 0x200c, 0x0405, 0x0c5c, 0x2049, 0x204b };

	for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		CHECK(bt_answer_here(c, command(c, ops[i], NULL, 0), BT_Q_DEFAULT, event, sizeof(event)) == 0, "0x%04x: sent", ops[i]);
	}
	CHECK(bt_answer_here((const uint8_t[]){ 2, 1, 0, 0, 0 }, 5, BT_Q_DEFAULT, event, sizeof(event)) == 0, "data: sent");
	CHECK(bt_answer_here((const uint8_t[]){ 1, 0x01, 0xfc }, 3, BT_Q_DEFAULT, event, sizeof(event)) == 0, "a command cut short: not ours");
}

/* Default Erroneous Data Reporting: Write done, Read done with the mode 0 -- and sent on, without the quirk */
static void
erroneous_data_reporting(void)
{
	uint8_t c[16];

	CHECK(completes(bt_answer_here(c, command(c, 0x0c5b, (const uint8_t[]){ 1 }, 1), BT_Q_DEFAULT, event, sizeof(event)), 0x0c5b, 0),
	    "write");
	CHECK(completes(bt_answer_here(c, command(c, 0x0c5a, NULL, 0), BT_Q_DEFAULT, event, sizeof(event)), 0x0c5a, 1) && event[7] == 0,
	    "read: off");
	CHECK(bt_answer_here(c, command(c, 0x0c5a, NULL, 0), BT_Q_DEFAULT & ~BT_Q_ERRDATA, event, sizeof(event)) == 0, "without it: sent");
}

/* LE Read Periodic Advertiser List Size: sixteen, said here */
static void
legacy_le(void)
{
	uint8_t c[16];

	CHECK(completes(bt_answer_here(c, command(c, 0x204a, NULL, 0), BT_Q_DEFAULT, event, sizeof(event)), 0x204a, 1) && event[7] == 0x10,
	    "sixteen");
	CHECK(bt_answer_here(c, command(c, 0x204a, NULL, 0), BT_Q_DEFAULT & ~BT_Q_LEGACY_LE, event, sizeof(event)) == 0, "without it: sent");
}

/* vendor commands: done, with what each parser reads after the status and no more */
static void
vendor_commands(void)
{
	static const struct { uint16_t op; uint8_t sub; unsigned data; int first; } cases[] = {
		{ 0xfd1b, 0, 64, 0x51 }, { 0xfce2, 0x15, 16, 0 }, { 0xfce2, 0x36, 16, 0 }, { 0xfce2, 0x0d, 8, 0 }, { 0xfce2, 0x2d, 4, 0 },
		{ 0xfce2, 0x05, 1, 0 }, { 0xfce2, 0x0a, 1, 0 }, { 0xfce2, 0x01, 0, 0 }, { 0xfd48, 0, 1, 0 }, { 0xfce9, 0, 0, 0 },
		{ 0xfc01, 0, 0, 0 }, { 0xfc6f, 0, 0, 0 },
	};
	uint8_t c[16];

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		unsigned n = bt_answer_here(c, command(c, cases[i].op, &cases[i].sub, 1), BT_Q_DEFAULT, event, sizeof(event));
		bool zeros = true;

		for (unsigned k = 0; k < cases[i].data; k++) {
			zeros &= event[7 + k] == (k == 0 ? (uint8_t)cases[i].first : 0);
		}
		CHECK(completes(n, cases[i].op, cases[i].data) && zeros, "0x%04x sub 0x%02x: %u bytes", cases[i].op, cases[i].sub, n);
	}
	CHECK(bt_answer_here(c, command(c, 0xfce2, NULL, 0), BT_Q_DEFAULT, event, sizeof(event)) == 7, "no sub-command: none");
	CHECK(bt_answer_here(c, command(c, 0xfd1b, NULL, 0), BT_Q_DEFAULT & ~BT_Q_VENDOR, event, sizeof(event)) == 0, "without it: sent");
	CHECK(bt_answer_here(c, command(c, 0xfd1b, NULL, 0), BT_Q_DEFAULT, event, 70) == 0, "no room for the answer: none");
	CHECK(bt_answer_here(c, command(c, 0xfd1b, NULL, 0), BT_Q_DEFAULT, event, 71) == 71, "room for it to the byte: made");
}

/* the controller's own vendor events are not handed on; other events are, untouched */
static void
vendor_events(void)
{
	uint8_t p[] = { 4, 0xff, 2, 0x12, 0x34 }, q[] = { 4, 0x0e, 4, 1, 0x03, 0x0c, 0 }, r[] = { 4, 0x0e, 4, 1, 0x03, 0x0c, 0 };

	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT) == 0, "a vendor event: dropped");
	CHECK(bt_rewrite((uint8_t[]){ 4, 0xff, 0 }, 3, BT_Q_DEFAULT) == 0, "an empty one too");
	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT & ~BT_Q_VENDOR_EVENTS) == sizeof(p), "without it: handed on");
	CHECK(bt_rewrite(q, sizeof(q), BT_Q_DEFAULT) == sizeof(q) && memcmp(q, r, sizeof(q)) == 0, "HCI_Reset's answer: as it is");
}

/* Read Local Supported Commands: the LE commands and the reporting said, the rest as the controller has it */
static void
supported_commands(void)
{
	uint8_t p[7 + 64], before[7 + 64];

	memset(p, 0, sizeof(p));
	p[0] = 4;
	p[1] = 0x0e;
	p[2] = 4 + 64;
	p[3] = 1;
	p[4] = 0x02;
	p[5] = 0x10;
	p[7 + 5] = 0x80;                        /* (a bit of the controller's own) */
	memcpy(before, p, sizeof(p));
	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT) == sizeof(p), "handed on");
	CHECK(p[7 + 25] == 0xf7 && p[7 + 26] == 0xff && p[7 + 27] == 0xff && p[7 + 28] == 0x7f && p[7 + 24] == 0x60 && p[7 + 18] == 0x0c,
	    "the LE commands and the reporting: %02x %02x %02x %02x %02x %02x", p[32], p[33], p[34], p[35], p[31], p[25]);
	CHECK(p[7 + 5] == 0x80 && p[7 + 63] == 0, "the controller's own bits kept");
	memcpy(p, before, sizeof(p));
	p[6] = 1;                               /* (an error: no bits to speak of) */
	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT) == sizeof(p) && p[7 + 25] == 0, "a failed read: as it is");
	memcpy(p, before, sizeof(p));
	CHECK(bt_rewrite(p, sizeof(p) - 1, BT_Q_DEFAULT) == sizeof(p) - 1 && p[7 + 25] == 0, "a short one: as it is");
	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT & ~BT_Q_ERRDATA) == sizeof(p) && p[7 + 18] == 0 && p[7 + 25] == 0xf7,
	    "the reporting said only when it is answered");
}

/* legacy scan/connection commands carried out as extended ones; Broadcom's multi-core scan through the same state */
static void
le_commands(void)
{
	struct bt_le le;
	uint8_t c[64], out[64];
	unsigned outlen;
	static const uint8_t scan[7] = { 0x00, 0x40, 0x00, 0x30, 0x00, 0x01, 0x00 };
	static const uint8_t want_scan[] = { 1, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x00, 0x40, 0x00, 0x30, 0x00 };
	static const uint8_t enable[2] = { 0x01, 0x00 };
	static const uint8_t want_enable[] = { 1, 0x42, 0x20, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
	uint8_t complete[7] = { 4, 0x0e, 4, 1, 0x41, 0x20, 0 };
	uint8_t status[7] = { 4, 0x0f, 4, 0, 1, 0x43, 0x20 };
	uint8_t connect[25], want[30];
	static const uint8_t tail[12] = { 0x18, 0, 0x28, 0, 0, 0, 0xc8, 0, 0, 0, 0, 0 };

	le_fresh(&le);
	CHECK(bt_le_tx(&le, c, command(c, 0x200b, scan, sizeof(scan)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 1000) ==
	    BT_LE_SENT && outlen == 0 && le_sent_count == 1 && le_sent_is(0, want_scan, sizeof(want_scan)),
	    "0x200b -> 0x2041");
	CHECK(bt_le_rx(&le, complete, sizeof(complete), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
	    complete[4] == 0x0b && complete[5] == 0x20 && le.pending_count == 0, "its answer as 0x200b");
	CHECK(bt_le_tx(&le, c, command(c, 0x200c, enable, sizeof(enable)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 2000) ==
	    BT_LE_SENT && le_sent_count == 2 && le_sent_is(1, want_enable, sizeof(want_enable)), "0x200c -> 0x2042");
	complete[4] = 0x42;
	complete[5] = 0x20;
	CHECK(bt_le_rx(&le, complete, sizeof(complete), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
	    complete[4] == 0x0c && complete[5] == 0x20, "its answer as 0x200c");
	memset(connect, 0, sizeof(connect));
	memset(want, 0, sizeof(want));
	connect[0] = 0x10;
	connect[2] = 0x20;
	connect[5] = 0x01;
	memcpy(connect + 6, (const uint8_t[]){ 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 }, 6);
	memcpy(connect + 13, tail, sizeof(tail));
	want[0] = 1;
	want[1] = 0x43;
	want[2] = 0x20;
	want[3] = 26;
	want[4] = 0x00;
	want[5] = 0x00;
	want[6] = 0x01;
	memcpy(want + 7, connect + 6, 6);
	want[13] = 0x01;
	memcpy(want + 14, connect, 4);
	memcpy(want + 18, connect + 13, 12);
	CHECK(bt_le_tx(&le, c, command(c, 0x200d, connect, sizeof(connect)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 3000) ==
	    BT_LE_SENT && le_sent_count == 3 && le_sent_is(2, want, sizeof(want)), "0x200d -> 0x2043");
	CHECK(bt_le_rx(&le, status, sizeof(status), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
	    status[5] == 0x0d && status[6] == 0x20 && le.pending_count == 0, "its Command Status as 0x200d");
	le_fresh(&le);
	CHECK(bt_le_tx(&le, c, command(c, 0x200b, scan, sizeof(scan)), BT_Q_DEFAULT & ~BT_Q_LEGACY_LE_CMD, out,
	    sizeof(out), &outlen, 0) == BT_LE_PASS && le_sent_count == 0, "quirk off: 0x200b as it is");
	{
		static const uint8_t params[] = { 0x01, 0x37, 0xfe, 0x0c, 0x01, 0x00, 0x01, 0x02, 0x01, 0x01, 0x40, 0x00,
		    0x30, 0x00, 0x1e, 0x00 };
		static const uint8_t mc_enable[] = { 0x01, 0x29, 0xfe, 0x09, 0x01, 0x02, 0x01, 0x02, 0x01, 0x00, 0x00, 0x00,
		    0x00 };
		static const uint8_t want_params[] = { 0x01, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x01, 0x40, 0x00, 0x30,
		    0x00 };
		static const uint8_t want_mc_enable[] = { 0x01, 0x42, 0x20, 0x06, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00 };
		uint8_t first[7], second[7];

		le_fresh(&le);
		CHECK(bt_le_tx(&le, (uint8_t *)params, sizeof(params), BT_Q_DEFAULT, out, sizeof(out), &outlen, 1000) ==
		    BT_LE_SENT && le_sent_count == 1 && le_sent_is(0, want_params, sizeof(want_params)),
		    "0xfe37 -> 0x2041");
		memcpy(first, (const uint8_t[]){ 4, 0x0e, 4, 1, 0x41, 0x20, 0 }, sizeof(first));
		CHECK(bt_le_rx(&le, first, sizeof(first), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    first[4] == 0x37 && first[5] == 0xfe && le.pending_count == 0, "its answer as 0xfe37");
		CHECK(bt_le_tx(&le, (uint8_t *)mc_enable, sizeof(mc_enable), BT_Q_DEFAULT, out, sizeof(out), &outlen, 2000) ==
		    BT_LE_SENT && le_sent_count == 2 && le_sent_is(1, want_mc_enable, sizeof(want_mc_enable)),
		    "0xfe29 -> 0x2042");
		/* both kinds in the one ring: the first answer the Broadcom one, the second the legacy one */
		le_fresh(&le);
		CHECK(bt_le_tx(&le, (uint8_t *)params, sizeof(params), BT_Q_DEFAULT, out, sizeof(out), &outlen, 1000) ==
		    BT_LE_SENT, "0xfe37 again");
		CHECK(bt_le_tx(&le, c, command(c, 0x200b, scan, sizeof(scan)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    2000) == BT_LE_SENT && le_sent_count == 2, "then 0x200b");
		memcpy(first, (const uint8_t[]){ 4, 0x0e, 4, 1, 0x41, 0x20, 0 }, sizeof(first));
		memcpy(second, (const uint8_t[]){ 4, 0x0e, 4, 1, 0x41, 0x20, 0 }, sizeof(second));
		CHECK(bt_le_rx(&le, first, sizeof(first), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    first[4] == 0x37 && first[5] == 0xfe, "the first answer as 0xfe37");
		CHECK(bt_le_rx(&le, second, sizeof(second), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    second[4] == 0x0b && second[5] == 0x20 && le.pending_count == 0, "the second as 0x200b");
	}
}

/* legacy advertising as extended advertising set 0: one command at a time, one legacy answer at the end */
static void
le_advertising(void)
{
	struct bt_le le;
	uint8_t c[64], out[64];
	unsigned outlen;
	static const uint8_t params[15] = { 0x00, 0x08, 0x00, 0x08, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x07, 0x00 };
	static const uint8_t want_param[] = { 1, 0x36, 0x20, 25, 0x00, 0x13, 0x00, 0x00, 0x08, 0x00, 0x00, 0x08, 0x00,
	    0x07, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x00, 0x7f, 0x01, 0x00, 0x01, 0x00, 0x00 };

	le_fresh(&le);
	CHECK(bt_le_tx(&le, c, command(c, 0x2006, params, sizeof(params)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 1000) ==
	    BT_LE_SENT && le_sent_count == 1 && le_sent_is(0, want_param, sizeof(want_param)),
	    "0x2006 -> 0x2036: set 0, legacy properties and defaults");
	CHECK(le_answer(&le, 0x2036, 0, out, sizeof(out), &outlen, 2000) == BT_LE_ANSWER &&
	    le_answer_is(out, outlen, 0x2006, 0) && le.set && le.type == 0x00 && !le.chain.active,
	    "its answer: one Command Complete for 0x2006");
	{
		static const uint8_t data[3] = { 0x02, 0xaa, 0xbb };
		static const uint8_t want[] = { 1, 0x37, 0x20, 6, 0x00, 0x03, 0x01, 0x02, 0xaa, 0xbb };

		CHECK(bt_le_tx(&le, c, command(c, 0x2008, data, sizeof(data)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 3000) ==
		    BT_LE_SENT && le_sent_is(1, want, sizeof(want)), "0x2008 -> 0x2037: set 0, complete data");
		CHECK(le_answer(&le, 0x2037, 0, out, sizeof(out), &outlen, 4000) == BT_LE_ANSWER &&
		    le_answer_is(out, outlen, 0x2008, 0), "its answer as 0x2008");
	}
	{
		static const uint8_t data[2] = { 0x01, 0xcc };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x2009, data, sizeof(data)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 1000) ==
		    BT_LE_SENT && le_sent_count == 1 && le_sent[0][1] == 0x36 && le.chain.n == 2 && le.chain.i == 0,
		    "0x2009 without set 0: 0x2036 made first");
		CHECK(le_answer(&le, 0x2036, 0, out, sizeof(out), &outlen, 2000) == BT_LE_DROP && le_sent_count == 2 &&
		    le_sent[1][1] == 0x38 && le.chain.i == 1 && le.chain.active,
		    "0x2036 taken: 0x2038 sent, its answer not yet");
		CHECK(le_answer(&le, 0x2038, 0, out, sizeof(out), &outlen, 3000) == BT_LE_ANSWER &&
		    le_answer_is(out, outlen, 0x2009, 0) && le.set && le.type == 0x00, "then 0x2009's answer");
		CHECK(le_sent_is(1, (const uint8_t[]){ 1, 0x38, 0x20, 5, 0x00, 0x03, 0x01, 0x01, 0xcc }, 9),
		    "the scan response data");
	}
	{
		static const uint8_t enabled[1] = { 0x01 };
		static const uint8_t want[] = { 1, 0x39, 0x20, 6, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00 };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x200a, enabled, sizeof(enabled)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    1000) == BT_LE_SENT && le_sent_count == 1 && le_sent_is(0, want_param, sizeof(want_param)) &&
		    le.chain.n == 2, "0x200a without set 0: 0x2036 made first");
		CHECK(le_answer(&le, 0x2036, 0, out, sizeof(out), &outlen, 2000) == BT_LE_DROP && le_sent_count == 2 &&
		    le_sent_is(1, want, sizeof(want)), "then 0x2039 with set 0");
		CHECK(le_answer(&le, 0x2039, 0, out, sizeof(out), &outlen, 3000) == BT_LE_ANSWER &&
		    le_answer_is(out, outlen, 0x200a, 0), "then 0x200a's answer");
	}
	{
		static const uint8_t off[1] = { 0x00 };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x200a, off, sizeof(off)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 1000) ==
		    BT_LE_ANSWER && le_answer_is(out, outlen, 0x200a, 0) && le_sent_count == 0,
		    "0x200a disable without a set: answered 0 here");
	}
	{
		static const uint8_t directed[15] = { 0x00, 0x08, 0x00, 0x08, 0x01, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x07, 0x00 };
		static const uint8_t enabled[1] = { 0x01 };
		static const uint8_t want[] = { 1, 0x39, 0x20, 6, 0x01, 0x01, 0x00, 0x80, 0x00, 0x00 };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x2006, directed, sizeof(directed)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    1000) == BT_LE_SENT, "0x2006 directed");
		CHECK(le_answer(&le, 0x2036, 0, out, sizeof(out), &outlen, 2000) == BT_LE_ANSWER && le.type == 0x01,
		    "the directed set made");
		CHECK(bt_le_tx(&le, c, command(c, 0x200a, enabled, sizeof(enabled)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    3000) == BT_LE_SENT && le_sent_count == 2 && le_sent_is(1, want, sizeof(want)),
		    "high-duty directed enable: 1.28 s");
		CHECK(le_answer(&le, 0x2039, 0, out, sizeof(out), &outlen, 4000) == BT_LE_ANSWER &&
		    le_answer_is(out, outlen, 0x200a, 0), "its answer as 0x200a");
	}
	{
		static const uint8_t address[6] = { 0x05, 0x20, 0x07, 0x02, 0x06, 0x25 };
		static const uint8_t random_type[15] = { 0x00, 0x08, 0x00, 0x08, 0x00, 0x01, 0x00, 0, 0, 0, 0, 0, 0, 0x07, 0x00 };
		static const uint8_t want[] = { 1, 0x35, 0x20, 7, 0x00, 0x05, 0x20, 0x07, 0x02, 0x06, 0x25 };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x2005, address, sizeof(address)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    1000) == BT_LE_PASS && le_sent_count == 0 && le.address_known && memcmp(le.address, address, 6) == 0,
		    "0x2005 without a set: sent as it is, address kept");
		CHECK(bt_le_tx(&le, c, command(c, 0x2006, random_type, sizeof(random_type)), BT_Q_DEFAULT, out, sizeof(out),
		    &outlen, 2000) == BT_LE_SENT && le_sent_count == 1 && le.chain.n == 2,
		    "0x2006 random own address: 0x2036 then 0x2035");
		CHECK(le_answer(&le, 0x2036, 0, out, sizeof(out), &outlen, 3000) == BT_LE_DROP && le_sent_count == 2 &&
		    le_sent_is(1, want, sizeof(want)), "0x2035 for set 0 with the kept address");
		CHECK(le_answer(&le, 0x2035, 0, out, sizeof(out), &outlen, 4000) == BT_LE_ANSWER &&
		    le_answer_is(out, outlen, 0x2006, 0) && le.set, "then 0x2006's answer");
	}
	{
		static const uint8_t address[6] = { 0x05, 0x20, 0x07, 0x02, 0x06, 0x25 };
		static const uint8_t want[] = { 1, 0x35, 0x20, 7, 0x00, 0x05, 0x20, 0x07, 0x02, 0x06, 0x25 };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x2006, params, sizeof(params)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    1000) == BT_LE_SENT, "set 0 made");
		CHECK(le_answer(&le, 0x2036, 0, out, sizeof(out), &outlen, 2000) == BT_LE_ANSWER, "0x2006 answered");
		CHECK(bt_le_tx(&le, c, command(c, 0x2005, address, sizeof(address)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    3000) == BT_LE_SENT && le_sent_count == 2 && le_sent[1][1] == 0x05 && le.chain.n == 2,
		    "0x2005 with set 0: sent first");
		CHECK(le_answer(&le, 0x2005, 0, out, sizeof(out), &outlen, 4000) == BT_LE_DROP && le_sent_count == 3 &&
		    le_sent_is(2, want, sizeof(want)), "then 0x2035 for set 0");
		CHECK(le_answer(&le, 0x2035, 0, out, sizeof(out), &outlen, 5000) == BT_LE_ANSWER &&
		    le_answer_is(out, outlen, 0x2005, 0), "then 0x2005's answer");
	}
}

/* the edges: ignored data, chains in the way or stale, a reset, the event mask, malformed commands, 0x2007 */
static void
le_edges(void)
{
	struct bt_le le;
	uint8_t c[64], out[64];
	unsigned outlen;
	static const uint8_t params[15] = { 0x00, 0x08, 0x00, 0x08, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x07, 0x00 };

	{
		static const uint8_t nonconn[15] = { 0x00, 0x08, 0x00, 0x08, 0x03, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x07, 0x00 };
		static const uint8_t scan_rsp[2] = { 0x01, 0xdd };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x2006, nonconn, sizeof(nonconn)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    1000) == BT_LE_SENT, "0x2006 non-connectable");
		CHECK(le_answer(&le, 0x2036, 0, out, sizeof(out), &outlen, 2000) == BT_LE_ANSWER && le.type == 0x03,
		    "set type 3");
		CHECK(bt_le_tx(&le, c, command(c, 0x2009, scan_rsp, sizeof(scan_rsp)), BT_Q_DEFAULT, out, sizeof(out),
		    &outlen, 3000) == BT_LE_ANSWER && le_answer_is(out, outlen, 0x2009, 0) && le_sent_count == 1,
		    "non-connectable: a non-empty scan response answered 0 here");
	}
	{
		static const uint8_t data[3] = { 0x02, 0xaa, 0xbb };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x2006, params, sizeof(params)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    1000) == BT_LE_SENT, "a chain starts");
		CHECK(bt_le_tx(&le, c, command(c, 0x2008, data, sizeof(data)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    1000000) == BT_LE_ANSWER && le_answer_is(out, outlen, 0x2008, 0x0c) && le_sent_count == 1 &&
		    le.chain.active, "0x2008 during a chain: 0x0c, chain kept");
		CHECK(bt_le_tx(&le, c, command(c, 0x2008, data, sizeof(data)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    1000 + BT_LE_STALE_US + 1) == BT_LE_SENT && le_sent_count == 2 && le.chain.active,
		    "after 2 s without an answer the chain is dropped and the new command starts");
	}
	{
		uint8_t mask[12];

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x2005, (const uint8_t *)"\x01\x02\x03\x04\x05\x06", 6), BT_Q_DEFAULT,
		    out, sizeof(out), &outlen, 0) == BT_LE_PASS && le.address_known, "the address kept");
		CHECK(bt_le_tx(&le, (uint8_t[]){ 1, 0x03, 0x0c, 0 }, 4, BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) ==
		    BT_LE_PASS && !le.address_known && le.pending_count == 0 && !le.chain.active && !le.set,
		    "HCI_Reset forgets");
		mask[0] = BT_H4_COMMAND;
		mask[1] = 0x01;
		mask[2] = 0x20;
		mask[3] = 8;
		memset(mask + 4, 0, 8);
		CHECK(bt_le_tx(&le, mask, 12, BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS && mask[5] == 0x10,
		    "LE Set Event Mask: bit 12 set");
		CHECK(bt_le_tx(&le, (uint8_t[]){ 1, 0x0b, 0x20, 0x07, 0 }, 5, BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) ==
		    BT_LE_DROP, "a command cut short: dropped");
		CHECK(bt_le_tx(&le, (uint8_t[]){ 1, 0x03, 0x0c }, 3, BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_DROP,
		    "a command shorter than its header: dropped");
	}
	{
		uint8_t status_0c[] = { 0x04, 0x0e, 0x05, 1, 0x07, 0x20, 0x0c, 0x00 };
		uint8_t status_11[] = { 0x04, 0x0e, 0x05, 1, 0x07, 0x20, 0x11, 0x00 };

		le_fresh(&le);
		CHECK(bt_le_rx(&le, status_0c, sizeof(status_0c), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    status_0c[6] == 0 && status_0c[7] == 0, "0x2007 0x0c: status 0, 0 dBm");
		CHECK(bt_le_rx(&le, status_11, sizeof(status_11), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    status_11[6] == 0x11, "another 0x2007 status: as it is");
	}
	{
		static const uint8_t scan[7] = { 0x00, 0x40, 0x00, 0x30, 0x00, 0x01, 0x00 };

		le_fresh(&le);
		CHECK(bt_le_tx(&le, c, command(c, 0x2005, (const uint8_t *)"\x01\x02\x03\x04\x05\x06", 6), BT_Q_DEFAULT,
		    out, sizeof(out), &outlen, 0) == BT_LE_PASS && le.address_known, "address before the session");
		bt_le_session(&le);
		CHECK(!le.address_known && le.pending_count == 0 && !le.chain.active && !le.set && le.send == le_send &&
		    le.translations == 0, "bt_le_session forgets the state and keeps the send function");
		CHECK(bt_le_tx(&le, c, command(c, 0x200b, scan, sizeof(scan)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) ==
		    BT_LE_SENT && le_sent_count == 1, "the send function still works after a session reset");
	}
	{
		static const uint8_t scan[7] = { 0x00, 0x40, 0x00, 0x30, 0x00, 0x01, 0x00 };
		uint8_t connect[25];

		le_fresh(&le);
		le_send_fails = true;
		CHECK(bt_le_tx(&le, c, command(c, 0x200b, scan, sizeof(scan)), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) ==
		    BT_LE_ANSWER && le_answer_is(out, outlen, 0x200b, 0x03) && le.pending_count == 0,
		    "0x200b that cannot be sent: status 0x03");
		memset(connect, 0, sizeof(connect));
		CHECK(bt_le_tx(&le, c, command(c, 0x200d, connect, sizeof(connect)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    0) == BT_LE_ANSWER && le_status_is(out, outlen, 0x200d, 0x03),
		    "0x200d that cannot be sent: Command Status 0x03");
		CHECK(bt_le_tx(&le, c, command(c, 0x2006, params, sizeof(params)), BT_Q_DEFAULT, out, sizeof(out), &outlen,
		    0) == BT_LE_ANSWER && le_answer_is(out, outlen, 0x2006, 0x03) && !le.chain.active,
		    "0x2006 that cannot be sent: status 0x03");
		le_send_fails = false;
	}
}

/* LE Extended Advertising Report -> one legacy report per legacy PDU; bounds; extended-only events left out */
static void
le_reports(void)
{
	struct bt_le le;
	uint8_t out[BT_LE_REPORT_OUT];
	uint8_t pkt[300];
	unsigned outlen, len;
	static const uint8_t addr1[6] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
	static const uint8_t addr2[6] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x60 };
	static const uint8_t addr3[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
	static const uint8_t data1[2] = { 0xaa, 0xbb };
	static const uint8_t data2[1] = { 0xcc };

	le_fresh(&le);
	len = 0;
	pkt[len++] = BT_H4_EVENT;
	pkt[len++] = 0x3e;
	len++;
	pkt[len++] = 0x0d;
	pkt[len++] = 5;
	len += le_ext_report(pkt + len, 0x0013, 0x01, addr1, 0xc5, data1, sizeof(data1));      /* ADV_IND */
	len += le_ext_report(pkt + len, 0x0005, 0x01, addr2, 0xc4, data2, sizeof(data2));      /* extended PDU: dropped */
	len += le_ext_report(pkt + len, 0x001a, 0x00, addr2, 0xc3, data2, sizeof(data2));      /* SCAN_RSP */
	len += le_ext_report(pkt + len, 0x0013, 0xff, addr3, 0xc2, data1, sizeof(data1));      /* anonymous: dropped */
	len += le_ext_report(pkt + len, 0x0015, 0x01, addr3, 0xc1, data2, sizeof(data2));      /* ADV_DIRECT_IND */
	pkt[2] = (uint8_t)(len - 3);
	CHECK(bt_le_rx(&le, pkt, len, BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_ANSWER,
	    "an extended report gives legacy reports");
	{
		static const uint8_t want[] = {
			0x04, 0x3e, 0x0e, 0x02, 0x01, 0x00, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x02, 0xaa, 0xbb,
			0xc5, 0x04, 0x3e, 0x0d, 0x02, 0x01, 0x04, 0x00, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x01, 0xcc,
			0xc3, 0x04, 0x3e, 0x0d, 0x02, 0x01, 0x01, 0x01, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x01, 0xcc,
			0xc1,
		};

		CHECK(outlen == sizeof(want) && memcmp(out, want, sizeof(want)) == 0,
		    "ADV_IND, SCAN_RSP and ADV_DIRECT_IND, the rest dropped (%u bytes)", outlen);
	}
	CHECK(le.reports_in == 5 && le.reports_out == 3 && le.reports_dropped == 2, "the report counters");
	{
		uint8_t small[32];

		le_fresh(&le);
		len = 0;
		pkt[len++] = BT_H4_EVENT;
		pkt[len++] = 0x3e;
		len++;
		pkt[len++] = 0x0d;
		pkt[len++] = 1;
		len += le_ext_report(pkt + len, 0x0013, 0x01, addr1, 0xc5, data1, sizeof(data1));
		pkt[2] = (uint8_t)(len - 3);
		memset(small, 0xaa, sizeof(small));
		CHECK(bt_le_rx(&le, pkt, len, BT_Q_DEFAULT, small, 16, &outlen, 0) == BT_LE_DROP && outlen == 0 &&
		    small[16] == 0xaa, "too little room: the report left out, nothing past the room");
		CHECK(bt_le_rx(&le, pkt, len, BT_Q_DEFAULT, small, 17, &outlen, 0) == BT_LE_ANSWER && outlen == 17,
		    "room to the byte: made");
	}
	{
		uint8_t timeout[] = { 0x04, 0x3e, 0x01, 0x11 };
		uint8_t terminated[] = { 0x04, 0x3e, 0x01, 0x12 };
		uint8_t connection[] = { 0x04, 0x3e, 0x04, 0x01, 0x00, 0x00, 0x00 };
		uint8_t enhanced[] = { 0x04, 0x3e, 0x04, 0x0a, 0x00, 0x00, 0x00 };
		uint8_t cut[] = { 0x04, 0x3e, 0x05, 0x01 };

		CHECK(bt_le_rx(&le, timeout, sizeof(timeout), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_DROP &&
		    outlen == 0, "LE Scan Timeout dropped");
		CHECK(bt_le_rx(&le, terminated, sizeof(terminated), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) ==
		    BT_LE_DROP, "LE Advertising Set Terminated dropped");
		CHECK(bt_le_rx(&le, connection, sizeof(connection), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) ==
		    BT_LE_PASS, "another LE Meta event passes");
		CHECK(bt_le_rx(&le, enhanced, sizeof(enhanced), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) ==
		    BT_LE_PASS, "LE Enhanced Connection Complete passes");
		CHECK(bt_le_rx(&le, cut, sizeof(cut), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_DROP,
		    "an event whose length is not its plen: dropped");
		CHECK(bt_le_rx(&le, pkt, len - 1, BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_DROP,
		    "a report cut short: dropped");
	}
}

/* SSP, SMP and HID are not touched: classic commands and events, the ACL packets SMP and HID ride on */
static void
le_passthrough(void)
{
	struct bt_le le;
	uint8_t out[64];
	unsigned outlen;
	static const struct { uint16_t op; uint8_t length; } commands[] = {
		{ 0x0405, 0 }, { 0x0406, 3 }, { 0x042b, 3 }, { 0x042c, 7 }, { 0x042d, 7 }, { 0x042e, 10 }, { 0x042f, 7 },
		{ 0x0434, 7 },
	};
	static const struct { uint8_t event, length; } events[] = {
		{ 0x31, 6 }, { 0x32, 9 }, { 0x33, 10 }, { 0x34, 10 }, { 0x36, 7 }, { 0x18, 23 }, { 0x06, 1 }, { 0x08, 4 },
	};
	static const uint8_t acl[] = { 0x02, 0x01, 0x00, 0x08, 0x00, 0x06, 0x00, 0x01, 0x00, 0x02, 0x00, 0x03 };
	uint8_t packet[64];

	le_fresh(&le);
	for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		uint8_t parameters[16] = { 0 };
		unsigned n = command(packet, commands[i].op, parameters, commands[i].length);

		CHECK(bt_le_tx(&le, packet, n, BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    outlen == 0 && le_sent_count == 0 && bt_opcode(packet, n) == commands[i].op,
		    "0x%04x passes", (unsigned)commands[i].op);
	}
	for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); i++) {
		packet[0] = BT_H4_EVENT;
		packet[1] = events[i].event;
		packet[2] = events[i].length;
		memset(packet + 3, 0, events[i].length);
		CHECK(bt_le_rx(&le, packet, 3u + events[i].length, BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    outlen == 0, "event 0x%02x passes", (unsigned)events[i].event);
	}
	CHECK(bt_le_tx(&le, (uint8_t *)acl, sizeof(acl), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS,
	    "ACL (SMP, HID) untouched on the way out");
	{
		uint8_t copy[sizeof(acl)];

		memcpy(copy, acl, sizeof(acl));
		CHECK(bt_le_rx(&le, copy, sizeof(copy), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    memcmp(copy, acl, sizeof(acl)) == 0, "ACL untouched on the way in");
	}
	{
		uint8_t complete[] = { 0x04, 0x0e, 0x04, 0x01, 0x2b, 0x04, 0x00 };

		CHECK(bt_le_rx(&le, complete, sizeof(complete), BT_Q_DEFAULT, out, sizeof(out), &outlen, 0) == BT_LE_PASS &&
		    complete[4] == 0x2b && complete[5] == 0x04, "a classic command's answer passes");
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "lengths", lengths }, { "from_host", from_host }, { "to_the_controller", to_the_controller }, { "erroneous_data_reporting", erroneous_data_reporting },
		{ "legacy_le", legacy_le }, { "vendor_commands", vendor_commands }, { "vendor_events", vendor_events },
		{ "supported_commands", supported_commands }, { "le_commands", le_commands },
		{ "le_advertising", le_advertising }, { "le_edges", le_edges }, { "le_reports", le_reports },
		{ "le_passthrough", le_passthrough },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
