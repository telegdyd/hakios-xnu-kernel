/*
 * Bluetooth: the pure parts of the QCA6490's (WCN6855 / HSP family) firmware handshake and the files it is given --
 * hpbtfw%02x.tlv (rampatch) and hpnv%02x[g].bXX / .bin (NVM). No hardware and no locks: board/bt_qca6490.c makes the
 * commands and changes the NVM here; workbench/bt_qca6490_test.c runs these on a host.
 *
 * This header builds on board/bt_wcn6750_qca.h for the protocol shared with the WCN6750 (Qualcomm's TLV firmware
 * download):
 *   - bt_qca_identify() says what a file is (TLV patch, NVM of type 2 or of type 4 around one, or an ELF patch) and,
 *     for a TLV patch, its download mode and versions;
 *   - bt_qca_segment() makes the 243-byte 0xfc00/0x1e segment commands, bt_qca_segments() counts them, and
 *     bt_qca_answered(mode, size, number) says whether the controller answers that segment (the last always is, and
 *     in mode 3 -- BT_QCA_NO_EITHER -- no other is);
 *   - bt_qca_segment_answer() says whether an event takes or refuses a segment, bt_qca_answer() finds the answer to a
 *     vendor sub-command in a Command Complete or vendor event, bt_qca_version_answer() reads the version answer
 *     (0xfc00/0x19), bt_qca_command() makes any H4 command, and bt_qca_rom_digits() takes the two hex digits of a
 *     ROM version.
 * That header and board/bt_qca.h define the same static inline names, so include this one and not that one (see the
 * check below).
 *
 * Added here for the QCA6490:
 *   - the other EDL sub-commands and HCI opcodes it uses (board ID 0x23, build label 0x20, EDL write BD address
 *     0xfc14, HCI_Reset, HCI_Read_BD_ADDR), the full set of baud codes, and bt_qca6490_baud_code();
 *   - bt_qca6490_rom_digits() and bt_qca6490_is_gf(): the HSP family's GF mask ((soc & 0xff00) == 0x1200) selects the
 *     "g" NVM family;
 *   - bt_qca6490_board_id_answer() (0xfc00/0x23) and bt_qca6490_build_label_answer() (0xfc00/0x20);
 *   - bt_qca6490_nvm_name() and bt_qca6490_rampatch_name(): the file names from the ROM and board ID;
 *   - bt_qca6490_nvm_fit(): the NVM changed for this host -- its address (tag 2), UART speed and in-band sleep (tag
 *     17), deep sleep (tag 27), and optionally the Wi-Fi 5 GHz coexistence bit (tag 161).
 *
 * Privacy (FACTS R6): the Bluetooth address is never put into the said text. Tag 2 says only changed/unchanged.
 */
#ifndef BOARD_BT_QCA6490_QCA_H
#define BOARD_BT_QCA6490_QCA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>    /* snprintf */
#else
#include <stdio.h>
#endif

/* (board/bt_qca.h defines the same static inline names as bt_wcn6750_qca.h; do not mix them with this header) */
#if defined(BOARD_BT_QCA_H)
#error "bt_qca6490_qca.h includes bt_wcn6750_qca.h: include this header, not board/bt_qca.h, in the same file"
#endif
#include "bt_wcn6750_qca.h"

/* More sub-commands of the EDL vendor command 0xfc00 (BT_QCA_VERSION_REQUEST and BT_QCA_PATCH_CONFIG are above) */
#define BT_QCA_BOARD_ID_REQUEST   0x23  /* asks for the board ID (btqca.c qca_read_fw_board_id) */
#define BT_QCA_BUILD_INFO_REQUEST 0x20  /* asks for the firmware's build label (btqca.c qca_read_fw_build_info) */

/* Commands outside 0xfc00 that the QCA6490 bring-up or identity uses */
#define BT_QCA_WRITE_BD_ADDR_OPCODE 0xfc14u /* EDL write BD address: 6 bytes in display/network order (Linux baswap) */
#define BT_QCA_LOGGING_SUB_OP       0x14u   /* 0xfc17's parameter: 0x14, then 0 */
#define BT_QCA_HCI_RESET            0x0c03u /* HCI_Reset */
#define BT_QCA_HCI_READ_BD_ADDR     0x1009u /* HCI_Read_BD_ADDR */

