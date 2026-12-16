/*
 * Host tests of the pure parts of the QCA6490's firmware handshake (drivers/board/bt_qca6490_qca.h): the version and
 * board ID answers, the firmware file names, the NVM made fit for this host, and the TLV download the header shares
 * with the WCN6750's (drivers/board/bt_wcn6750_qca.h).
 *
 *   bt_qca6490_test SCENARIO
 */
#include "fakekernel.h"
#include "board/bt_qca6490_qca.h"

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* A TLV file of TYPE whose LENGTH bytes after the header word are simple filler. */
static uint32_t
tlv(uint8_t *file, uint8_t type, uint32_t length)
{
	file[0] = type;
	file[1] = (uint8_t)length;
	file[2] = (uint8_t)(length >> 8);
	file[3] = (uint8_t)(length >> 16);
	for (uint32_t i = 0; i < length; i++) {
		file[4 + i] = (uint8_t)(i * 13 + 5);
	}
	return 4 + length;
}

/*
 * An NVM of four tags as the phone's hpnv21g.bin has them (tag 2 the address, 17 the transport, 27 deep sleep, 161
 * the Wi-Fi coexistence word), with and without the type 4 outer header. Tag 2 is the firmware's placeholder, tag
 * 17's in-band-sleep bit is clear with baud code 0x11 (3.2 Mbaud), tag 27's deep-sleep bit is clear, and tag 161's
 * bit 17 is set.
 */
static unsigned
make_nvm(uint8_t *nvm, int set)
{
	static const uint8_t tag2[] = { 0xad, 0x5a, 0x00, 0x00, 0x90, 0x64 };
	static const uint8_t tag17[] = { 0x15, 0x11, 0x22, 0x00, 0x2e, 0x00 };
	static const uint8_t tag27[] = { 0x00, 0x01, 0x0a, 0x28 };
	static const uint8_t tag161[] = { 0x01, 0xf0, 0x0f, 0x00, 0x09, 0x00 };
	const struct { uint16_t id; const uint8_t *data; uint16_t n; } tags[] = { { 2, tag2, 6 }, { 17, tag17, 6 },
	    { 27, tag27, 4 }, { 161, tag161, 6 } };
	unsigned at = set ? 8u : 4u, length = 0;

	for (unsigned t = 0; t < sizeof(tags) / sizeof(tags[0]); t++) {
		uint8_t *p = nvm + at + length;

		memset(p, 0, 12);
		p[0] = (uint8_t)tags[t].id;
		p[2] = (uint8_t)tags[t].n;
		memcpy(p + 12, tags[t].data, tags[t].n);
		length += 12 + tags[t].n;
	}
	if (set) {
		uint32_t outer = (length + 4) << 8 | 4;

		memcpy(nvm, &outer, 4);
	}
	{
		uint32_t word = length << 8 | 2;

		memcpy(nvm + at - 4, &word, 4);
	}
	return at + length;
}

/* The version answer (0xfc00, 0x19): a Command Complete with the QCA6490's product, ROM 0x0201, GF SoC, and the old
 * vendor-event form. */
