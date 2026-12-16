/*
 * Bluetooth between Darwin's bluetoothd and a controller that is not Apple's: H4 packets, and what has to be
 * answered or changed on the way so that bluetoothd, which was written for Broadcom's and Apple's own
 * controllers, takes the controller it finds. Pure: no hardware, no locks; board/bt_host.c does the moving,
 * and a test runs these on a host (workbench/bt_hci_test.c, workbench/bt_wcn6750_test.c).
 *
 * What bluetoothd asks and what its parsers read was found by HakiOS's MediaTek port (hakios-mt6768,
 * redwood_btsk.c / redwood_mtkbt_skel.c) and by the OnePlus Nord 2 port of iOS built on it
 * (frxncyyy/ios-denniz, piece 0721), both under the Apple Public Source License 2.0, from bluetoothd's own
 * code and the phones' logs. Darwin 27's bluetoothd opens the same things (com.apple.uart.sk.bluetooth,
 * "marconi-bt" or "bluetooth", transport-encoding, local-mac-address).
 */
#ifndef BOARD_BT_HCI_H
#define BOARD_BT_HCI_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* H4: a packet's type, then its header; 1 command, 2 ACL data, 3 SCO data, 4 event, 5 ISO data */
#define BT_H4_COMMAND           1
#define BT_H4_ACL               2
#define BT_H4_SCO               3
#define BT_H4_EVENT             4
#define BT_H4_ISO               5
#define BT_H4_MOST              (5 + 0x3fff)    /* the longest packet there is (ISO) */

/* What is answered or changed, a bit each (bt_quirks=, default BT_Q_DEFAULT) */
#define BT_Q_VENDOR             0x01u   /* Broadcom's and Apple's vendor commands (OGF 0x3f) answered done, with the data
                                         * bluetoothd's parsers read after the status; never sent to the controller */
#define BT_Q_ERRDATA            0x02u   /* Read/Write Default Erroneous Data Reporting answered (the controller may not have it:
                                         * bluetoothd's HCI initialisation ends with it, and fails without it) */
#define BT_Q_LE_COMMANDS        0x04u   /* Read Local Supported Commands: the LE commands bluetoothd counts on, and the two above, said */
#define BT_Q_VENDOR_EVENTS      0x08u   /* the controller's own vendor events (0xff) not handed on: bluetoothd takes them for Broadcom's */
#define BT_Q_LEGACY_LE          0x10u   /* LE Read Periodic Advertiser List Size answered: the one extended-advertising command of the
                                         * initialisation, after which a controller may refuse legacy LE scanning (Core 5.x, Vol 4 E 3.1.1) */
#define BT_Q_DEBUG_LOG          0x20u   /* a Qualcomm controller's own log, ACL packets on handle 0x2edc (Linux's hci_qca.c, QCA_DEBUG_HANDLE),
                                         * not handed on: bluetoothd would take them for a connection's data */
#define BT_Q_SCAN               0x40u   /* Broadcom's multi-core LE scan (0xfe37, 0xfe29) carried out as HCI's extended scan
                                         * (0x2041, 0x2042): bt_translate */
#define BT_Q_ADV_ADDRESS        0x80u   /* an advertising set's random address asked for before the set is made kept, and given it once it
                                         * is (bt_adv_*) */
#define BT_Q_LEGACY_LE_CMD      0x100u  /* legacy LE commands carried out as the extended LE commands a controller that has
                                         * taken an extended LE command only accepts (the QCA6490's firmware), the extended
                                         * advertising reports made legacy reports again and the extended-only events left
                                         * out (bt_le_*). Not BT_Q_LEGACY_LE, which is only the one command answered here. */
#define BT_Q_DEFAULT            (BT_Q_VENDOR | BT_Q_ERRDATA | BT_Q_LE_COMMANDS | BT_Q_VENDOR_EVENTS | BT_Q_LEGACY_LE | BT_Q_DEBUG_LOG | \
                                 BT_Q_SCAN | BT_Q_ADV_ADDRESS | BT_Q_LEGACY_LE_CMD)

/* A whole packet's length from its first bytes: 0 while there are too few of them to say, or for a type there is not */
static inline unsigned
bt_h4_length(const uint8_t *b, unsigned have)
{
	if (have < 1) {
		return 0;
	}
	switch (b[0]) {
	case BT_H4_COMMAND:
	case BT_H4_SCO:
		return have >= 4 ? 4u + b[3] : 0;
	case BT_H4_ACL:
		return have >= 5 ? 5u + (b[3] | ((unsigned)b[4] << 8)) : 0;
	case BT_H4_EVENT:
		return have >= 3 ? 3u + b[2] : 0;
	case BT_H4_ISO:
		return have >= 5 ? 5u + ((b[3] | ((unsigned)b[4] << 8)) & 0x3fff) : 0;
	default:
		return 0;
	}
}

/*
 * What a host wrote, a run of bytes in a queue of ROOM: the length of the whole packet at its head; 0 while it is not
 * all there yet; -1 when the run cannot be a host's packets (an event, which only a controller sends; a type there is
 * not; a packet longer than the queue, which would never be whole there) and is to be thrown away.
 */
static inline int
bt_h4_from_host(const uint8_t *q, unsigned have, unsigned room)
{
	unsigned n = bt_h4_length(q, have);

	if (have == 0) {
		return 0;
	}
	if (q[0] == BT_H4_EVENT || (have >= 5 && n == 0) || n > room) {
		return -1;
	}
	return n <= have ? (int)n : 0;           /* (n is 0 while its header is not all there) */
}

/* a command's opcode (H4 type 1), 0 for anything else */
static inline uint16_t
bt_opcode(const uint8_t *c, unsigned n)
{
	return n >= 4 && c[0] == BT_H4_COMMAND ? (uint16_t)(c[1] | (c[2] << 8)) : 0;
}

/* Command Complete for OPCODE with status 0 and DATA zero bytes after it, the first FIRST: into EVENT, its length */
static inline unsigned
bt_command_complete(uint8_t *event, unsigned room, uint16_t opcode, unsigned data, int first)
{
	if (room < 7 + data || data > 255 - 4) {
		return 0;
	}
	event[0] = BT_H4_EVENT;
	event[1] = 0x0e;
	event[2] = (uint8_t)(4 + data);
	event[3] = 1;                           /* (the controller may take one more command) */
	event[4] = (uint8_t)opcode;
	event[5] = (uint8_t)(opcode >> 8);
	event[6] = 0;
	memset(event + 7, 0, data);
	if (data != 0 && first >= 0) {
		event[7] = (uint8_t)first;
	}
	return 7 + data;
}

/*
 * What bluetoothd (Darwin 27, MobileBluetooth-2701.7.1) reads after the status of a vendor command's answer, for the
 * Broadcom ("BCM", "SRS") commands it sends a controller that is not Apple's own: each sender hands
 * OI_HCI_VendorCmd (bluetoothd+0x61e0c) its OCF, its parameters (the first a sub-command, for the families that have
 * them) and the parser of the answer; a parser of the status alone reads nothing more, _BCM_ByteStreamEventParser drops
 * the command unless more than one byte follows (bluetoothd then leaves: "VSC stall detected"), and the others assert
 * ByteStream_NumReadBytesAvail(*pBs) >= N for what they read -- the sum of those is the length here (a parser that
 * reads less than a longer answer leaves the rest). Byte streams get sixteen, as the MediaTek port gave 0xfce2/0x15.
 * Made from bluetoothd's code by a script (every call of OI_HCI_VendorCmd, its OCF, first parameter byte and parser);
 * a sub-command of -1 is any. Apple's own controllers' commands ("ACI") are not here: bluetoothd does not send them to
 * this one. Anything not here: the status alone.
 */