/* The NVM tag numbers (an id and a length, 16 bits each, 8 reserved bytes, then the tag's bytes) */
#define BT_QCA_NVM_TAG_BD_ADDR    2     /* the address, least significant byte first */
#define BT_QCA_NVM_TAG_TRANSPORT  17    /* byte 0 bit 7: in-band sleep; byte 1: the UART's baud code */
#define BT_QCA_NVM_TAG_DEEP_SLEEP 27    /* byte 0 bit 0: deep sleep */
#define BT_QCA_NVM_TAG_COEX       161   /* first word bit 17: the Wi-Fi's 5 GHz coexistence (as linux-firmware's file) */

/* The rest of the UART speeds a Qualcomm controller is told by number (btqca.h, enum qca_baudrate). The WCN6750
 * header above has BT_QCA_BAUD_115200 (0), BT_QCA_BAUD_3000000 (14) and BT_QCA_BAUD_3200000 (17). */
#define BT_QCA_BAUD_57600       1
#define BT_QCA_BAUD_38400       2
#define BT_QCA_BAUD_19200       3
#define BT_QCA_BAUD_9600        4
#define BT_QCA_BAUD_230400      5
#define BT_QCA_BAUD_250000      6
#define BT_QCA_BAUD_460800      7
#define BT_QCA_BAUD_500000      8
#define BT_QCA_BAUD_720000      9
#define BT_QCA_BAUD_921600      10
#define BT_QCA_BAUD_1000000     11
#define BT_QCA_BAUD_1250000     12
#define BT_QCA_BAUD_2000000     13
#define BT_QCA_BAUD_1600000     16
#define BT_QCA_BAUD_3500000     18
#define BT_QCA_BAUD_4000000     15

/* The QCA baud code for a UART rate in bit/s, or -1 when the controller has no code for that rate. */
static inline int
bt_qca6490_baud_code(uint32_t baud)
{
	switch (baud) {
	case 9600:
		return BT_QCA_BAUD_9600;
	case 19200:
		return BT_QCA_BAUD_19200;
	case 38400:
		return BT_QCA_BAUD_38400;
	case 57600:
		return BT_QCA_BAUD_57600;
	case 115200:
		return BT_QCA_BAUD_115200;
	case 230400:
		return BT_QCA_BAUD_230400;
	case 250000:
		return BT_QCA_BAUD_250000;
	case 460800:
		return BT_QCA_BAUD_460800;
	case 500000:
		return BT_QCA_BAUD_500000;
	case 720000:
		return BT_QCA_BAUD_720000;
	case 921600:
		return BT_QCA_BAUD_921600;
	case 1000000:
		return BT_QCA_BAUD_1000000;
	case 1250000:
		return BT_QCA_BAUD_1250000;
	case 1600000:
		return BT_QCA_BAUD_1600000;
	case 2000000:
		return BT_QCA_BAUD_2000000;
	case 3000000:
		return BT_QCA_BAUD_3000000;
	case 3200000:
		return BT_QCA_BAUD_3200000;
	case 3500000:
		return BT_QCA_BAUD_3500000;
	case 4000000:
		return BT_QCA_BAUD_4000000;
	default:
		return -1;
	}
}

/* The two hexadecimal digits of the firmware's file names (hpbtfw%02x.tlv, hpnv%02x...), from the ROM version. */
static inline uint8_t
bt_qca6490_rom_digits(const struct bt_qca_version *v)
{
	return bt_qca_rom_digits(v);
}

/* Is this SoC ID the HSP family's GF variant? (QCA_HSP_GF_SOC_ID/MASK: (soc & 0xff00) == 0x1200) */
static inline bool
bt_qca6490_is_gf(uint32_t soc)
{
	return (soc & 0xff00u) == 0x1200u;
}