static void
version(void)
{
	static const uint8_t answer[] = { 0x04, 0x0e, 0x12, 0x01, 0x00, 0xfc, 0x00, 0x19, 0x0c, 0x13, 0x00, 0x00, 0x00,
	    0x61, 0x4c, 0x01, 0x02, 0x11, 0x12, 0x0c, 0x40 };
	static const uint8_t vse[] = { 0x04, 0xff, 0x0e, 0x00, 0x19, 0x13, 0x00, 0x00, 0x00, 0x61, 0x4c, 0x01, 0x02,
	    0x11, 0x12, 0x0c, 0x40 };
	struct bt_qca_version v = { 0 }, w = { 0 };

	CHECK(sizeof(answer) == 21, "the answer's length: %u", (unsigned)sizeof(answer));
	CHECK(bt_qca_version_answer(answer, sizeof(answer), &v), "the QCA6490's version answer");
	CHECK(v.product == 0x13u && v.patch == 0x4c61u && v.rom == 0x0201u && v.soc_id == 0x400c1211u,
	    "product %#x patch %#x rom %#x soc %#x", v.product, v.patch, v.rom, v.soc_id);
	CHECK(bt_qca6490_rom_digits(&v) == 0x21u, "hpbtfw21.tlv, hpnv21*: %#x", bt_qca6490_rom_digits(&v));
	CHECK(bt_qca6490_is_gf(v.soc_id), "0x400c1211 is the GF SoC");
	CHECK(!bt_qca6490_is_gf(0x400c0d11u), "0x400c0d11 is not");
	CHECK(!bt_qca6490_is_gf(0x400c1311u), "0x400c1311 is not (the mask is only 0xff00)");
	CHECK(bt_qca6490_is_gf(0x400c1212u), "the low byte is not part of the GF test");
	CHECK(!bt_qca_version_answer(answer, sizeof(answer) - 1, &v), "cut short");
	CHECK(bt_qca_version_answer(vse, sizeof(vse), &w), "the vendor-event form");
	CHECK(w.product == 0x13u && w.patch == 0x4c61u && w.rom == 0x0201u && w.soc_id == 0x400c1211u,
	    "vendor event: product %#x patch %#x rom %#x soc %#x", w.product, w.patch, w.rom, w.soc_id);
}

/* The board ID answer (0xfc00, 0x23): the Command Complete's board ID bytes high then low, 0 and 0xffff for the
 * default NVM, and the vendor-event form. */
static void
board_id(void)
{
	static const uint8_t bid005a[] = { 0x04, 0x0e, 0x08, 0x01, 0x00, 0xfc, 0x00, 0x23, 0x00, 0x00, 0x5a };
	static const uint8_t bid010c[] = { 0x04, 0x0e, 0x08, 0x01, 0x00, 0xfc, 0x00, 0x23, 0x00, 0x01, 0x0c };
	static const uint8_t bid0000[] = { 0x04, 0x0e, 0x08, 0x01, 0x00, 0xfc, 0x00, 0x23, 0x00, 0x00, 0x00 };
	static const uint8_t bidffff[] = { 0x04, 0x0e, 0x08, 0x01, 0x00, 0xfc, 0x00, 0x23, 0x00, 0xff, 0xff };
	static const uint8_t vse[] = { 0x04, 0xff, 0x05, 0x00, 0x23, 0x00, 0x01, 0x0c };
	static const uint8_t vse_bad[] = { 0x04, 0xff, 0x05, 0x01, 0x23, 0x00, 0x01, 0x0c };
	static const uint8_t status[] = { 0x04, 0x0e, 0x08, 0x01, 0x00, 0xfc, 0x01, 0x23, 0x00, 0x00, 0x5a };
	static const uint8_t other[] = { 0x04, 0x0e, 0x08, 0x01, 0x00, 0xfc, 0x00, 0x19, 0x00, 0x00, 0x5a };
	static const uint8_t shortlen[] = { 0x04, 0x0e, 0x07, 0x01, 0x00, 0xfc, 0x00, 0x23, 0x00, 0x00, 0x5a };
	uint16_t bid = 0xdead;

	CHECK(bt_qca6490_board_id_answer(bid005a, sizeof(bid005a), &bid) && bid == 0x005au, "0x005a: %#x", bid);
	CHECK(bt_qca6490_board_id_answer(bid010c, sizeof(bid010c), &bid) && bid == 0x010cu, "0x010c: %#x", bid);
	CHECK(bt_qca6490_board_id_answer(bid0000, sizeof(bid0000), &bid) && bid == 0x0000u, "0: %#x", bid);
	CHECK(bt_qca6490_board_id_answer(bidffff, sizeof(bidffff), &bid) && bid == 0xffffu, "0xffff: %#x", bid);
	CHECK(sizeof(bid005a) == 11, "the answer's length: %u", (unsigned)sizeof(bid005a));
	CHECK(bt_qca6490_board_id_answer(vse, sizeof(vse), &bid) && bid == 0x010cu, "vendor event: %#x", bid);

	bid = 0xdead;
	CHECK(!bt_qca6490_board_id_answer(vse_bad, sizeof(vse_bad), &bid) && bid == 0xdead, "vendor event, an error");
	CHECK(!bt_qca6490_board_id_answer(status, sizeof(status), &bid) && bid == 0xdead, "status not 0");
	CHECK(!bt_qca6490_board_id_answer(other, sizeof(other), &bid) && bid == 0xdead, "another request's answer");
	CHECK(!bt_qca6490_board_id_answer(shortlen, sizeof(shortlen), &bid) && bid == 0xdead,
	    "the length field ends before the board ID");
	CHECK(!bt_qca6490_board_id_answer(bid005a, sizeof(bid005a) - 1, &bid) && bid == 0xdead, "cut short");
	CHECK(!bt_qca6490_board_id_answer(bid005a, sizeof(bid005a), NULL), "no place for the ID");
	CHECK(!bt_qca6490_board_id_answer(NULL, sizeof(bid005a), &bid), "no event");
}