struct bt_vendor_answer {
	uint16_t opcode;
	int16_t sub;
	uint16_t length;
};

static const struct bt_vendor_answer bt_vendor_answers[] = {
{ 0xfc48,   -1,   3 },	/* _BCM_ReadRawRSSI */
	{ 0xfc4d,   -1,  16 },	/* _BCM_ReadControllerRam */
	{ 0xfc61,   -1,   3 },	/* _SRS_ReadRawRSSI */
	{ 0xfce2, 0x05,   1 },	/* _BCM_OlympicReadWBSSupport */
	{ 0xfce2, 0x0a,   1 },	/* _BCM_OlympicReadLESettings */
	{ 0xfce2, 0x0d,   8 },	/* _BCM_OlympicReadProfilingStats */
	{ 0xfce2, 0x13,  16 },	/* _BCM_OlympicCountryCodeSel */
	{ 0xfce2, 0x15,  16 },	/* _BCM_OlympicAntennaPreference */
	{ 0xfce2, 0x2c,  16 },	/* _BCM_OlympicSetExtendedScanLimits */
	{ 0xfce2, 0x2d,   4 },	/* _BCM_OlympicGetExtendedAdvNumDropped */
	{ 0xfce2, 0x2e,  16 },	/* _BCM_OlympicSetExtendedAdvLimits */
	{ 0xfce2, 0x2f,  16 },	/* _BCM_OlympicSetExtendedAdvPhyOptions */
	{ 0xfce2, 0x31,  16 },	/* _BCM_OlympicSetExtendedScanBuffers */
	{ 0xfce2, 0x36,  16 },	/* _BCM_OlympicRetainDuplicatesOnLeScanStart */
	{ 0xfce2, 0x39,  16 },	/* _BCM_OlympicSetHIDLatencyStats */
	{ 0xfce2, 0x3d,  16 },	/* _BCM_OlympicCountryCodeSelMultiBand */
	{ 0xfce2, 0x40,  16 },	/* _BCM_OlympicSetLMPHalt */
	{ 0xfce2, 0x42,  16 },	/* _BCM_OlympicDisableDiagDebugEventWakeUpAP */
	{ 0xfce2, 0x48,  16 },	/* _BCM_EnableEnhancedRSSIStats */
	{ 0xfce2, 0x49,   6 },	/* _BCM_QueryClassicConnectionMode */
	{ 0xfce9, 0x0c,   2 },	/* _BCM_LEMetaTrackSensor */
	{ 0xfce9, 0x10,   2 },	/* _BCM_LEMetaMatchingRulesBatched */
	{ 0xfce9, 0x11,   2 },	/* _BCM_LEMetaConfigMatchingAddressListBatched */
	{ 0xfce9, 0x12,   2 },	/* _BCM_LEMetaScanPCFBatched */
	{ 0xfce9, 0x1c,   1 },	/* _BCM_LEMetaGetZoneCapacity */
	{ 0xfce9, 0x38,   3 },	/* _BCM_LEMetaAdvMatchingRuleEnhancedV2 */
	{ 0xfce9, 0x39,   2 },	/* _BCM_LEMetaAdvMatchingRuleStatus */
	{ 0xfce9, 0x4b,   5 },	/* _BCM_LEMetaAddToFilterAcceptListWithOptionsPollStats */
	{ 0xfce9, 0x4e,   2 },	/* _BCM_LEMetaTrackSensorV2 */
	{ 0xfce9, 0x58,   2 },	/* _BCM_LEMetaTrackSensorV3 */
	{ 0xfd21,   -1,  16 },	/* _BCM_AntennaDiversity */
	{ 0xfd23, 0x0a,   1 },	/* _BCM_ReadLocalControllerCachedInfo */
	{ 0xfd48,   -1,   1 },	/* _BCM_CreateMultipleAdvInstance */
	{ 0xfd97,   -1,   1 },	/* _BCM_Load_MSFFile */
	{ 0xfdd0, 0x01,   6 },	/* _SRS_ReadProprietaryRemoteFeatures */
	{ 0xfdd0, 0x04,   4 },	/* _SRS_AdvBufReadCommand */
	{ 0xfdd0, 0x06,   9 },	/* _SRS_LEAddDeviceAcceptListPollConnectionStats */
	{ 0xfdd0, 0x0a, 141 },	/* _SRS_GetPowerStats */
	{ 0xfdda,   -1,   4 },	/* _BCM_ProprietaryLocalFeaturesEventParser (BD_VSC_READ_PROP_LOCAL_FEATURES) */
	{ 0xfdf0,   -1, 197 },	/* _BCM_OlympicReadEnhancedProfilingStats */
	{ 0xfe07,   -1,  16 },	/* _BCM_ReadPowerCapState */
	{ 0xfe08, 0x01,   3 },	/* _BCM_EpaGpioReadStatus */
	{ 0xfe0a,   -1,   6 },	/* _BCM_ReadProprietaryRemoteFeatures */
	{ 0xfe10,   -1,  16 },	/* _BCM_OlympicReadTransmitIpaEpaCounters */
	{ 0xfe2c, 0x01,   1 },	/* _BCM_AdvBufConfig */
	{ 0xfe2c, 0x02,   5 },	/* _BCM_AdvBufReadCommand */
	{ 0xfe2c, 0x03,   1 },	/* _BCM_MatchTableConfig */
	{ 0xfe2c, 0x04,   1 },	/* _BCM_MatchTableParams */
	{ 0xfe2c, 0x05,   1 },	/* _BCM_MatchBufferConfig */
	{ 0xfe2c, 0x06,   2 },	/* _BCM_MatchBufferRead */
	{ 0xfe2c, 0x07,   1 },	/* _BCM_AdvBufMatchControl */
	{ 0xfe2c, 0x0c,   1 },	/* _BCM_MatchTableExtFilterConfig */
	{ 0xfe2c, 0x0d,   4 },	/* _BCM_AdvBufExtFilterConfig */
	{ 0xfe2c, 0x0e,   1 },	/* _BCM_MatchTableExtFilterConfigV2 */
	{ 0xfe3b,   -1, 212 },	/* _BCM_LEMetaGetLPCoreStatistics */
	{ 0xfe5d,   -1,  12 },	/* _BCM_HRBReadEnhancedTransmitPowerLevel */
	{ 0xfe61,   -1,   5 },	/* _BCM_GetEssentialPowerDatabaseEntries */
	{ 0xfe64,   -1,  16 },	/* _BCM_EnhancedReadPowerCapState */
	{ 0xfe6e,   -1,   4 },	/* _BCM_SCOBufferSizeControl */
	{ 0xfe76,   -1,   8 },	/* _BCM_SPMICoexGetDebugCounters */
	{ 0xfe76, 0x01,   8 },	/* _BCM_SPMICoexResetDebugCounters */
	{ 0xfff2, 0x04,   2 },	/* _BCM_BTLEReadConnEventCounter */
};

/* The bytes after the status bluetoothd's parser reads in the answer to vendor command OP with first parameter SUB */
static inline unsigned
bt_vendor_answer_length(uint16_t op, int sub)
{
	unsigned any = 0;

	for (unsigned i = 0; i < sizeof(bt_vendor_answers) / sizeof(bt_vendor_answers[0]); i++) {
		if (bt_vendor_answers[i].opcode != op) {
			continue;
		}
		if (bt_vendor_answers[i].sub == sub) {
			return bt_vendor_answers[i].length;
		}
		if (bt_vendor_answers[i].sub == -1) {
			any = bt_vendor_answers[i].length;
		}
	}
	return any;
}