/*
 * The answer to the board ID request (0xfc00, 0x23), in EVENT (an H4 packet of N bytes): true and *BOARD_ID when it
 * is that answer. A QCA6490/WCN6855 answers with a Command Complete whose return parameters are the status, the
 * request, one byte, and the board ID's high then low byte (btqca.c qca_read_fw_board_id: edl->data[1] << 8 |
 * edl->data[2]; the reference's read_bid: r[3] << 8 | r[4]). The older chips' vendor-event form with the same status,
 * request and data layout is accepted too, as bt_qca_answer() reads it. A board ID of 0 or 0xffff means the default
 * .bin name (bt_qca6490_nvm_name); *BOARD_ID is left as it was when the event is no such answer.
 */
static inline bool
bt_qca6490_board_id_answer(const uint8_t *event, unsigned n, uint16_t *board_id)
{
	uint8_t code = 0xff;
	unsigned at;

	if (event == NULL || board_id == NULL) {
		return false;
	}
	at = bt_qca_answer(event, n, BT_QCA_OPCODE, BT_QCA_BOARD_ID_REQUEST, &code);
	if (at == 0 || code != 0) {
		return false;
	}
	/* at is the answer's unused byte after the status and request; the ID's two bytes follow it. The answer must
	 * own them: at is at most the last parameter byte, and the event is at least through at + 2. */
	if ((unsigned)event[2] < at || n < at + 3u) {
		return false;
	}
	*board_id = (uint16_t)(((unsigned)event[at + 1u] << 8) | (unsigned)event[at + 2u]);
	return true;
}

/*
 * The answer to the build-info request (0xfc00, 0x20), in EVENT (N bytes): true and the build label in LABEL (ROOM
 * bytes) when it is that answer. The answer after the status and request carries the label's length byte and that
 * many bytes. The label is bounded by what the answer really carries (the length byte is cut to it) and by ROOM - 1
 * (a room too small cuts it), is ended with NUL, and has every non-printable byte (outside 0x20..0x7e) changed to
 * '.'. *LENGTH, when not NULL, is the label's bytes written. On false LABEL is "" (when ROOM is not 0).
 */
static inline bool
bt_qca6490_build_label_answer(const uint8_t *event, unsigned n, char *label, unsigned room, unsigned *length)
{
	uint8_t code = 0xff;
	unsigned at, have, count, i;

	if (length != NULL) {
		*length = 0;
	}
	if (label == NULL || room == 0) {
		return false;
	}
	label[0] = 0;
	if (event == NULL) {
		return false;
	}
	at = bt_qca_answer(event, n, BT_QCA_OPCODE, BT_QCA_BUILD_INFO_REQUEST, &code);
	if (at == 0 || code != 0) {
		return false;
	}
	/* at points at the length byte; the answer owns the bytes through event[2] + 2 (the last parameter byte). */
	if ((unsigned)event[2] + 2u < at) {
		return false;
	}
	have = (unsigned)event[2] + 2u - at;
	count = (unsigned)event[at];
	if (count > have) {
		count = have;
	}
	if (count > room - 1u) {
		count = room - 1u;
	}
	for (i = 0; i < count; i++) {
		uint8_t c = event[at + 1u + i];

		label[i] = (c >= 0x20u && c < 0x7fu) ? (char)c : '.';
	}
	label[count] = 0;
	if (length != NULL) {
		*length = count;
	}
	return true;
}

/* Is C the (lower or upper case) hexadecimal digit of V (0..15)? */
static inline bool
bt_qca6490_hex_digit(char c, unsigned v)
{
	char lower = (char)(v < 10u ? '0' + v : 'a' + (v - 10u));
	char upper = (char)(v < 10u ? '0' + v : 'A' + (v - 10u));

	return c == lower || c == upper;
}

/* Does PREFIX (LEN bytes) already end in the two hexadecimal digits of ROM? (e.g. the board's "hpnv21") */
static inline bool
bt_qca6490_prefix_has_rom(const char *prefix, size_t len, uint8_t rom)
{
	return len >= 2 && bt_qca6490_hex_digit(prefix[len - 2], (unsigned)(rom >> 4)) &&
	    bt_qca6490_hex_digit(prefix[len - 1], (unsigned)(rom & 0x0fu));
}