/* The build label answer (0xfc00, 0x20): the length byte, the bytes it covers, non-printables made '.', and every
 * buffer and length bound kept. */
static void
build_label(void)
{
	static const uint8_t answer[] = { 0x04, 0x0e, 0x0e, 0x01, 0x00, 0xfc, 0x00, 0x20, 0x08,
	    'B', 'T', 'F', 'W', 0x01, '2', 0x7f, '1' };
	static const uint8_t status[] = { 0x04, 0x0e, 0x0e, 0x01, 0x00, 0xfc, 0x01, 0x20, 0x08,
	    'B', 'T', 'F', 'W', 0x01, '2', 0x7f, '1' };
	static const uint8_t vse[] = { 0x04, 0xff, 0x06, 0x00, 0x20, 0x03, 'H', 'S', 'P' };
	uint8_t event[sizeof(answer)], big[sizeof(answer)], short_answer[] = { 0x04, 0x0e, 0x05, 0x01, 0x00, 0xfc,
	    0x00, 0x20 }, empty[] = { 0x04, 0x0e, 0x06, 0x01, 0x00, 0xfc, 0x00, 0x20, 0x00 };
	char label[32], small[4];
	unsigned length = 0xffffu;

	CHECK(sizeof(answer) == 17, "the answer's length: %u", (unsigned)sizeof(answer));
	CHECK(bt_qca6490_build_label_answer(answer, sizeof(answer), label, sizeof(label), &length), "the build label");
	CHECK(length == 8 && strcmp(label, "BTFW.2.1") == 0, "length %u, \"%s\"", length, label);

	/* A length byte past what the answer carries is cut to the answer; room cuts it further. */
	memcpy(big, answer, sizeof(answer));
	big[8] = 0xff;
	length = 0;
	CHECK(bt_qca6490_build_label_answer(big, sizeof(big), label, sizeof(label), &length) && length == 8 &&
	    strcmp(label, "BTFW.2.1") == 0, "a length byte past the answer: %u \"%s\"", length, label);
	length = 0;
	CHECK(bt_qca6490_build_label_answer(answer, sizeof(answer), small, sizeof(small), &length) && length == 3 &&
	    strcmp(small, "BTF") == 0, "a small buffer: %u \"%s\"", length, small);
	CHECK(bt_qca6490_build_label_answer(answer, sizeof(answer), label, sizeof(label), NULL) &&
	    strcmp(label, "BTFW.2.1") == 0, "no length asked for");
	CHECK(bt_qca6490_build_label_answer(vse, sizeof(vse), label, sizeof(label), &length) && length == 3 &&
	    strcmp(label, "HSP") == 0, "the vendor-event form: %u \"%s\"", length, label);
	CHECK(bt_qca6490_build_label_answer(empty, sizeof(empty), label, sizeof(label), &length) && length == 0 &&
	    label[0] == 0, "an empty label: %u \"%s\"", length, label);

	length = 0xffffu;
	label[0] = 'x';
	CHECK(!bt_qca6490_build_label_answer(status, sizeof(status), label, sizeof(label), &length) && length == 0 &&
	    label[0] == 0, "status not 0");
	memcpy(event, answer, sizeof(answer));
	event[7] = 0x19;
	CHECK(!bt_qca6490_build_label_answer(event, sizeof(event), label, sizeof(label), &length), "another request");
	CHECK(!bt_qca6490_build_label_answer(answer, sizeof(answer) - 1, label, sizeof(label), &length), "cut short");
	CHECK(!bt_qca6490_build_label_answer(short_answer, sizeof(short_answer), label, sizeof(label), &length) &&
	    length == 0 && label[0] == 0, "no room for the length byte");
	CHECK(!bt_qca6490_build_label_answer(answer, sizeof(answer), NULL, sizeof(label), &length), "no label buffer");
	CHECK(!bt_qca6490_build_label_answer(answer, sizeof(answer), label, 0, &length) && length == 0,
	    "no room for the label");
	CHECK(!bt_qca6490_build_label_answer(NULL, sizeof(answer), label, sizeof(label), &length), "no event");
}