/*
 * A command bluetoothd wrote: the answer it gets from the kernel instead of the controller, into EVENT, its length;
 * 0: the command goes to the controller.
 */
static inline unsigned
bt_answer_here(const uint8_t *c, unsigned n, uint32_t quirks, uint8_t *event, unsigned room)
{
	uint16_t op = bt_opcode(c, n);

	if (op == 0) {
		return 0;
	}
	if ((op == 0x0c5a || op == 0x0c5b) && (quirks & BT_Q_ERRDATA)) {
		/* Read (0x0c5a): status, then the mode, 0, reporting off -- which is what a controller without it does */
		return bt_command_complete(event, room, op, op == 0x0c5a ? 1 : 0, 0);
	}
	if (op == 0x204a && (quirks & BT_Q_LEGACY_LE)) {
		return bt_command_complete(event, room, op, 1, 0x10);   /* (sixteen, what one such controller said itself) */
	}
	if ((op >> 10) != 0x3f || !(quirks & BT_Q_VENDOR)) {
		return 0;
	}
	/*
	 * A vendor command: done, with as many bytes after the status as bluetoothd's parser of its answer reads, zeros
	 * (bt_vendor_answer_length). 0xfd1b (the factory calibration table) has its table's number first, as the MediaTek
	 * port found (64 bytes, 0x51). (Write_BD_ADDR, 0xfc01, is among the status-only ones: the controller keeps the address
	 * the NVM gave it, which is Darwin's.)
	 */
	{
		uint8_t sub = n >= 5 ? c[4] : 0;

		if (op == 0xfd1b) {
			return bt_command_complete(event, room, op, 64, sub != 0 ? sub : 0x51);
		}
		/* (the answers of 0xfe2c, the advertising buffers and match tables, begin with the sub-command, which bluetoothd's
		 * parsers check: "SubOpcode Incorrect", and the match table it sets up for a scan taken for failed) */
		return bt_command_complete(event, room, op, bt_vendor_answer_length(op, n >= 5 ? (int)sub : -1), op == 0xfe2c ? sub : -1);
	}
}

/*
 * Scanning. bluetoothd takes this phone for an iPhone 11 and its controller for that iPhone's Broadcom chip (by the
 * device type, MGIsDeviceOfType), and scans the way that chip does, through two vendor commands of its multi-core scan
 * -- which a controller that is not Broadcom's would only be told were done, and would never scan. They are carried out
 * as HCI's own extended scan, which the controller runs (bluetoothd's senders, bluetoothd+0xe9db8 and +0xeab04):
 *   0xfe37 OlympicLESetScanParametersMultiCore: own address type, filter policy, PHYs (a mask of 1M, 2M, coded), two
 *          bytes of the chip's cores, then for each PHY its scan type, interval and window (16 bits each) and a third
 *          16-bit value for the other core  ->  0x2041 LE_Set_Extended_Scan_Parameters, the cores' bytes left out;
 *   0xfe29 OlympicLESetScanEnable: a byte whose bit 0 enables, one, one that filters duplicates (0 or 1), two more,
 *          then the duration and the period (16 bits each)  ->  0x2042 LE_Set_Extended_Scan_Enable.
 * The controller's Command Complete of the HCI command goes back to bluetoothd as the vendor command's (bt_rewrite,
 * with what bt_translate left in *ORIGINAL). Its advertising reports (LE Extended Advertising Report) bluetoothd's
 * event mask lets through as they are.
 */
static inline unsigned
bt_translate(const uint8_t *c, unsigned n, uint32_t quirks, uint8_t *out, unsigned room, uint16_t *original)
{
	uint16_t op = bt_opcode(c, n);

	if (!(quirks & BT_Q_SCAN) || n < 4 || n != 4u + c[3]) {
		return 0;
	}
	if (op == 0xfe37 && n >= 4 + 5) {
		unsigned phys = c[6] & 7, count = (phys & 1) + ((phys >> 1) & 1) + ((phys >> 2) & 1), at = 9, length = 4;

		if (count == 0 || n < 9 + 7 * count || room < 4 + 3 + 5 * count) {
			return 0;
		}
		out[0] = BT_H4_COMMAND;
		out[1] = 0x41;
		out[2] = 0x20;
		out[length++] = c[4];
		out[length++] = c[5];
		out[length++] = (uint8_t)phys;
		for (unsigned i = 0; i < count; i++, at += 7) {
			memcpy(out + length, c + at, 5);        /* type, interval, window */
			length += 5;
		}
		out[3] = (uint8_t)(length - 4);
		*original = op;
		return length;
	}
	if (op == 0xfe29 && n >= 4 + 9 && room >= 4 + 6) {
		uint8_t filter = c[6] ? 1 : 0;

		out[0] = BT_H4_COMMAND;
		out[1] = 0x42;
		out[2] = 0x20;
		out[3] = 6;
		out[4] = c[4] & 1;
		out[5] = filter;
		out[6] = c[9];                          /* duration (bluetoothd writes it before the period) */
		out[7] = c[10];
		out[8] = c[11];                         /* period */
		out[9] = c[12];
		*original = op;
		return 10;
	}
	return 0;
}

/* A Command Complete or Command Status of TRANSLATED (an HCI opcode bt_translate sent): given ORIGINAL's opcode */
static inline bool
bt_untranslate(uint8_t *p, unsigned n, uint16_t translated, uint16_t original)
{
	unsigned at;

	if (n >= 6 && p[0] == BT_H4_EVENT && p[1] == 0x0e) {
		at = 4;                                 /* credits, then the opcode */
	} else if (n >= 7 && p[0] == BT_H4_EVENT && p[1] == 0x0f) {
		at = 5;                                 /* status, credits, then the opcode */
	} else {
		return false;
	}
	if ((uint16_t)(p[at] | p[at + 1] << 8) != translated) {
		return false;
	}
	p[at] = (uint8_t)original;
	p[at + 1] = (uint8_t)(original >> 8);
	return true;
}

/*
 * A packet from the controller, changed in place for bluetoothd: its length after, 0 when it is not to be handed on.
 */
static inline unsigned
bt_rewrite(uint8_t *p, unsigned n, uint32_t quirks)
{
	if (n >= 3 && p[0] == BT_H4_EVENT && p[1] == 0xff && (quirks & BT_Q_VENDOR_EVENTS)) {
		return 0;
	}
	if (n >= 5 && p[0] == BT_H4_ACL && p[1] == 0xdc && p[2] == 0x2e && (quirks & BT_Q_DEBUG_LOG)) {
		return 0;
	}
	/* Read Local Supported Commands (0x1002): 64 bytes of bits after the status */
	if ((quirks & BT_Q_LE_COMMANDS) && n >= 7 + 64 && p[0] == BT_H4_EVENT && p[1] == 0x0e && p[2] >= 4 + 64 && p[4] == 0x02 &&
	    p[5] == 0x10 && p[6] == 0) {
		static const uint8_t le[4] = { 0xf7, 0xff, 0xff, 0x7f };        /* octets 25 to 28: the LE commands of 4.0 to 4.2 */

		for (unsigned i = 0; i < 4; i++) {
			p[7 + 25 + i] |= le[i];
		}
		p[7 + 24] |= 0x60;                      /* LE Read Buffer Size, LE Read Local Supported Features */
		if (quirks & BT_Q_ERRDATA) {
			p[7 + 18] |= 0x0c;              /* Read/Write Default Erroneous Data Reporting: answered by bt_answer_here() */
		}
	}
	return n;
}