/*
 * The NVM's name, from the firmware family's PREFIX, the ROM's two hex digits, whether the controller is the GF
 * variant, and its board ID:
 *   board ID 0 or 0xffff:  %s%02x%s.bin   (the default file; e.g. hpnv21g.bin)
 *   any other board ID:    %s%02x%s.b%02x (e.g. hpnv21g.b5a, hpnv21g.b10c, hpnv21.b111; %02x is at least two
 *                          digits and longer when the ID needs it)
 * The first %s is PREFIX, the %02x is ROM, and the second %s is "g" for GF, nothing otherwise. PREFIX is the family
 * before the ROM digits ("hpnv"), or may already carry them ("hpnv21", the board's nvm-prefix), in which case ROM's
 * digits are not added again. Returns the name's length (without the NUL), or -1 when OUT is NULL, SIZE is 0, or the
 * name does not fit (OUT is still NUL-terminated when SIZE is not 0).
 */
static inline int
bt_qca6490_nvm_name(char *out, size_t size, const char *prefix, uint8_t rom, bool gf, uint16_t board_id)
{
	const char *g = gf ? "g" : "";
	int wrote;

	if (out == NULL || size == 0 || prefix == NULL) {
		return -1;
	}
	if (bt_qca6490_prefix_has_rom(prefix, strlen(prefix), rom)) {
		if (board_id == 0u || board_id == 0xffffu) {
			wrote = snprintf(out, size, "%s%s.bin", prefix, g);
		} else {
			wrote = snprintf(out, size, "%s%s.b%02x", prefix, g, (unsigned)board_id);
		}
	} else {
		if (board_id == 0u || board_id == 0xffffu) {
			wrote = snprintf(out, size, "%s%02x%s.bin", prefix, (unsigned)rom, g);
		} else {
			wrote = snprintf(out, size, "%s%02x%s.b%02x", prefix, (unsigned)rom, g, (unsigned)board_id);
		}
	}
	if (wrote < 0 || (size_t)wrote >= size) {
		return -1;
	}
	return wrote;
}

/* The rampatch's name, hpbtfw%02x.tlv, from the ROM's two hex digits. Returns its length, or -1 as bt_qca6490_nvm_name. */
static inline int
bt_qca6490_rampatch_name(char *out, size_t size, uint8_t rom)
{
	char tmp[16];
	int wrote;

	if (out == NULL || size == 0) {
		return -1;
	}
	wrote = snprintf(tmp, sizeof(tmp), "hpbtfw%02x.tlv", (unsigned)rom);
	if (wrote < 0 || (size_t)wrote >= sizeof(tmp)) {
		return -1;
	}
	if (size <= (size_t)wrote) {
		memcpy(out, tmp, size - 1);
		out[size - 1] = '\0';
		return -1;
	}
	memcpy(out, tmp, (size_t)wrote + 1);
	return wrote;
}

/*
 * Where the tags of an NVM are: AT (4 for a type 2 TLV, 8 for the first type 2 TLV inside a type 4 set) and their
 * LENGTH. True when the header is an NVM this header understands and its declared length fits the file; false
 * otherwise. No tag is looked at.
 */
static inline bool
bt_qca6490_nvm_layout(const uint8_t *nvm, uint32_t size, uint32_t *at, uint32_t *length)
{
	uint32_t word, len, outer;

	if (nvm == NULL || at == NULL || length == NULL || size < 4u) {
		return false;
	}
	word = bt_qca_le32(nvm);
	len = word >> 8;
	*at = 4;
	if ((word & 0xffu) == 4u) {
		if (size < 8u || len < 4u || len > size - 4u) {
			return false;
		}
		outer = len;
		word = bt_qca_le32(nvm + 4);
		len = word >> 8;
		*at = 8;
		if (len > outer - 4u || len > size - 8u) {
			return false;
		}
	}
	if ((word & 0xffu) != 2u || len > size - *at) {
		return false;
	}
	*length = len;
	return true;
}