/* The rampatch and NVM names: the ROM's digits, the GF "g", and the board ID in minimal hex. */
static void
names(void)
{
	char name[32];

	CHECK(bt_qca6490_rampatch_name(name, sizeof(name), 0x21) == 12 && strcmp(name, "hpbtfw21.tlv") == 0,
	    "rampatch: %s", name);
	CHECK(bt_qca6490_rampatch_name(name, 8, 0x21) == -1 && name[7] == 0, "rampatch, no room: \"%s\"", name);
	CHECK(bt_qca6490_rampatch_name(NULL, sizeof(name), 0x21) == -1, "rampatch, no buffer");

	CHECK(bt_qca6490_nvm_name(name, sizeof(name), "hpnv", 0x21, true, 0x005a) == 11 &&
	    strcmp(name, "hpnv21g.b5a") == 0, "GF, 0x5a: %s", name);
	CHECK(bt_qca6490_nvm_name(name, sizeof(name), "hpnv21", 0x21, true, 0x005a) == 11 &&
	    strcmp(name, "hpnv21g.b5a") == 0, "a prefix with the ROM digits: %s", name);
	CHECK(bt_qca6490_nvm_name(name, sizeof(name), "hpnv", 0x21, true, 0x010c) == 12 &&
	    strcmp(name, "hpnv21g.b10c") == 0, "GF, 0x10c: %s", name);
	CHECK(bt_qca6490_nvm_name(name, sizeof(name), "hpnv", 0x21, true, 0xffff) == 11 &&
	    strcmp(name, "hpnv21g.bin") == 0, "GF, 0xffff: %s", name);
	CHECK(bt_qca6490_nvm_name(name, sizeof(name), "hpnv", 0x21, true, 0x0000) == 11 &&
	    strcmp(name, "hpnv21g.bin") == 0, "GF, 0: %s", name);
	CHECK(bt_qca6490_nvm_name(name, sizeof(name), "hpnv", 0x21, false, 0x0111) == 11 &&
	    strcmp(name, "hpnv21.b111") == 0, "non-GF, 0x111: %s", name);
	CHECK(bt_qca6490_nvm_name(name, sizeof(name), "hpnv", 0x21, false, 0xffff) == 10 &&
	    strcmp(name, "hpnv21.bin") == 0, "non-GF, 0xffff: %s", name);
	CHECK(bt_qca6490_nvm_name(name, sizeof(name), "hpnv", 0x20, true, 0x0000) == 11 &&
	    strcmp(name, "hpnv20g.bin") == 0, "another ROM: %s", name);
	CHECK(bt_qca6490_nvm_name(name, 8, "hpnv", 0x21, true, 0x005a) == -1 && name[7] == 0,
	    "no room: \"%s\"", name);
	CHECK(bt_qca6490_nvm_name(NULL, sizeof(name), "hpnv", 0x21, true, 0x005a) == -1, "no buffer");
	CHECK(bt_qca6490_nvm_name(name, sizeof(name), NULL, 0x21, true, 0x005a) == -1, "no prefix");
}

/* The NVM made fit: the address reversed, the baud byte and the two in-band and deep-sleep bits as asked, the
 * coexistence bit only when asked, the count, and said without an address; type 2 and type 4; malformed files. */