/*
 * Advertising sets. At its start bluetoothd gives five of its advertising sets their random addresses (LE Set
 * Advertising Set Random Address, 0x2035, handles 0, 1, 2, 4, 5) before any of them is made (LE Set Extended
 * Advertising Parameters, 0x2036) -- which the Broadcom controller it takes this one for allows, and which Core 5.x
 * (Vol 4 E 7.8.52) has a controller refuse: Unknown Advertising Identifier (0x42), from this one five times at every
 * start (logs/172455-run.log in hakios-sm7325). Here such a refusal goes back as done, the address is kept, and the set
 * is given it the moment it is made: the answer to its 0x2036 is held while 0x2035 goes to the controller again, then
 * handed on, before bluetoothd can enable the set (it waits for that answer; this controller takes one command at a
 * time, and bluetoothd sends one at a time, so the last 0x2035 and 0x2036 sent are the ones answered). A set removed
 * (0x203c), all of them (0x203d) or the controller reset (0x0c03) has its kept address forgotten.
 */
#define BT_ADV_SETS             16u

struct bt_adv {
	uint8_t address[BT_ADV_SETS][6];        /* the address each set waits to be given */
	uint32_t kept;                          /* a bit a set whose address waits */
	uint8_t asked[6];                       /* the address of the last 0x2035 bluetoothd sent */
	uint8_t asked_set, made_set;            /* the sets of the last 0x2035 and 0x2036 bluetoothd sent */
	bool giving;                            /* a 0x2035 of ours is at the controller: its answer is not bluetoothd's */
	uint32_t given;                         /* how many addresses were given late */
};

/* A command bluetoothd sent the controller, seen on its way */
static inline void
bt_adv_sent(struct bt_adv *a, const uint8_t *c, unsigned n)
{
	switch (bt_opcode(c, n)) {
	case 0x2035:
		if (n >= 4 + 7) {
			a->asked_set = c[4];
			memcpy(a->asked, c + 5, 6);
		}
		break;
	case 0x2036:
		if (n >= 4 + 1) {
			a->made_set = c[4];
		}
		break;
	case 0x203c:
		if (n >= 4 + 1 && c[4] < BT_ADV_SETS) {
			a->kept &= ~(1u << c[4]);
		}
		break;
	case 0x203d:
	case 0x0c03:
		a->kept = 0;
		break;
	default:
		break;
	}
}

#define BT_ADV_PASS             0       /* hand the packet on (it may have been changed) */
#define BT_ADV_HOLD             1       /* keep it back: the command made into COMMAND goes to the controller first */
#define BT_ADV_RELEASE          2       /* the answer to that command: not handed on; what was kept back is, now */

/* A packet from the controller: what is to be done with it; COMMAND (of ROOM) and *LENGTH the command to send for HOLD */
static inline int
bt_adv_answer(struct bt_adv *a, uint8_t *p, unsigned n, uint8_t *command, unsigned room, unsigned *length)
{
	uint16_t op;

	if (n < 7 || p[0] != BT_H4_EVENT || p[1] != 0x0e) {
		return BT_ADV_PASS;
	}
	op = (uint16_t)(p[4] | p[5] << 8);
	if (op == 0x2035 && a->giving) {
		a->giving = false;
		return BT_ADV_RELEASE;
	}
	if (op == 0x2035 && p[6] == 0x42 && a->asked_set < BT_ADV_SETS) {
		memcpy(a->address[a->asked_set], a->asked, 6);
		a->kept |= 1u << a->asked_set;
		p[6] = 0;
		return BT_ADV_PASS;
	}
	if (op == 0x2036 && a->made_set < BT_ADV_SETS && (a->kept & (1u << a->made_set))) {
		a->kept &= ~(1u << a->made_set);
		if (p[6] != 0 || room < 4 + 7) {
			return BT_ADV_PASS;     /* (not made: what it was asked waits no more either) */
		}
		command[0] = BT_H4_COMMAND;
		command[1] = 0x35;
		command[2] = 0x20;
		command[3] = 7;
		command[4] = a->made_set;
		memcpy(command + 5, a->address[a->made_set], 6);
		*length = 4 + 7;
		a->giving = true;
		a->given++;
		return BT_ADV_HOLD;
	}
	return BT_ADV_PASS;
}