/*
 * The NVM, NVM (SIZE bytes, a copy that may be changed), made fit for this host: tag 2 (the address) gets ADDRESS's
 * 6 bytes (display/network order, as Darwin writes it) least significant byte first -- NULL leaves the tag as it is;
 * tag 17 (transport) gets byte 1 = BAUD_CODE and byte 0 bit 7 set when IBS is true, clear when false; tag 27 (deep
 * sleep) gets byte 0 bit 0 set when IBS is true, clear when false; and, only when CLEAR_COEX is true, tag 161 has bit
 * 17 of its first little-endian word cleared (the Wi-Fi 5 GHz coexistence bit, as on the WCN6750). Other bits of those
 * bytes are kept. A tag shorter than the bytes named above is left as it is. A TLV type 2 or a type 4 around a type 2
 * is accepted. What was changed is written into SAID (ROOM bytes; tag 2 says only changed/unchanged, never an
 * address byte). Returns the number of tags changed, or -1 when the file is not an NVM this understands (a malformed
 * or truncated one included) -- and then NVM is not changed: every tag is checked before the first is changed.
 */
static inline int
bt_qca6490_nvm_fit(uint8_t *nvm, uint32_t size, uint8_t baud_code, const uint8_t address[6], bool ibs, bool clear_coex,
    char *said, unsigned room)
{
	uint32_t at = 4, length = 0, i = 0;
	int changed = 0;
	unsigned used = 0;

	if (said != NULL && room != 0) {
		said[0] = 0;
	}
	if (!bt_qca6490_nvm_layout(nvm, size, &at, &length)) {
		return -1;
	}
	/* Every tag's bounds first: a bad tag later must leave the whole buffer as it came. */
	while (i + 12u <= length) {
		const uint8_t *tag = nvm + at + i;
		uint32_t n = (uint32_t)tag[2] | (uint32_t)tag[3] << 8;

		if (n > length - i - 12u) {
			return -1;
		}
		i += 12u + n;
	}
	i = 0;
	while (i + 12u <= length) {
		uint8_t *tag = nvm + at + i;
		uint16_t id = (uint16_t)(tag[0] | tag[1] << 8);
		uint16_t n = (uint16_t)(tag[2] | tag[3] << 8);
		uint8_t *data = tag + 12;

		if (id == BT_QCA_NVM_TAG_BD_ADDR && n == 6 && address != NULL) {
			uint8_t before[6];
			bool differs;
			unsigned k;

			memcpy(before, data, 6);
			for (k = 0; k < 6; k++) {
				data[k] = address[5u - k];      /* (the NVM has it least significant byte first) */
			}
			differs = memcmp(before, data, 6) != 0;
			if (differs) {
				changed++;
			}
			if (said != NULL && used < room) {
				used += (unsigned)snprintf(said + used, room - used, "tag 2 (address) %s; ",
				    differs ? "changed" : "unchanged");
			}
		} else if (id == BT_QCA_NVM_TAG_TRANSPORT && n >= 2) {
			uint8_t before0 = data[0], before1 = data[1];

			if (ibs) {
				data[0] |= 0x80u;
			} else {
				data[0] &= (uint8_t)~0x80u;
			}
			data[1] = baud_code;
			if (data[0] != before0 || data[1] != before1) {
				changed++;
			}
			if (said != NULL && used < room) {
				used += (unsigned)snprintf(said + used, room - used,
				    "tag 17 (transport) %02x %02x -> %02x %02x; ", before0, before1, data[0], data[1]);
			}
		} else if (id == BT_QCA_NVM_TAG_DEEP_SLEEP && n >= 1) {
			uint8_t before = data[0];

			if (ibs) {
				data[0] |= 0x01u;
			} else {
				data[0] &= (uint8_t)~0x01u;
			}
			if (data[0] != before) {
				changed++;
			}
			if (said != NULL && used < room) {
				used += (unsigned)snprintf(said + used, room - used, "tag 27 (deep sleep) %02x -> %02x; ",
				    before, data[0]);
			}
		} else if (id == BT_QCA_NVM_TAG_COEX && n >= 4 && clear_coex) {
			uint32_t before = bt_qca_le32(data);
			uint32_t after = before & ~(1u << 17);

			data[2] = (uint8_t)(after >> 16);
			if (after != before) {
				changed++;
			}
			if (said != NULL && used < room) {
				used += (unsigned)snprintf(said + used, room - used,
				    "tag 161 %#x -> %#x (bit 17: the Wi-Fi's 5 GHz); ", before, after);
			}
		}
		i += 12u + (uint32_t)n;
	}
	return changed;
}

#endif /* BOARD_BT_QCA6490_QCA_H */