static void
nvm_fit(void)
{
	static const uint8_t address[6] = { 0x02, 0x52, 0x44, 0x57, 0x00, 0x02 };
	static const uint8_t address_le[6] = { 0x02, 0x00, 0x57, 0x44, 0x52, 0x02 };
	static const uint8_t placeholder_le[6] = { 0xad, 0x5a, 0x00, 0x00, 0x90, 0x64 };
	char said[256];

	for (int set = 0; set < 2; set++) {
		uint8_t nvm[128] = { 0 };
		unsigned size = make_nvm(nvm, set), at = set ? 8u : 4u;
		uint8_t *t2 = nvm + at + 12, *t17 = nvm + at + 30, *t27 = nvm + at + 48, *t161 = nvm + at + 64;
		int changed;

		changed = bt_qca6490_nvm_fit(nvm, size, BT_QCA_BAUD_3000000, address, true, true, said, sizeof(said));
		CHECK(changed == 4, "type %d, all on: %d tags changed (%s)", set ? 4 : 2, changed, said);
		CHECK(bt_qca_identify(nvm, size).kind == BT_QCA_NVM, "still an NVM");
		CHECK(memcmp(t2, address_le, 6) == 0, "the address least significant byte first");
		CHECK(t17[0] == 0x95 && t17[1] == BT_QCA_BAUD_3000000, "tag 17: IBS on and 3 Mbaud: %02x %02x", t17[0],
		    t17[1]);
		CHECK(t27[0] == 0x01, "tag 27: deep sleep on: %02x", t27[0]);
		CHECK(t161[0] == 0x01 && t161[1] == 0xf0 && t161[2] == 0x0d && t161[3] == 0x00,
		    "tag 161: bit 17 clear, the rest kept");
		CHECK(strstr(said, "tag 2 (address) changed") != NULL, "tag 2 said, without its bytes: %s", said);
		CHECK(strstr(said, "02:52:44:57:00:02") == NULL && strstr(said, "64:90:00:00:5a:ad") == NULL &&
		    strstr(said, "02:00:57:44:52:02") == NULL && strstr(said, "ad:5a:00:00:90:64") == NULL,
		    "no colon-separated address in said: %s", said);
		CHECK(strstr(said, "02 00 57 44 52 02") == NULL && strstr(said, "ad 5a 00 00 90 64") == NULL,
		    "no little-endian address bytes in said: %s", said);
		CHECK(strstr(said, "025244570002") == NULL && strstr(said, "020057445202") == NULL &&
		    strstr(said, "ad5a00009064") == NULL && strstr(said, "649000005aad") == NULL,
		    "no address bytes run together in said: %s", said);

		changed = bt_qca6490_nvm_fit(nvm, size, BT_QCA_BAUD_3000000, address, true, true, said, sizeof(said));
		CHECK(changed == 0, "fit again: %d changed (%s)", changed, said);

		/* clear_coex false: tag 161 is left, and is not said. */
		memset(nvm, 0, sizeof(nvm));
		size = make_nvm(nvm, set);
		changed = bt_qca6490_nvm_fit(nvm, size, BT_QCA_BAUD_3000000, address, true, false, said, sizeof(said));
		CHECK(changed == 3, "type %d, clear_coex false: %d changed (%s)", set ? 4 : 2, changed, said);
		CHECK(t161[2] == 0x0f, "tag 161 bit 17 left: %02x", t161[2]);
		CHECK(strstr(said, "tag 161") == NULL, "tag 161 not said: %s", said);

		/* IBS false clears tag 17's bit 7 and tag 27's bit 0, and keeps the other bits. */
		memset(nvm, 0, sizeof(nvm));
		size = make_nvm(nvm, set);
		memcpy(nvm + at + 12, address_le, 6);
		nvm[at + 30] = 0x95;
		nvm[at + 48] = 0x01;
		nvm[at + 64 + 2] = 0x0d;
		changed = bt_qca6490_nvm_fit(nvm, size, BT_QCA_BAUD_3000000, address, false, true, said, sizeof(said));
		CHECK(changed == 2, "type %d, IBS off: %d changed (%s)", set ? 4 : 2, changed, said);
		CHECK(nvm[at + 30] == 0x15, "tag 17: bit 7 clear, the rest kept: %02x", nvm[at + 30]);
		CHECK(nvm[at + 48] == 0x00, "tag 27: bit 0 clear: %02x", nvm[at + 48]);
		CHECK(strstr(said, "tag 2 (address) unchanged") != NULL, "the unchanged address said as such: %s", said);

		/* No address: tag 2 is left alone. */
		memset(nvm, 0, sizeof(nvm));
		size = make_nvm(nvm, set);
		changed = bt_qca6490_nvm_fit(nvm, size, BT_QCA_BAUD_115200, NULL, false, false, said, sizeof(said));
		CHECK(changed == 1, "type %d, no address: %d changed (%s)", set ? 4 : 2, changed, said);
		CHECK(nvm[at + 30] == 0x15 && nvm[at + 31] == BT_QCA_BAUD_115200, "tag 17 baud 115200: %02x %02x",
		    nvm[at + 30], nvm[at + 31]);
		CHECK(nvm[at + 12] == 0xad && nvm[at + 17] == 0x64, "tag 2 untouched");
		{
			uint8_t old[6];

			memcpy(old, nvm + at + 12, 6);
			changed = bt_qca6490_nvm_fit(nvm, size, BT_QCA_BAUD_115200, address, false, false, said,
			    sizeof(said));
			CHECK(changed == 1 && memcmp(old, placeholder_le, 6) == 0 &&
			    memcmp(nvm + at + 12, address_le, 6) == 0, "the placeholder address replaced: %d (%s)", changed,
			    said);
		}

		/* A malformed last tag: -1, and nothing before it changed. */
		{
			uint8_t bad[128], before[128];

			memset(bad, 0, sizeof(bad));
			size = make_nvm(bad, set);
			bad[at + 52 + 2] = 0xff;        /* tag 161's length past the NVM's */
			bad[at + 52 + 3] = 0x00;
			memcpy(before, bad, size);
			changed = bt_qca6490_nvm_fit(bad, size, BT_QCA_BAUD_3000000, address, true, true, said,
			    sizeof(said));
			CHECK(changed == -1, "type %d, a truncated last tag: %d", set ? 4 : 2, changed);
			CHECK(memcmp(bad, before, size) == 0, "nothing changed on -1");
			CHECK(said[0] == 0, "said empty on -1: %s", said);
		}
		/* A said buffer too small for the messages is still ended. */
		{
			char tiny_said[8];

			memset(nvm, 0, sizeof(nvm));
			size = make_nvm(nvm, set);
			changed = bt_qca6490_nvm_fit(nvm, size, BT_QCA_BAUD_3000000, address, true, true, tiny_said,
			    sizeof(tiny_said));
			CHECK(changed == 4 && tiny_said[sizeof(tiny_said) - 1] == 0, "a tiny said buffer: %d \"%s\"", changed,
			    tiny_said);
		}
		/* No said at all. */
		{
			memset(nvm, 0, sizeof(nvm));
			size = make_nvm(nvm, set);
			changed = bt_qca6490_nvm_fit(nvm, size, BT_QCA_BAUD_3000000, address, true, true, NULL, 0);
			CHECK(changed == 4, "type %d, no said: %d changed", set ? 4 : 2, changed);
		}
	}
	{
		uint8_t bad[128], small[4] = { 0 };
		unsigned size;
		char said[32];

		memset(bad, 0, sizeof(bad));
		size = make_nvm(bad, 0);
		bad[1] = 0xff;            /* the outer TLV's length past the file */
		bad[2] = 0xff;
		bad[3] = 0xff;
		CHECK(bt_qca6490_nvm_fit(bad, size, 0, NULL, false, false, said, sizeof(said)) == -1,
		    "a length past the file");
		memset(bad, 0, sizeof(bad));
		size = make_nvm(bad, 0);
		bad[0] = 3;               /* not type 2 */
		CHECK(bt_qca6490_nvm_fit(bad, size, 0, NULL, false, false, said, sizeof(said)) == -1, "a type not 2");
		memset(bad, 0, sizeof(bad));
		size = make_nvm(bad, 1);
		bad[4] = 3;               /* the inner TLV is not type 2 */
		CHECK(bt_qca6490_nvm_fit(bad, size, 0, NULL, false, false, said, sizeof(said)) == -1,
		    "a set whose inner TLV is not type 2");
		memset(bad, 0, sizeof(bad));
		size = make_nvm(bad, 1);
		bad[1] = 8;               /* the outer type 4's length shorter than its inner TLV */
		CHECK(bt_qca6490_nvm_fit(bad, size, 0, NULL, false, false, said, sizeof(said)) == -1,
		    "a type 4 shorter than its inner TLV");
		CHECK(bt_qca6490_nvm_fit(small, 3, 0, NULL, false, false, said, sizeof(said)) == -1, "too short");
		CHECK(bt_qca6490_nvm_fit(NULL, 100, 0, NULL, false, false, said, sizeof(said)) == -1, "no NVM");
	}
}