/*
 * Legacy LE commands, for a controller that takes only the extended LE command set once it has taken any extended LE
 * command (the QCA6490's BTFW.HSP.2.1.0-00394 does; Core 5.x Vol 4 E 3.1.1): bluetoothd, which takes this phone's
 * controller for an older Broadcom chip, sends the legacy commands below. This is iOSPlus10's 0338
 * (negroni_bt_shim.c, negroni_bt_h4.c) with its review fixes, made pure: nothing here touches hardware or locks.
 * bt_host.c gives bt_le_init() the function that sends a command to the controller; bt_le_tx() and bt_le_rx() call
 * it when a translated command or the next command of a chain has to go out.
 *
 * Commands translated (BT_Q_LEGACY_LE_CMD; everything else goes to the controller as it is):
 *   0x200b LE Set Scan Parameters          -> 0x2041 LE Set Extended Scan Parameters (1M PHY)
 *   0x200c LE Set Scan Enable              -> 0x2042 LE Set Extended Scan Enable (duration 0, period 0)
 *   0x200d LE Create Connection            -> 0x2043 LE Extended Create Connection (1M PHY)
 *   0x2006 LE Set Advertising Parameters   -> 0x2036 LE Set Extended Advertising Parameters (set 0, legacy PDU
 *                                             properties), then 0x2035 LE Set Advertising Set Random Address (set 0)
 *                                             when the own address type is random and 0x2005 gave the address
 *   0x2008 LE Set Advertising Data         -> 0x2037 LE Set Extended Advertising Data (set 0, complete data)
 *   0x2009 LE Set Scan Response Data       -> 0x2038 LE Set Extended Advertising Scan Response Data (set 0, complete)
 *   0x200a LE Set Advertising Enable       -> 0x2039 LE Set Extended Advertising Enable (set 0)
 *   0x2005 LE Set Random Address           -> sent as it is, then 0x2035 for set 0 when set 0 exists (a chain)
 *   0x2001 LE Set Event Mask               -> sent with bit 12 (LE Extended Advertising Report) set
 *   0x0c03 HCI_Reset                       -> sent; the state below is forgotten
 * The Broadcom multi-core scan commands bt_translate() carries out as HCI's extended scan (0xfe37/0xfe29 ->
 * 0x2041/0x2042) are translated here too, through bt_translate(), when BT_Q_SCAN is set. Give bt_le_tx() every
 * command before the old bt_translate() path: a packet it answers with BT_LE_SENT, BT_LE_ANSWER or BT_LE_DROP does
 * not go on to bt_translate() (a BT_LE_PASS packet may; bt_le_tx() would already have taken a Broadcom command it
 * could translate).
 *
 * Answers and controller events:
 *   - a Command Complete or Command Status of a single translated command (0x2041, 0x2042, 0x2043, or the Broadcom
 *     0x2041/0x2042) is handed to bluetoothd with its opcode rewritten in place to the one it sent;
 *   - 0x2005 (when set 0 exists), 0x2006, 0x2008, 0x2009 and 0x200a run as a chain of one or two extended commands,
 *     one at a time. The controller's answers to the steps are consumed and not handed on; when the chain ends,
 *     bluetoothd gets one Command Complete with its legacy opcode, its status the first critical step's failure (or
 *     0). In the chains of 0x2006 and 0x2005 only the first step (0x2036 or 0x2005) is critical; in those of 0x2008,
 *     0x2009 and 0x200a both are (a 0x2036 made first for a set that did not exist, then the data/enable). A step
 *     that cannot be sent answers 0x03 Hardware Failure;
 *   - 0x200d that cannot be sent answers a Command Status with 0x03;
 *   - a legacy advertising command (0x2006, 0x2008, 0x2009, 0x200a, or 0x2005 when set 0 exists) while a chain is
 *     active is answered 0x0c Command Disallowed, unless the chain has had no answer for 2 s: then it is dropped as
 *     stale and the new command runs;
 *   - 0x2008 on a directed advertising type (0x01, 0x04) and non-empty 0x2009 on a type that is not scannable are
 *     answered 0 here (the legacy commands take and ignore data the PDU cannot carry; the extended ones answer 0x12);
 *   - 0x200a disabling when set 0 does not exist is answered 0 here;
 *   - the controller's Command Complete of 0x2007 (LE Read Advertising Physical Channel TX Power) with status 0x0c
 *     (Command Disallowed) is given status 0 and 0 dBm, as iOSPlus10's 0337/0338 does;
 *   - LE Extended Advertising Report (LE Meta 0x0d) is replaced by one LE Advertising Report (LE Meta 0x02) for each
 *     report that is a legacy PDU (event type bit 4), with at most 31 bytes of data and not anonymous; reports of an
 *     extended PDU, anonymous reports and reports over 31 bytes are dropped;
 *   - LE Advertising Set Terminated (LE Meta 0x12) and LE Scan Timeout (LE Meta 0x11) are dropped;
 *   - everything else passes unchanged: classic SSP commands and events (0x04xx, events 0x31..0x37 and the rest),
 *     ACL (SMP, HID over GATT, the HIDP channel), SCO and ISO.
 *
 * The state is not locked: bt_le_tx(), bt_le_rx() and bt_le_session() belong to the one thread that carries the
 * packets, which is where the send function runs. A reset from another thread (a new bluetoothd session) must be
 * synchronized with that thread, for example with a flag set under bt_host_lock that the carrying thread consumes.
 *
 * Calls (when BT_Q_LEGACY_LE_CMD is on; with it off every call passes the packet unchanged):
 *   - bt_le_init(&le, send, context) once, before any other call; send returns 0 when the packet went to the
 *     controller and non-zero when it did not. bt_le_session(&le) at every new bluetoothd session (and after the
 *     controller is powered again), which forgets everything but send and context. HCI_Reset through bt_le_tx()
 *     forgets the set, address, pending answers and chain by itself (its counters stay).
 *   - bt_le_tx(&le, pkt, len, quirks, out, room, &outlen, now) on every packet bluetoothd wrote, before
 *     bt_answer_here():
 *       BT_LE_PASS   send PKT as it is (it may have been changed in place: 0x2001, HCI_Reset); go on with
 *                    bt_answer_here(), bt_adv_sent() and the send;
 *       BT_LE_SENT   the translated command went through send; send and deliver nothing;
 *       BT_LE_ANSWER deliver OUT (OUTLEN bytes, one Command Complete or Command Status) to bluetoothd; send nothing;
 *       BT_LE_DROP   a command whose length is not its header's; send and deliver nothing.
 *   - bt_le_rx(&le, pkt, len, quirks, out, room, &outlen, now) on every packet the controller sent, after
 *     bt_untranslate() (if that is still called) and before bt_adv_answer() and bt_rewrite():
 *       BT_LE_PASS   the packet (maybe changed in place: an answer's opcode rewritten to the legacy one) goes on to
 *                    that path;
 *       BT_LE_DROP   deliver nothing;
 *       BT_LE_ANSWER deliver OUT, nothing of PKT; OUT is one or more whole H4 packets back to back (a Command
 *                    Complete, or the legacy reports of an extended report): walk it with bt_h4_length(), as
 *                    `for (at = 0; at < outlen; at += n) deliver(out + at, n = bt_h4_length(out + at, outlen - at));`
 *     OUT and PKT must not overlap (bt_le_tx() too when it puts an answer there). OUT must have room for 7 bytes (a
 *     Command Complete or Command Status) or, for an extended report, BT_LE_REPORT_OUT (its legacy reports). A packet
 *     bt_le_tx() answers with BT_LE_SENT, BT_LE_ANSWER or BT_LE_DROP must not also go to bt_translate() or
 *     bt_untranslate() (when the quirk is on bt_le_tx() carries out the Broadcom scan commands itself, so the old
 *     pending list stays empty). If bt_translate()/bt_untranslate() are kept as the fallback for a BT_LE_PASS
 *     packet, bt_untranslate() sees its own answers first and bt_le_rx() the rest.
 *   - now is a monotonic clock in microseconds; 0 turns the 2 s stale-chain test off.
 */
#define BT_LE_PENDING           8u      /* single translations whose answers are waited for */
#define BT_LE_CHAIN_STEPS       3u      /* most commands in one chain (2 are used) */
#define BT_LE_CHAIN_CMD         48u     /* longest command a chain makes (0x2037: 39 bytes) */
#define BT_LE_REPORT_OUT        256u    /* most bytes the legacy reports of one extended report take (208 at most) */
#define BT_LE_STALE_US          2000000ull

#define BT_LE_PASS              0       /* (see the calls above) */
#define BT_LE_DROP              1
#define BT_LE_SENT              2
#define BT_LE_ANSWER            3

struct bt_le {
	int (*send)(void *context, const uint8_t *packet, unsigned length);
	void *context;
	bool set;                       /* advertising set 0 exists (0x2036 was taken) */
	uint8_t type;                   /* legacy Advertising_Type of the last 0x2006 taken (0: ADV_IND) */
	bool address_known;             /* 0x2005 was given an address */
	uint8_t address[6];
	struct {
		uint16_t sent;          /* the extended opcode sent */
		uint16_t asked;         /* the legacy (or Broadcom) opcode bluetoothd sent */
	} pending[BT_LE_PENDING];
	unsigned pending_at, pending_count;     /* a ring: the oldest is pending_at */
	struct {
		bool active;
		uint16_t legacy;        /* the legacy command bluetoothd is waiting for */
		uint8_t n, i;           /* steps, and the one the controller is answering */
		uint8_t crit;           /* bit i: a failure of step i is the legacy answer's status */
		uint8_t want_type;      /* the legacy type the 0x2036 step makes set 0 as */
		uint64_t at;            /* when the step at i was sent (the caller's microseconds) */
		uint8_t len[BT_LE_CHAIN_STEPS];
		uint8_t cmd[BT_LE_CHAIN_STEPS][BT_LE_CHAIN_CMD];
	} chain;
	uint32_t translations;          /* commands translated (for a log line) */
	uint32_t reports_in, reports_out, reports_dropped, events_dropped;
};

/* a fresh state, sending through SEND (0: sent, other: failed) with its own CONTEXT */
static inline void
bt_le_init(struct bt_le *l, int (*send)(void *context, const uint8_t *packet, unsigned length), void *context)
{
	memset(l, 0, sizeof(*l));
	l->send = send;
	l->context = context;
}

/* the advertising set, the kept address, the pending answers and the chain: forgotten; the counters stay */
static inline void
bt_le_forget(struct bt_le *l)
{
	l->set = false;
	l->type = 0;
	l->address_known = false;
	memset(l->address, 0, sizeof(l->address));
	memset(l->pending, 0, sizeof(l->pending));
	l->pending_at = 0;
	l->pending_count = 0;
	memset(&l->chain, 0, sizeof(l->chain));
}

/* a new session of bluetoothd's, or a controller brought up again: no set, address, pending answer or chain */
static inline void
bt_le_session(struct bt_le *l)
{
	int (*send)(void *context, const uint8_t *packet, unsigned length) = l->send;
	void *context = l->context;

	memset(l, 0, sizeof(*l));
	l->send = send;
	l->context = context;
}