/* The TLV download the header shares with the WCN6750's: the patch's mode, its segments, the last answered in mode 3,
 * and the answers to segments. */
static void
tlv_download(void)
{
	static uint8_t file[1024];
	uint8_t command[BT_QCA_COMMAND_MOST];
	static const uint8_t ack_cc[] = { 0x04, 0x0e, 0x05, 0x01, 0x00, 0xfc, 0x00, 0x1e };
	static const uint8_t ack_cc_bad[] = { 0x04, 0x0e, 0x05, 0x01, 0x00, 0xfc, 0x05, 0x1e };
	static const uint8_t ack_vse[] = { 0x04, 0xff, 0x03, 0x00, 0x1e, 0x00 };
	static const uint8_t ack_vse_bad[] = { 0x04, 0xff, 0x03, 0x05, 0x1e, 0x00 };
	static const uint8_t other_request[] = { 0x04, 0x0e, 0x05, 0x01, 0x00, 0xfc, 0x00, 0x19 };
	static const uint8_t version_request[] = { 0x01, 0x00, 0xfc, 0x01, 0x19 };
	uint32_t n;
	struct bt_qca_file f;

	n = tlv(file, 1, sizeof(file) - 4);
	file[4 + 10] = BT_QCA_NO_EITHER;        /* mode 3: only the last segment is answered */
	file[4 + 12] = 0x13;
	file[4 + 13] = 0x00;
	file[4 + 14] = 0x01;
	file[4 + 15] = 0x02;
	file[4 + 16] = 0x61;
	file[4 + 17] = 0x4c;
	f = bt_qca_identify(file, n);
	CHECK(f.kind == BT_QCA_PATCH && f.mode == BT_QCA_NO_EITHER && f.product == 0x0013u && f.rom_build == 0x0201u &&
	    f.patch_version == 0x4c61u, "the patch: kind %d mode %d product %#x ROM %#x patch %#x", f.kind, f.mode,
	    f.product, f.rom_build, f.patch_version);
	CHECK(bt_qca_segments(n) == 5, "%u segments", bt_qca_segments(n));
	for (uint32_t i = 0; i < bt_qca_segments(n); i++) {
		bool last = i + 1 == bt_qca_segments(n);

		CHECK(bt_qca_answered(f.mode, n, i) == last, "mode 3: segment %u answered only when last", i);
		CHECK(bt_qca_answered(BT_QCA_NO_VENDOR_EVENT, n, i) == last, "mode 1: segment %u", i);
		CHECK(bt_qca_answered(BT_QCA_NO_COMPLETE, n, i), "mode 2: segment %u", i);
		CHECK(bt_qca_answered(BT_QCA_ANSWERS_ALL, n, i), "mode 0: segment %u", i);
	}
	{
		unsigned first = bt_qca_segment(command, sizeof(command), file, n, 0);
		unsigned last;

		CHECK(first == 6 + BT_QCA_SEGMENT && command[0] == 1 && command[1] == 0x00 && command[2] == 0xfc &&
		    (unsigned)command[3] == 2u + BT_QCA_SEGMENT && command[4] == BT_QCA_TLV_REQUEST &&
		    (unsigned)command[5] == BT_QCA_SEGMENT, "the first segment (%u)", first);
		CHECK(memcmp(command + 6, file, BT_QCA_SEGMENT) == 0, "the first segment's bytes");
		last = bt_qca_segment(command, sizeof(command), file, n, 4);
		CHECK(last == 6 + (n - 4u * BT_QCA_SEGMENT) && (uint32_t)command[5] == n - 4u * BT_QCA_SEGMENT,
		    "the last segment's length (%u)", last);
		volatile uint32_t past = 5;

		CHECK(bt_qca_segment(command, sizeof(command), file, n, past) == 0, "no segment after the last");
	}
	CHECK(bt_qca_command(command, sizeof(command), BT_QCA_OPCODE, version_request + 4, 1) == 5 &&
	    memcmp(command, version_request, 5) == 0, "the EDL version request command");

	CHECK(bt_qca_segment_answer(ack_cc, sizeof(ack_cc)) == 1, "a Command Complete takes the segment");
	CHECK(bt_qca_segment_answer(ack_cc_bad, sizeof(ack_cc_bad)) == -1, "a Command Complete refuses it");
	CHECK(bt_qca_segment_answer(ack_vse, sizeof(ack_vse)) == 1, "a vendor event takes it");
	CHECK(bt_qca_segment_answer(ack_vse_bad, sizeof(ack_vse_bad)) == -1, "a vendor event refuses it");
	CHECK(bt_qca_segment_answer(other_request, sizeof(other_request)) == 0, "another request's answer is no segment's");

	n = tlv(file, 2, 300);
	CHECK(bt_qca_identify(file, n).kind == BT_QCA_NVM, "a configuration");
	n = tlv(file, 4, 300);
	CHECK(bt_qca_identify(file, n).kind == BT_QCA_NVM, "a set of configurations");
}