/* an HCI command in B: its opcode, its parameters; the bytes it takes (B has room for the four and LENGTH) */
static inline uint8_t
bt_le_command(uint8_t *b, uint16_t op, const uint8_t *parameters, uint8_t length)
{
	b[0] = BT_H4_COMMAND;
	b[1] = (uint8_t)op;
	b[2] = (uint8_t)(op >> 8);
	b[3] = length;
	if (length != 0) {
		memcpy(b + 4, parameters, length);
	}
	return (uint8_t)(4u + length);
}

/* a Command Complete for OP, STATUS, into OUT; false when there is no room (OUTLEN made 0) */
static inline bool
bt_le_complete(uint8_t *out, unsigned room, unsigned *outlen, uint16_t op, uint8_t status)
{
	if (out == NULL || room < 7 || outlen == NULL) {
		if (outlen != NULL) {
			*outlen = 0;
		}
		return false;
	}
	out[0] = BT_H4_EVENT;
	out[1] = 0x0e;
	out[2] = 4;
	out[3] = 1;                             /* (the controller may take one more command) */
	out[4] = (uint8_t)op;
	out[5] = (uint8_t)(op >> 8);
	out[6] = status;
	*outlen = 7;
	return true;
}

/* a Command Status for OP, STATUS, into OUT; false when there is no room (OUTLEN made 0) */
static inline bool
bt_le_status(uint8_t *out, unsigned room, unsigned *outlen, uint16_t op, uint8_t status)
{
	if (out == NULL || room < 7 || outlen == NULL) {
		if (outlen != NULL) {
			*outlen = 0;
		}
		return false;
	}
	out[0] = BT_H4_EVENT;
	out[1] = 0x0f;
	out[2] = 4;
	out[3] = status;
	out[4] = 1;
	out[5] = (uint8_t)op;
	out[6] = (uint8_t)(op >> 8);
	*outlen = 7;
	return true;
}

/* a single translation whose answer is awaited (the oldest is given up when the ring is full) */
static inline void
bt_le_pending_add(struct bt_le *l, uint16_t sent, uint16_t asked)
{
	unsigned tail;

	if (l->pending_count == BT_LE_PENDING) {
		l->pending_at = (l->pending_at + 1u) % BT_LE_PENDING;
		l->pending_count--;
	}
	tail = (l->pending_at + l->pending_count) % BT_LE_PENDING;
	l->pending[tail].sent = sent;
	l->pending[tail].asked = asked;
	l->pending_count++;
}

/* the answer to SENT (a Command Complete or Command Status) is given ASKED's opcode in PKT; true when one waited */
static inline bool
bt_le_pending_answer(struct bt_le *l, uint8_t *pkt, unsigned len, uint16_t op)
{
	for (unsigned k = 0; k < l->pending_count; k++) {
		unsigned at = (l->pending_at + k) % BT_LE_PENDING;

		if (l->pending[at].sent != op) {
			continue;
		}
		if (!bt_untranslate(pkt, len, l->pending[at].sent, l->pending[at].asked)) {
			return false;
		}
		for (unsigned m = k; m + 1u < l->pending_count; m++) {
			unsigned from = (l->pending_at + m + 1u) % BT_LE_PENDING;
			unsigned to = (l->pending_at + m) % BT_LE_PENDING;

			l->pending[to] = l->pending[from];
		}
		l->pending_count--;
		return true;
	}
	return false;
}

/* the chain's current command to the controller; false when it did not go (no send, or it failed) */
static inline bool
bt_le_chain_send(struct bt_le *l, uint64_t now)
{
	if (l->send == NULL) {
		return false;
	}
	l->chain.at = now;
	return l->send(l->context, l->chain.cmd[l->chain.i], l->chain.len[l->chain.i]) == 0;
}

/* the chain ended, failed or done: one Command Complete for the legacy command, chain forgotten */
static inline bool
bt_le_chain_answer(struct bt_le *l, uint8_t status, uint8_t *out, unsigned room, unsigned *outlen)
{
	uint16_t op = l->chain.legacy;

	l->chain.active = false;
	return bt_le_complete(out, room, outlen, op, status);
}

/* send step 0 of a chain just made; ANSWER when the command could not be sent */
static inline int
bt_le_chain_start(struct bt_le *l, uint16_t legacy, uint8_t crit, uint64_t now, uint8_t *out, unsigned room,
    unsigned *outlen)
{
	l->chain.active = true;
	l->chain.legacy = legacy;
	l->chain.i = 0;
	l->chain.crit = crit;
	l->translations++;
	if (!bt_le_chain_send(l, now)) {
		return bt_le_chain_answer(l, 0x03, out, room, outlen) ? BT_LE_ANSWER : BT_LE_DROP;
	}
	return BT_LE_SENT;
}

/*
 * 0x2036 for set 0 from the 15 legacy parameter bytes at LEGACY (NULL: the legacy defaults: ADV_IND, 1.28 s, public).
 * The legacy type's properties are the legacy ones: bit 4 marks a legacy PDU, the rest says connectable, scannable,
 * directed and that direction's duty.
 */
static inline uint8_t
bt_le_ext_adv_param(uint8_t *b, const uint8_t *legacy)
{
	static const uint8_t defaults[15] = { 0x00, 0x08, 0x00, 0x08, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x07, 0x00 };
	const uint8_t *p = legacy != NULL ? legacy : defaults;
	uint16_t properties;
	uint8_t parameters[25];

	switch (p[4]) {
	case 0x00: properties = 0x0013; break;  /* ADV_IND: legacy, connectable, scannable */
	case 0x01: properties = 0x001d; break;  /* ADV_DIRECT_IND, high duty */
	case 0x02: properties = 0x0012; break;  /* ADV_SCAN_IND */
	case 0x03: properties = 0x0010; break;  /* ADV_NONCONN_IND */
	case 0x04: properties = 0x0015; break;  /* ADV_DIRECT_IND, low duty */
	default:   properties = 0x0013; break;
	}
	parameters[0] = 0x00;                   /* advertising set 0 */
	parameters[1] = (uint8_t)properties;
	parameters[2] = (uint8_t)(properties >> 8);
	parameters[3] = p[0];                   /* primary interval min, the legacy 16 bits then 0 */
	parameters[4] = p[1];
	parameters[5] = 0x00;
	parameters[6] = p[2];                   /* primary interval max */
	parameters[7] = p[3];
	parameters[8] = 0x00;
	parameters[9] = p[13];                  /* channel map */
	parameters[10] = p[5];                  /* own address type */
	parameters[11] = p[6];                  /* peer address type */
	memcpy(parameters + 12, p + 7, 6);      /* peer address */
	parameters[18] = p[14];                 /* filter policy */
	parameters[19] = 0x7f;                  /* TX power: no preference */
	parameters[20] = 0x01;                  /* primary PHY: 1M */
	parameters[21] = 0x00;                  /* secondary max skip */
	parameters[22] = 0x01;                  /* secondary PHY: 1M */
	parameters[23] = 0x00;                  /* SID */
	parameters[24] = 0x00;                  /* scan request notifications off */
	return bt_le_command(b, 0x2036, parameters, 25);
}

/*
 * A command bluetoothd wrote: PASS it on as it is, SENT through the send function, ANSWER to bluetoothd, or DROP
 * when malformed. The quirks, out and outlen are as in the comment above.
 */