/* The protocol constants, and the baud code table. */
static void
protocol(void)
{
	CHECK(BT_QCA_OPCODE == 0xfc00u, "EDL opcode");
	CHECK(BT_QCA_TLV_REQUEST == 0x1e, "TLV request");
	CHECK(BT_QCA_VERSION_REQUEST == 0x19, "version request");
	CHECK(BT_QCA_BOARD_ID_REQUEST == 0x23, "board ID request");
	CHECK(BT_QCA_BUILD_INFO_REQUEST == 0x20, "build info request");
	CHECK(BT_QCA_PATCH_CONFIG == 0x28, "patch config");
	CHECK(BT_QCA_LOGGING_OPCODE == 0xfc17u, "logging off opcode");
	CHECK(BT_QCA_BAUD_OPCODE == 0xfc48u, "baud opcode");
	CHECK(BT_QCA_WRITE_BD_ADDR_OPCODE == 0xfc14u, "EDL write BD address");
	CHECK(BT_QCA_HCI_RESET == 0x0c03u, "HCI_Reset");
	CHECK(BT_QCA_HCI_READ_BD_ADDR == 0x1009u, "HCI_Read_BD_ADDR");
	CHECK(BT_QCA_SEGMENT == 243u, "segment size");
	CHECK(bt_qca6490_baud_code(115200) == BT_QCA_BAUD_115200, "115200");
	CHECK(bt_qca6490_baud_code(921600) == BT_QCA_BAUD_921600, "921600");
	CHECK(bt_qca6490_baud_code(3000000) == BT_QCA_BAUD_3000000, "3000000");
	CHECK(bt_qca6490_baud_code(3200000) == BT_QCA_BAUD_3200000, "3200000");
	CHECK(bt_qca6490_baud_code(12345) == -1, "no such rate");
	CHECK(BT_QCA_ANSWERS_ALL == 0 && BT_QCA_NO_VENDOR_EVENT == 1 && BT_QCA_NO_COMPLETE == 2 &&
	    BT_QCA_NO_EITHER == 3, "the download modes");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "version", version }, { "board_id", board_id }, { "build_label", build_label }, { "names", names },
		{ "nvm_fit", nvm_fit }, { "tlv_download", tlv_download }, { "protocol", protocol },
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
			printf("%d checks, %d failed\n", checks, failures);
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