static inline int
bt_le_tx(struct bt_le *l, uint8_t *pkt, unsigned len, uint32_t quirks, uint8_t *out, unsigned room,
    unsigned *outlen, uint64_t now)
{
	uint16_t op;
	const uint8_t *p;
	uint8_t plen;
	bool adv;

	if (outlen != NULL) {
		*outlen = 0;
	}
	if (out == NULL) {
		room = 0;
	}
	if (l == NULL || pkt == NULL || len < 1 || !(quirks & BT_Q_LEGACY_LE_CMD)) {
		return BT_LE_PASS;
	}
	if (pkt[0] != BT_H4_COMMAND) {          /* ACL (SMP, HID over GATT), SCO, ISO: untouched */
		return BT_LE_PASS;
	}
	if (len < 4 || len != 4u + pkt[3]) {
		return BT_LE_DROP;              /* a command whose length is not its header's */
	}
	op = (uint16_t)(pkt[1] | (pkt[2] << 8));
	p = pkt + 4;
	plen = pkt[3];

	if (op == 0x0c03) {                     /* HCI_Reset: the controller forgets its sets; so do we */
		bt_le_forget(l);
		return BT_LE_PASS;
	}
	if (op == 0x2001 && plen >= 8 && (pkt[5] & 0x10) == 0) {
		pkt[5] |= 0x10;                 /* LE Extended Advertising Report (event 12) */
		return BT_LE_PASS;
	}
	if ((op == 0xfe37 || op == 0xfe29) && (quirks & BT_Q_SCAN)) {
		uint16_t asked = 0;
		unsigned t = bt_translate(pkt, len, quirks, out, room, &asked);

		if (t == 0) {
			return BT_LE_PASS;
		}
		if (l->send == NULL || l->send(l->context, out, t) != 0) {
			return BT_LE_DROP;
		}
		bt_le_pending_add(l, (uint16_t)(out[1] | (out[2] << 8)), asked);
		l->translations++;
		return BT_LE_SENT;
	}
	adv = op == 0x2006 || op == 0x2008 || op == 0x2009 || op == 0x200a || (op == 0x2005 && l->set);
	if (adv && l->chain.active) {
		if (now != 0 && now - l->chain.at > BT_LE_STALE_US) {
			l->chain.active = false;        /* (a step's answer never came: lost, dropped as stale) */
		} else {
			return bt_le_complete(out, room, outlen, op, 0x0c) ? BT_LE_ANSWER : BT_LE_DROP;
		}
	}
	{
		uint8_t b[BT_LE_CHAIN_CMD];
		uint8_t parameters[4 + 31];
		uint8_t n;

		switch (op) {
		case 0x200b:                    /* LE Set Scan Parameters */
			if (plen < 7) {
				break;
			}
			parameters[0] = p[5];   /* own address type */
			parameters[1] = p[6];   /* scanning filter policy */
			parameters[2] = 0x01;   /* scanning PHYs: 1M */
			memcpy(parameters + 3, p, 5);   /* scan type, scan interval, scan window */
			n = bt_le_command(b, 0x2041, parameters, 8);
			if (l->send == NULL || l->send(l->context, b, n) != 0) {
				return bt_le_complete(out, room, outlen, op, 0x03) ? BT_LE_ANSWER : BT_LE_DROP;
			}
			bt_le_pending_add(l, 0x2041, op);
			l->translations++;
			return BT_LE_SENT;
		case 0x200c:                    /* LE Set Scan Enable */
			if (plen < 2) {
				break;
			}
			parameters[0] = p[0];   /* scan enable */
			parameters[1] = p[1];   /* filter duplicates */
			parameters[2] = 0x00;   /* duration */
			parameters[3] = 0x00;
			parameters[4] = 0x00;   /* period */
			parameters[5] = 0x00;
			n = bt_le_command(b, 0x2042, parameters, 6);
			if (l->send == NULL || l->send(l->context, b, n) != 0) {
				return bt_le_complete(out, room, outlen, op, 0x03) ? BT_LE_ANSWER : BT_LE_DROP;
			}
			bt_le_pending_add(l, 0x2042, op);
			l->translations++;
			return BT_LE_SENT;
		case 0x200d:                    /* LE Create Connection */
			if (plen < 25) {
				break;
			}
			parameters[0] = p[4];   /* initiator filter policy */
			parameters[1] = p[12];  /* own address type */
			parameters[2] = p[5];   /* peer address type */
			memcpy(parameters + 3, p + 6, 6);       /* peer address */
			parameters[9] = 0x01;   /* initiating PHYs: 1M */
			memcpy(parameters + 10, p, 4);          /* scan interval, scan window (1M) */
			memcpy(parameters + 14, p + 13, 12);    /* conn interval min/max, latency, timeout, CE min/max */
			n = bt_le_command(b, 0x2043, parameters, 26);
			if (l->send == NULL || l->send(l->context, b, n) != 0) {
				return bt_le_status(out, room, outlen, op, 0x03) ? BT_LE_ANSWER : BT_LE_DROP;
			}
			bt_le_pending_add(l, 0x2043, op);
			l->translations++;
			return BT_LE_SENT;
		case 0x2006: {                  /* LE Set Advertising Parameters */
			uint8_t a[7];

			if (plen < 15) {
				break;
			}
			l->chain.n = 1;
			l->chain.len[0] = bt_le_ext_adv_param(l->chain.cmd[0], p);
			l->chain.want_type = p[4];
			if ((p[5] == 0x01 || p[5] == 0x03) && l->address_known) {
				a[0] = 0x00;            /* set 0 */
				memcpy(a + 1, l->address, 6);
				l->chain.len[1] = bt_le_command(l->chain.cmd[1], 0x2035, a, 7);
				l->chain.n = 2;
			}
			return bt_le_chain_start(l, op, 0x01, now, out, room, outlen);
		}
		case 0x2008:                    /* LE Set Advertising Data */
		case 0x2009:                    /* LE Set Scan Response Data */
			if (plen < 1) {
				break;
			}
			if (l->set && ((op == 0x2008 && (l->type == 0x01 || l->type == 0x04)) ||
			    (op == 0x2009 && p[0] != 0 && l->type != 0x00 && l->type != 0x02))) {
				/* data the legacy PDU cannot carry: legacy takes and ignores it; 0x2037/0x2038 answer 0x12 */
				return bt_le_complete(out, room, outlen, op, 0) ? BT_LE_ANSWER : BT_LE_DROP;
			} else {
				uint8_t dl = p[0] > 31 ? 31 : p[0];
				uint8_t k = 0;

				if (dl > plen - 1) {
					dl = (uint8_t)(plen - 1);
				}
				parameters[0] = 0x00;   /* set 0 */
				parameters[1] = 0x03;   /* complete data */
				parameters[2] = 0x01;   /* no fragmentation preference */
				parameters[3] = dl;
				if (dl != 0) {
					memcpy(parameters + 4, p + 1, dl);
				}
				if (!l->set) {
					l->chain.len[k] = bt_le_ext_adv_param(l->chain.cmd[k], NULL);
					l->chain.want_type = 0x00;
					k++;
				}
				l->chain.len[k] = bt_le_command(l->chain.cmd[k], op == 0x2008 ? 0x2037 : 0x2038, parameters,
				    (uint8_t)(4u + dl));
				l->chain.n = (uint8_t)(k + 1u);
				return bt_le_chain_start(l, op, 0x03, now, out, room, outlen);
			}
		case 0x200a: {                  /* LE Set Advertising Enable */
			uint8_t k = 0;
			bool high;

			if (plen < 1) {
				break;
			}
			if (!l->set && p[0] == 0) {
				return bt_le_complete(out, room, outlen, op, 0) ? BT_LE_ANSWER : BT_LE_DROP;
			}
			/* high-duty directed advertising needs a duration: 1.28 s, as the legacy command's timeout */
			high = l->set && l->type == 0x01 && p[0] != 0;
			parameters[0] = p[0] ? 0x01 : 0x00;     /* enable */
			parameters[1] = 0x01;                   /* one set */
			parameters[2] = 0x00;                   /* set 0 */
			parameters[3] = high ? 0x80 : 0x00;     /* duration, 10 ms units */
			parameters[4] = 0x00;
			parameters[5] = 0x00;                   /* no maximum number of events */
			if (!l->set) {
				l->chain.len[k] = bt_le_ext_adv_param(l->chain.cmd[k], NULL);
				l->chain.want_type = 0x00;
				k++;
			}
			l->chain.len[k] = bt_le_command(l->chain.cmd[k], 0x2039, parameters, 6);
			l->chain.n = (uint8_t)(k + 1u);
			return bt_le_chain_start(l, op, 0x03, now, out, room, outlen);
		}
		case 0x2005: {                  /* LE Set Random Address */
			uint8_t a[7];

			if (plen < 6) {
				break;
			}
			memcpy(l->address, p, 6);
			l->address_known = true;
			if (!l->set) {
				return BT_LE_PASS;
			}
			a[0] = 0x00;            /* set 0 */
			memcpy(a + 1, l->address, 6);
			l->chain.len[0] = bt_le_command(l->chain.cmd[0], 0x2005, p, 6);
			l->chain.len[1] = bt_le_command(l->chain.cmd[1], 0x2035, a, 7);
			l->chain.n = 2;
			return bt_le_chain_start(l, op, 0x01, now, out, room, outlen);
		}
		default:
			break;
		}
	}
	return BT_LE_PASS;
}

/*
 * A packet from the controller: PASS it on (maybe changed in place), DROP it, or ANSWER with the packets in OUT (one
 * or more whole H4 packets). The quirks, out and outlen are as in the comment above.
 */
static inline int
bt_le_rx(struct bt_le *l, uint8_t *pkt, unsigned len, uint32_t quirks, uint8_t *out, unsigned room,
    unsigned *outlen, uint64_t now)
{
	bool complete;
	uint16_t op;
	uint8_t status;

	if (outlen != NULL) {
		*outlen = 0;
	}
	if (out == NULL) {
		room = 0;
	}
	if (l == NULL || pkt == NULL || len < 1 || !(quirks & BT_Q_LEGACY_LE_CMD)) {
		return BT_LE_PASS;
	}
	if (pkt[0] != BT_H4_EVENT) {            /* ACL (SMP, HID), SCO, ISO: untouched */
		return BT_LE_PASS;
	}
	if (len < 3 || len != 3u + pkt[2]) {
		return BT_LE_DROP;              /* an event whose length is not its header's */
	}
	if (pkt[1] == 0x3e) {                   /* LE Meta */
		if (len < 4) {
			return BT_LE_DROP;
		}
		if (pkt[3] == 0x0d) {           /* LE Extended Advertising Report */
			unsigned at = 5, used = 0, end = len;
			uint8_t num = len > 4 ? pkt[4] : 0;

			for (uint8_t r = 0; r < num && at + 24u <= end; r++) {
				const uint8_t *e = pkt + at;
				uint8_t dl = e[23];
				uint16_t event_type;
				uint8_t type;

				if (at + 24u + dl > end) {
					break;
				}
				at += 24u + dl;
				l->reports_in++;
				event_type = (uint16_t)(e[0] | (e[1] << 8));
				if ((event_type & 0x10u) == 0 || dl > 31 || e[2] == 0xff) {
					l->reports_dropped++;       /* extended PDU, anonymous, or over 31 bytes */
					continue;
				}
				if (used + 15u + dl > room) {
					break;          /* (no room for more: the rest left out) */
				}
				if (event_type & 0x08u) {
					type = 0x04;    /* SCAN_RSP */
				} else if (event_type & 0x04u) {
					type = 0x01;    /* ADV_DIRECT_IND */
				} else if ((event_type & 0x03u) == 0x03u) {
					type = 0x00;    /* ADV_IND */
				} else if (event_type & 0x02u) {
					type = 0x02;    /* ADV_SCAN_IND */
				} else {
					type = 0x03;    /* ADV_NONCONN_IND */
				}
				out[used + 0] = BT_H4_EVENT;
				out[used + 1] = 0x3e;
				out[used + 2] = (uint8_t)(12u + dl);
				out[used + 3] = 0x02;   /* LE Advertising Report */
				out[used + 4] = 1;      /* one report */
				out[used + 5] = type;
				out[used + 6] = e[2];   /* address type */
				memcpy(out + used + 7, e + 3, 6);
				out[used + 13] = dl;
				if (dl != 0) {
					memcpy(out + used + 14, e + 24, dl);
				}
				out[used + 14 + dl] = e[13];    /* RSSI */
				used += 15u + dl;
				l->reports_out++;
			}
			if (used == 0) {
				return BT_LE_DROP;
			}
			if (outlen != NULL) {
				*outlen = used;
			}
			return BT_LE_ANSWER;
		}
		if (pkt[3] == 0x12 || pkt[3] == 0x11) { /* Advertising Set Terminated, Scan Timeout */
			l->events_dropped++;
			return BT_LE_DROP;
		}
		return BT_LE_PASS;
	}
	if (pkt[1] == 0x0e) {                   /* Command Complete */
		if (pkt[2] < 4 || len < 7) {
			return BT_LE_DROP;
		}
		complete = true;
		op = (uint16_t)(pkt[4] | (pkt[5] << 8));
		status = pkt[6];
	} else if (pkt[1] == 0x0f) {            /* Command Status */
		if (pkt[2] < 4 || len < 7) {
			return BT_LE_DROP;
		}
		complete = false;
		op = (uint16_t)(pkt[5] | (pkt[6] << 8));
		status = pkt[3];
	} else {
		return BT_LE_PASS;
	}
	if (l->chain.active && l->chain.i < l->chain.n && l->chain.len[l->chain.i] >= 4) {
		uint16_t step = (uint16_t)(l->chain.cmd[l->chain.i][1] | (l->chain.cmd[l->chain.i][2] << 8));

		if (op == step) {               /* the controller answered the chain's current step */
			if (op == 0x2036 && status == 0) {
				l->set = true;          /* set 0 exists only after the controller took 0x2036 */
				l->type = l->chain.want_type;
			}
			if (status != 0 && (l->chain.crit & (1u << l->chain.i)) != 0) {
				return bt_le_chain_answer(l, status, out, room, outlen) ? BT_LE_ANSWER : BT_LE_DROP;
			}
			if (l->chain.i + 1u < l->chain.n) {
				l->chain.i++;
				if (!bt_le_chain_send(l, now)) {
					return bt_le_chain_answer(l, 0x03, out, room, outlen) ? BT_LE_ANSWER : BT_LE_DROP;
				}
				return BT_LE_DROP;      /* (its answer comes later) */
			}
			return bt_le_chain_answer(l, 0, out, room, outlen) ? BT_LE_ANSWER : BT_LE_DROP;
		}
	}
	if (bt_le_pending_answer(l, pkt, len, op)) {
		return BT_LE_PASS;              /* (the answer of a single translation, its opcode rewritten) */
	}
	if (complete && op == 0x2007 && status == 0x0c && pkt[2] >= 5 && len >= 8) {
		pkt[6] = 0;                     /* status 0, 0 dBm: the chip answers Command Disallowed after extended LE */
		pkt[7] = 0;
	}
	return BT_LE_PASS;
}

#endif /* BOARD_BT_HCI_H */
