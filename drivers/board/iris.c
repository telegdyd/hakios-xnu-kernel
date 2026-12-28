/*
 * The video codec of an SM8450 (video-iris2), for HEVC stills; first written on the NE2213. Where its blocks
 * are is the SoC file's video { }, its firmware and carveout the board's video { }. iris_probe=1 checks power and clocks.
 * iris_probe=2 also authenticates the stock PAS 9 image and exchanges HFI.
 * iris_probe=3 also configures and closes a small HEVC encode session.
 * iris_probe=4 submits a single NV12 test frame and logs the returned HEVC.
 * iris_probe=5 tests TrustZone ownership of a scratch page for secure IOMMU tables.
 * iris_probe=6 encodes a 4032x3024 still as a grid of 512x512 HEVC tiles.
 * Level 7 encodes caller-supplied stills on /dev/hakios-iris, with a full
 * firmware load, encode and stock power-off for each request. It is the
 * default service with cam=5 (iris=0 turns it off; iris_probe=7 also asks for it).
 * The firmware is the phone's own (vpu20_4v.mbn on the NE2213), read from fw/ of
 * the small image (put there from firmware/<phone>/fw) and split here into the
 * PAS metadata and the carveout image.
 * Source: OnePlus SM8450 video-driver (Waipio / Iris2) and SM8450 VideoCC.
 */
#include <arm/caches_internal.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <sys/conf.h>
#include <sys/board/input.h>
#include <sys/board/iris.h>
#include <sys/board/mmio_try.h>
#include <sys/board/carveout.h>
#include <sys/board/smmu_ctx.h>
#include <sys/board/surface_view.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <miscfs/devfs/devfs.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "kernel.h"
#include "board.h"
#include "scm.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern uint64_t kvtophys(vm_offset_t);
extern void loader_log_line(const char *);
extern unsigned long gPhysBase, gPhysSize;

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

#define IRIS_FIRMWARE       (hakios_board()->video_codec.firmware)

#define GCC_VIDEO_PA        ((vm_offset_t)hakios_board()->clocks.gcc + 0x42000UL) /* the video branches' page of GCC */
#define VIDEO_CC_PA         ((vm_offset_t)hakios_board()->video.videocc)
#define IRIS_PA             ((vm_offset_t)hakios_board()->video.iris)
#define IRIS_REG_SIZE       0xf0000UL
#define FW_PA               ((vm_offset_t)hakios_board()->video_codec.memory)
#define FW_SIZE             ((vm_size_t)hakios_board()->video_codec.memory_size)

#define GCC_VIDEO_BCR       0x000
#define GCC_AHB_CBCR        0x004
#define GCC_XO_CBCR         0x028
#define GCC_AXI_CBCR        0x018
#define AXI_RESET           (1u << 2)
#define VIDEO_RCG_CMD       0x8000
#define VIDEO_RCG_CFG       0x8004
#define RCG_UPDATE          1u
#define RCG_HW_CONTROL      (1u << 20)
#define RCG_RATE_MASK       (0x371fu | RCG_HW_CONTROL)
#define PLL_MODE            0x00
#define PLL_OPMODE          0x04
#define PLL_L               0x10
#define PLL_ALPHA           0x14
#define PLL_USER            0x18
#define PLL_USER_HI         0x1c
#define PLL_CONFIG          0x20
#define PLL_CONFIG_HI       0x24
#define PLL_CONFIG_HI1      0x28
#define PLL_OUTPUT          1u
#define PLL_RESET_N         (1u << 2)
#define PLL_LOCK            (1u << 31)
#define VIDEO_CTL_GDSCR     0x804c
#define VIDEO_CTL_CBCR      0x8064
#define VIDEO_CORE_GDSCR    0x809c
#define VIDEO_CORE_CBCR     0x80b0
#define VIDEO_AHB_CBCR      0x80e4
#define VIDEO_XO_CBCR       0x8114
#define VIDEO_SLEEP_CBCR    0x8130
#define CLK_ENABLE          1u
#define CLK_OFF             (1u << 31)
#define GDSC_COLLAPSE       1u
#define GDSC_HW_CONTROL     (1u << 1)
#define GDSC_RETAIN         (1u << 11)
#define GDSC_POWERED        (1u << 31)

#define CTRL_INIT           0xa0048
#define CTRL_STATUS         0xa004c
#define QTBL_INFO           0xa0050
#define QTBL_ADDR           0xa0054
#define HFI_VERSION_INFO    0xa0058
#define SFR_ADDR            0xa005c
#define UC_REGION_ADDR      0xa0064
#define UC_REGION_SIZE      0xa0068
#define H2XSOFTINTEN        0xa0148
#define HOST_DOORBELL       0xa0150
#define X2RPMH              0xa0168
#define WRAPPER_INTR_STATUS 0xb000c
#define WRAPPER_INTR_MASK   0xb0010
#define CORE_CLOCK_CONFIG   0xb0088
#define WRAPPER_TZ_CPU_STATUS 0xc0010
/* Stock Iris2 power-off handshake (msm_vidc_iris2.c, HPG 6.1.1 and 6.1.2). */
#define VCODEC_SS_IDLE      0x00070
#define VCODEC_PIPES        4u
#define MVP_NOC_RESET_REQ   0x1f000
#define MVP_NOC_RESET_ACK   0x1f004
#define AHB_BRIDGE_SYNC_RESET 0xa0160
#define DEBUG_BRIDGE_LPI_CONTROL 0xb0054
#define DEBUG_BRIDGE_LPI_STATUS 0xb0058
#define CPU_NOC_LPI_CONTROL 0xb005c
#define CPU_NOC_LPI_STATUS  0xb0060
#define MVP_NOC_LPI_CONTROL 0xe0000
#define MVP_NOC_LPI_STATUS  0xe0004

#define HFI_IOVA            0x25800000u
#define HFI_DMA_SIZE        0x300000u
#define HFI_SFR_OFFSET      (HFI_DMA_SIZE - 0x2000u)
#define HFI_RING_WORDS      (0xc8000u / sizeof(uint32_t))
#define HFI_CMD_INIT        0x01000001u
#define HFI_POWER_COLLAPSE  0x01000002u
#define HFI_CMD_OPEN        0x01000003u
#define HFI_CMD_CLOSE       0x01000004u
#define HFI_CMD_START       0x01000005u
#define HFI_CMD_STOP        0x01000006u
#define HFI_CMD_DRAIN       0x01000007u
#define HFI_CMD_RESUME      0x01000008u
#define HFI_CMD_BUFFER      0x01000009u
#define HFI_CMD_SUBSCRIBE   0x0100000bu
#define HFI_CMD_SETTINGS    0x0100000cu
#define HFI_IMAGE_VERSION   0x03000001u
#define HFI_DEBUG_LEVEL     0x0300000bu
#define HFI_PROP_CODEC      0x03000100u
#define HFI_PROP_COLOR      0x03000101u
#define HFI_PROP_SECURE     0x03000102u
#define HFI_PROP_BITSTREAM  0x03000103u
#define HFI_PROP_STRIDE     0x03000104u
#define HFI_PROP_CROP       0x03000105u
#define HFI_PROP_PRIORITY   0x03000106u
#define HFI_PROP_PROFILE    0x03000107u
#define HFI_PROP_LEVEL      0x03000108u
#define HFI_PROP_TIER       0x03000109u
#define HFI_PROP_STAGE      0x0300010au
#define HFI_PROP_PIPE       0x0300010bu
#define HFI_PROP_FRAME_RATE 0x0300010cu
#define HFI_PROP_CONCEAL_8  0x0300010du
#define HFI_PROP_CONCEAL_10 0x0300010eu
#define HFI_PROP_BIT_DEPTH  0x0300010fu
#define HFI_PROP_CODED_FRM  0x03000120u
#define HFI_PROP_HOST_COUNT 0x03000123u
#define HFI_PROP_FW_MIN_OUT 0x03000124u
#define HFI_PROP_POC_TYPE   0x03000128u
#define HFI_PROP_RC         0x0300012au
#define HFI_PROP_LAYER_TYPE 0x03000138u
#define HFI_PROP_LAYER_COUNT 0x03000139u
#define HFI_PROP_BITRATE    0x0300013bu
#define HFI_PROP_CQ         0x03000143u
#define HFI_PROP_GRID       0x03000144u
#define HFI_PROP_KEY_FRAME  0x03000145u
#define HFI_PROP_GOP        0x03000146u
#define HFI_PROP_B_FRAMES   0x03000147u
#define HFI_PROP_QUALITY    0x03000148u
#define HFI_PROP_SEQ_HEADER 0x03000149u
#define HFI_PROP_SIGNAL_COLOR 0x03000155u
#define HFI_PROP_DEC_ORDER  0x0300015bu
#define HFI_PROP_DEC_RAP    0x03000169u
#define HFI_PROP_BLUR       0x0300014eu
#define HFI_PROP_RAW        0x03000178u
#define HFI_HOST_REPLY      3u /* Response and interrupt requested. */
#define HFI_HOST_KEEP       4u
#define HFI_FW_SUCCESS      1u
#define HFI_FW_ERROR        0xcu
#define HFI_PORT_NONE       0u
#define HFI_PORT_BITSTREAM  1u
#define HFI_PORT_RAW        2u
#define HFI_PAYLOAD_NONE    0u
#define HFI_PAYLOAD_U32     1u
#define HFI_PAYLOAD_U64     3u
#define HFI_PAYLOAD_STRUCT  5u
#define HFI_PAYLOAD_Q16     8u
#define HFI_PAYLOAD_ENUM    9u
#define HFI_PAYLOAD_PACK32  10u
#define HFI_PAYLOAD_U32_ARR 11u
#define HFI_PAYLOAD_PACK64  13u
#define HFI_DECODE_AVC      1u
#define HFI_DECODE_HEVC     3u
#define HFI_ENCODE_HEVC     4u
#define HFI_COLOR_NV12      1u
#define HFI_COLOR_P010      3u
#define HFI_MODE_PSC        1u
#define HFI_BUF_FLAG_RELEASE 0x00000001u
#define HFI_BUF_FW_RELEASE  0x00000001u
#define HFI_BUF_FW_LAST     0x10000000u
#define IRIS_SESSION_ID     1u
#define IRIS_TEST_WIDTH     256u
#define IRIS_TEST_HEIGHT    128u
#define IRIS_NV12_SIZE      (IRIS_TEST_WIDTH * IRIS_TEST_HEIGHT * 3 / 2)
#define IRIS_MEDIA_IOVA     (HFI_IOVA + HFI_DMA_SIZE)
#define IRIS_MEDIA_SIZE     0x200000u
#define IRIS_PIXEL_IOVA     (IRIS_MEDIA_IOVA + IRIS_MEDIA_SIZE)
#define IRIS_PIXEL_SIZE     0x40000u
#define IRIS_OUTPUT_SIZE    0x20000u
#define IRIS_GRID_WIDTH     HAKIOS_IRIS_WIDTH
#define IRIS_GRID_HEIGHT    HAKIOS_IRIS_HEIGHT
#define IRIS_GRID_TILE      512u
#define IRIS_GRID_STRIDE    4096u
#define IRIS_GRID_LINES     3072u
#define IRIS_GRID_NV12      (IRIS_GRID_STRIDE * IRIS_GRID_LINES * 3 / 2)
#define IRIS_GRID_TILES     (HAKIOS_IRIS_PACKETS - 1)
#define IRIS_GRID_SLOTS     4u
#define IRIS_GRID_OUTPUT    983040u
#define IRIS_GRID_MEDIA     0x880000u
#define IRIS_GRID_PIXELS    0x12c8000u
#define IRIS_ARP_IOVA       0x257c0000u
#define IRIS_ARP_SIZE       204800u
#define HFI_BUF_BITSTREAM   1u
#define HFI_BUF_RAW         2u
#define HFI_BUF_DPB         6u
#define HFI_BUF_BIN         7u
#define HFI_BUF_LINE        8u
#define HFI_BUF_ARP         9u
#define HFI_BUF_COMV        10u
#define HFI_BUF_NON_COMV    11u
#define HFI_BUF_PERSIST     12u
#define HFI_BUF_VPSS        13u

#define PAS_ID              9u
#define PAS_INIT_IMAGE      0x0201
#define PAS_MEM_SETUP       0x0202
#define PAS_AUTH_AND_RESET  0x0205
#define PAS_SHUTDOWN        0x0206
#define SCM_VIDEO_PROTECT   0x0c08
#define SCM_REMOTE_STATE    0x010a
#define SCM_MP_ASSIGN       0x0c16
#define SCM_ASSIGN_ARGS     0x1117u
#define VMID_HLOS           3u
#define VMID_VIDEO_NONPIXEL 11u
#define VM_PERM_R           4u
#define VM_PERM_RW          6u
#define VM_PERM_RWX         7u

#define ELF_PT_LOAD         1u
#define MBN_MAX_SEGMENTS    32u
#define MDT_TYPE_MASK       (7u << 24)
#define MDT_TYPE_HASH       (2u << 24)
#define MDT_RELOCATABLE     (1u << 27)
#define HFI_PROP_UBWC       0x03000003u

/* The firmware file, checked once: where PAS metadata and each load segment come from. */
static struct {
	const uint8_t *file;
	uint32_t header_size, hash_offset, hash_size, loads;
	struct {
		uint32_t offset, destination, size;
	} load[MBN_MAX_SEGMENTS];
	bool reported;
} fw;

/* HFI Gen2 system init with Waipio's LPDDR5 UBWC defaults, in hfi_packet_sys_init()'s order. */
#define HFI_U32_PACKET(type, flags, id, value) 36u, (type), (flags), HFI_PAYLOAD_U32, 0u, (id), 0u, 0u, (value)
static const uint32_t hfi_init_message[] = {
	32u + 8u * 36u, 0u, 0u, 0u, 0u, 0u, 0u, 8u,
	HFI_U32_PACKET(HFI_CMD_INIT, 7u, 0u, 1u),
	HFI_U32_PACKET(HFI_PROP_UBWC, 0u, 1u, 8u),
	HFI_U32_PACKET(HFI_PROP_UBWC + 1u, 0u, 2u, 32u),
	HFI_U32_PACKET(HFI_PROP_UBWC + 2u, 0u, 3u, 16u),
	HFI_U32_PACKET(HFI_PROP_UBWC + 3u, 0u, 4u, 0u),
	HFI_U32_PACKET(HFI_PROP_UBWC + 4u, 0u, 5u, 1u),
	HFI_U32_PACKET(HFI_PROP_UBWC + 5u, 0u, 6u, 1u),
	HFI_U32_PACKET(HFI_PROP_UBWC + 6u, 0u, 7u, 1u),
};

/* The image version request, a property read with interrupt and response. */
static const uint32_t hfi_version_message[] = {
	64u, 0u, 1u, 0u, 0u, 0u, 0u, 1u,
	32u, HFI_IMAGE_VERSION, 0xbu, HFI_PAYLOAD_NONE, 0u, 8u, 0u, 0u,
};

struct iris_change {
	vm_offset_t reg;
	uint32_t old, mask, status;
	bool rcg;
};

struct hfi_buffer {
	uint32_t type, index;
	uint64_t address;
	uint32_t address_offset, buffer_size, data_offset, data_size;
	uint64_t timestamp;
	uint32_t flags, reserved[5];
};

struct iris_probe {
	vm_offset_t gcc, cc, regs, backing, queues, metadata;
	vm_offset_t media_backing, media, arp_backing;
	uint64_t arp_pa;
	struct iris_change changes[28];
	unsigned count, codec_mark;
	unsigned command_header, command_packet;
	unsigned media_size, pixel_size;
	unsigned pending_read, pending_count;
	struct hfi_buffer pending[10]; /* At most ten 96-byte packets per 1024-byte reply. */
	struct hakios_iris_still *still;
	struct hakios_cam_power power;
	struct hakios_smmu_context *smmu;
	struct hakios_smmu_context *pixels;
	struct hakios_smmu_context *arp;
	bool mapped, pas_initialized, auth_attempted;
	bool media_mapped, pixels_mapped, arp_assignment_attempted, grid, codec_on;
};

_Static_assert(sizeof(struct hfi_buffer) == 64, "Iris2 buffer ABI");

struct hfi_queue {
	uint32_t status, address, type, words, packet_size, dropped;
	uint32_t rx_watermark, tx_watermark, rx_request, tx_request;
	uint32_t rx_irq, tx_irq, read_index, write_index;
};

struct hfi_table {
	uint32_t version, size, queue_offset, queue_header_size, count, active;
	uint64_t host_cookie;
	char name[256];
	struct hfi_queue queue[3];
};

_Static_assert(sizeof(struct hfi_table) == 0x1c8, "Iris2 queue table ABI");
_Static_assert(sizeof(struct hfi_queue) == 56, "Iris2 queue header ABI");

SYSCTL_DECL(_kern_hakios);
static int iris_result;
SYSCTL_INT(_kern_hakios, OID_AUTO, iris_probe, CTLFLAG_RD | CTLFLAG_LOCKED,
    &iris_result, 0, "Iris2 diagnostic: 0 pending, 1 pass, -1 failed, -2 teardown failed");

static void iris_log(const char *, ...) __printflike(1, 2);

static void
iris_log(const char *format, ...)
{
	char line[256];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	loader_log_line(line);
}

static bool
read_reg(vm_offset_t reg, uint32_t *value)
{
	return hakios_mmio_try_read32((const volatile void *)reg, value) == 0 && *value != UINT32_MAX;
}

static bool
write_reg(vm_offset_t reg, uint32_t value)
{
	if (hakios_mmio_try_write32((volatile void *)reg, value) != 0) {
		return false;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

static bool
poll_reg(vm_offset_t reg, uint32_t mask, uint32_t want, unsigned timeout_us)
{
	for (unsigned elapsed = 0; elapsed < timeout_us; elapsed += 10) {
		uint32_t value;
		if (!read_reg(reg, &value)) {
			return false;
		}
		if ((value & mask) == want) {
			return true;
		}
		delay(10);
	}
	return false;
}

static bool
change_reg(struct iris_probe *p, vm_offset_t reg, uint32_t mask, uint32_t want,
    uint32_t status, uint32_t ready, bool rcg)
{
	uint32_t old;
	if (p->count == sizeof(p->changes) / sizeof(p->changes[0]) || !read_reg(reg, &old)) {
		return false;
	}
	if ((old & mask) != want) {
		p->changes[p->count++] = (struct iris_change){ reg, old, mask, status, rcg };
		if (!write_reg(reg, (old & ~mask) | want)) {
			return false;
		}
		if (rcg && (!write_reg(reg - 4, RCG_UPDATE) || !poll_reg(reg - 4, RCG_UPDATE, 0, 2000))) {
			return false;
		}
	}
	return poll_reg(reg, mask | status, want | ready, 4000);
}

static bool
enable_clock(struct iris_probe *p, vm_offset_t reg, bool wait)
{
	bool ok = change_reg(p, reg, CLK_ENABLE, CLK_ENABLE, wait ? CLK_OFF : 0, 0, false);
	uint32_t value = UINT32_MAX;
	(void)read_reg(reg, &value);
	iris_log("iris_probe: clock %s+%#lx %#x%s\n", reg >= p->cc && reg < p->cc + 0x10000 ? "VideoCC" : "GCC",
	    (unsigned long)(reg >= p->cc && reg < p->cc + 0x10000 ? reg - p->cc : reg - p->gcc),
	    value, ok ? "" : " failed");
	return ok;
}

static void
log_video_cc(const struct iris_probe *p)
{
	const unsigned offsets[] = { 0, VIDEO_RCG_CMD, VIDEO_CTL_GDSCR, VIDEO_CTL_CBCR,
		VIDEO_CORE_GDSCR, VIDEO_CORE_CBCR, VIDEO_AHB_CBCR, VIDEO_XO_CBCR, VIDEO_SLEEP_CBCR };
	for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
		uint32_t value = UINT32_MAX;
		bool ok = read_reg(p->cc + offsets[i], &value);
		iris_log("iris_probe: VideoCC+%#x %#x%s\n", offsets[i], value, ok ? "" : " unreadable");
	}
}

static bool
enable_domain(struct iris_probe *p, vm_offset_t reg)
{
	uint32_t old = UINT32_MAX;
	if (!read_reg(reg, &old) || (old & (GDSC_HW_CONTROL | GDSC_POWERED))) {
		iris_log("iris_probe: cannot acquire GDSC %#lx (%#x)\n", (unsigned long)(reg - p->cc), old);
		return false;
	}
	return change_reg(p, reg, GDSC_COLLAPSE | GDSC_RETAIN, GDSC_RETAIN,
	           GDSC_POWERED, GDSC_POWERED, false);
}

static bool
enable_pll(struct iris_probe *p)
{
	uint32_t mode, user;
	if (!read_reg(p->cc + PLL_MODE, &mode) || !read_reg(p->cc + PLL_USER, &user) ||
	    (mode & (PLL_OUTPUT | PLL_LOCK)) || (user & (1u << 25))) {
		return false;
	}
	/*
	 * Stock Waipio Lucid EVO PLL0 settings (cal_l 0x44) at 1332 MHz: L 69 and alpha 0.375 of 19.2 MHz. That is the
	 * top of the stock mvs0 table (576, 720, 1014, 1098, 1332 MHz; the codec's 240..444 MHz in the device tree's
	 * qcom,allowed-clock-rates, a third of it), allowed at the nominal corner, which hakios_cam_power_vote holds on
	 * MMCX and MXC. At 576 MHz (192 MHz in the codec, below stock's lowest) a 7 MB dark-room photograph took
	 * 385 ms on Iris2, bound by its entropy coder.
	 */
	static const struct { unsigned reg; uint32_t value; } config[] = {
		{ PLL_L, 0x00440045 }, { PLL_ALPHA, 0x6000 }, { PLL_CONFIG, 0x20485699 },
		{ PLL_CONFIG_HI, 0x00182261 }, { PLL_CONFIG_HI1, 0x32aa299c },
		{ PLL_USER, 0 }, { PLL_USER_HI, 0x805 },
	};
	for (unsigned i = 0; i < sizeof(config) / sizeof(config[0]); ++i) {
		if (!change_reg(p, p->cc + config[i].reg, UINT32_MAX, config[i].value, 0, 0, false)) {
			iris_log("iris_probe: PLL0 configuration failed at %#x\n", config[i].reg);
			return false;
		}
	}
	if (!change_reg(p, p->cc + PLL_OPMODE, 1, 0, 0, 0, false) ||
	    !change_reg(p, p->cc + PLL_MODE, PLL_RESET_N, PLL_RESET_N, 0, 0, false) ||
	    !change_reg(p, p->cc + PLL_OPMODE, 1, 1, 0, 0, false) ||
	    !poll_reg(p->cc + PLL_MODE, PLL_LOCK, PLL_LOCK, 1000) ||
	    !change_reg(p, p->cc + PLL_USER, 7, 7, 0, 0, false) ||
	    !change_reg(p, p->cc + PLL_MODE, PLL_OUTPUT, PLL_OUTPUT, 0, 0, false)) {
		return false;
	}
	iris_log("iris_probe: VideoCC PLL0 locked at 1332 MHz\n");
	return true;
}

static bool
power_up(struct iris_probe *p, unsigned level, const char **step)
{
	*step = "GCC video AHB/XO";
	iris_log("iris_probe: enabling GCC video gates\n");
	if (!enable_clock(p, p->gcc + GCC_AHB_CBCR, true) ||
	    !enable_clock(p, p->gcc + GCC_XO_CBCR, true)) {
		return false;
	}
	*step = "GCC video reset state";
	uint32_t reset = UINT32_MAX;
	if (!read_reg(p->gcc + GCC_VIDEO_BCR, &reset)) {
		return false;
	}
	iris_log("iris_probe: GCC video BCR %#x\n", reset);
	if ((reset & 1u) && !change_reg(p, p->gcc + GCC_VIDEO_BCR, 1, 0, 0, 0, false)) {
		return false;
	}
	*step = "VideoCC AHB/XO/sleep";
	iris_log("iris_probe: enabling VideoCC interface gates\n");
	if (!enable_clock(p, p->cc + VIDEO_AHB_CBCR, true)) {
		uint32_t ahb, gdsc;
		/* On NE2213 the local AHB enable reads zero with GCC AHB on.
		 * Proceed only if the VideoCC control bus is already responding. */
		if (!read_reg(p->cc + VIDEO_AHB_CBCR, &ahb) || ahb != 0 ||
		    !read_reg(p->cc + VIDEO_CTL_GDSCR, &gdsc) || !(gdsc & GDSC_COLLAPSE)) {
			log_video_cc(p);
			return false;
		}
		iris_log("iris_probe: local AHB enable reads zero, controller GDSC accessible (%#x)\n", gdsc);
	}
	if (!enable_clock(p, p->cc + VIDEO_XO_CBCR, true) ||
	    !enable_clock(p, p->cc + VIDEO_SLEEP_CBCR, false)) {
		log_video_cc(p);
		return false;
	}
	*step = "controller GDSC";
	iris_log("iris_probe: enabling controller GDSC\n");
	if (!enable_domain(p, p->cc + VIDEO_CTL_GDSCR)) {
		return false;
	}
	*step = "controller bridge resets and AXI clock";
	uint32_t axi, ctl;
	vm_offset_t axi_reg = p->gcc + GCC_AXI_CBCR;
	vm_offset_t ctl_reg = p->cc + VIDEO_CTL_CBCR;
	if (!read_reg(axi_reg, &axi) || (axi & (CLK_ENABLE | AXI_RESET)) ||
	    !read_reg(ctl_reg, &ctl) || (ctl & (CLK_ENABLE | AXI_RESET)) ||
	    !change_reg(p, axi_reg, AXI_RESET, AXI_RESET, 0, 0, false)) {
		return false;
	}
	delay(1000);
	if (!change_reg(p, ctl_reg, AXI_RESET, AXI_RESET, 0, 0, false)) {
		return false;
	}
	delay(1000);
	if (!write_reg(axi_reg, axi) || !poll_reg(axi_reg, AXI_RESET, 0, 2000) ||
	    !write_reg(ctl_reg, ctl) || !poll_reg(ctl_reg, AXI_RESET, 0, 2000) ||
	    !enable_clock(p, axi_reg, false)) {
		return false;
	}
	*step = "VideoCC PLL0";
	if (level >= 2 && !enable_pll(p)) {
		return false;
	}
	/* Use TCXO for register access alone and the stock PLL for the firmware. */
	*step = "VideoCC source and controller clock";
	iris_log("iris_probe: selecting %s and enabling the controller clock\n", level >= 2 ? "PLL0" : "TCXO");
	uint32_t rate_mask = level >= 2 ? RCG_RATE_MASK : RCG_RATE_MASK & ~RCG_HW_CONTROL;
	if (!poll_reg(p->cc + VIDEO_RCG_CMD, RCG_UPDATE, 0, 2000) ||
	    !change_reg(p, p->cc + VIDEO_RCG_CFG, rate_mask, level >= 2 ? RCG_HW_CONTROL | 0x101 : 0, 0, 0, true) ||
	    !enable_clock(p, p->cc + VIDEO_CTL_CBCR, true)) {
		return false;
	}
	*step = "codec GDSC and clock";
	iris_log("iris_probe: enabling codec GDSC and clock\n");
	p->codec_mark = p->count;
	if (!enable_domain(p, p->cc + VIDEO_CORE_GDSCR) ||
	    !enable_clock(p, p->cc + VIDEO_CORE_CBCR, true)) {
		return false;
	}
	*step = "powered codec registers";
	uint32_t status, wrapper;
	if (!read_reg(p->regs + CTRL_STATUS, &status) || !read_reg(p->regs + CORE_CLOCK_CONFIG, &wrapper)) {
		return false;
	}
	iris_log("iris_probe: power on, control status %#x, wrapper clock %#x\n", status, wrapper);
	p->codec_on = true;
	return true;
}

static bool
restore_changes(struct iris_probe *p, unsigned down_to)
{
	bool ok = true;
	while (p->count > down_to) {
		const struct iris_change *change = &p->changes[--p->count];
		uint32_t value;
		bool restored = read_reg(change->reg, &value) &&
		    write_reg(change->reg, (value & ~change->mask) | (change->old & change->mask));
		if (restored && change->rcg) {
			restored = write_reg(change->reg - 4, RCG_UPDATE) &&
			    poll_reg(change->reg - 4, RCG_UPDATE, 0, 2000);
		}
		if (restored) {
			uint32_t bits = change->mask | change->status;
			restored = poll_reg(change->reg, bits, change->old & bits, 4000);
		}
		if (!restored) {
			iris_log("iris_probe: restore failed for MMIO %#lx mask %#x\n",
			    (unsigned long)change->reg, change->mask);
			ok = false;
		}
	}
	return ok;
}

static void
poll_logged(struct iris_probe *p, unsigned reg, uint32_t mask, uint32_t want, const char *name)
{
	if (!poll_reg(p->regs + reg, mask, want, 2000)) {
		uint32_t value = UINT32_MAX;
		(void)read_reg(p->regs + reg, &value);
		iris_log("iris_probe: power-off %s not acknowledged (%#x)\n", name, value);
	}
}

/* Stock __power_off_iris2_hardware, the codec clock and GDSC, then the NoC
 * low-power requests of __power_off_iris2_controller. The controller clocks
 * and GDSC follow in restore_power. */
static bool
quiesce_codec(struct iris_probe *p)
{
	if (!p->codec_on) {
		return true;
	}
	p->codec_on = false;
	vm_offset_t r = p->regs;
	for (unsigned i = 0; i < VCODEC_PIPES; ++i) {
		poll_logged(p, VCODEC_SS_IDLE + 4 * i, 0x400000, 0x400000, "codec pipe idle");
	}
	bool ok = write_reg(r + MVP_NOC_RESET_REQ, 3);
	poll_logged(p, MVP_NOC_RESET_ACK, 3, 3, "MVP NoC reset assert");
	ok = write_reg(r + MVP_NOC_RESET_REQ, 0) && ok;
	poll_logged(p, MVP_NOC_RESET_ACK, 3, 0, "MVP NoC reset release");
	ok = write_reg(r + AHB_BRIDGE_SYNC_RESET, 3) && write_reg(r + AHB_BRIDGE_SYNC_RESET, 2) &&
	    write_reg(r + AHB_BRIDGE_SYNC_RESET, 0) && ok;
	/* The codec clock and GDSC, and the wrapper settings made after them. */
	ok = restore_changes(p, p->codec_mark) && ok;
	uint32_t value = 0;
	ok = write_reg(r + X2RPMH, 3) && ok;
	ok = read_reg(r + MVP_NOC_LPI_CONTROL, &value) && write_reg(r + MVP_NOC_LPI_CONTROL, value | 1) && ok;
	poll_logged(p, MVP_NOC_LPI_STATUS, 1, 1, "MVP NoC low power");
	ok = read_reg(r + CPU_NOC_LPI_CONTROL, &value) && write_reg(r + CPU_NOC_LPI_CONTROL, value | 1) && ok;
	poll_logged(p, CPU_NOC_LPI_STATUS, 1, 1, "CPU NoC low power");
	ok = write_reg(r + DEBUG_BRIDGE_LPI_CONTROL, 7) && ok;
	poll_logged(p, DEBUG_BRIDGE_LPI_STATUS, 7, 7, "debug bridge low power");
	ok = write_reg(r + DEBUG_BRIDGE_LPI_CONTROL, 0) && ok;
	poll_logged(p, DEBUG_BRIDGE_LPI_STATUS, UINT32_MAX, 0, "debug bridge release");
	iris_log("iris_probe: codec power-off handshake %s\n", ok ? "done" : "failed");
	return ok;
}

static bool
restore_power(struct iris_probe *p)
{
	bool ok = quiesce_codec(p);
	ok = restore_changes(p, 0) && ok;
	return hakios_cam_power_vote(&p->power, HAKIOS_RPMH_IRIS, false) && ok;
}

static bool
scm(const char *name, uint32_t op, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	/* (resumed until it ends: a call given up half done stays TrustZone's, and the next one never returns) */
	uint64_t answer = 0;
	int result = hakios_scm_call4(SCM_64 | SCM_SIP | op, arginfo, a, b, c, d, &answer);
	if (result == SCM_GAVE_UP) {
		iris_log("iris_probe: %s SCM interrupted repeatedly\n", name);
		return false;
	}
	iris_log("iris_probe: %s SCM %d, result %#llx\n", name, result, answer);
	return result == 0 && answer == 0;
}

static void
hfi_sync(const volatile void *addr, unsigned size)
{
	flush_dcache64((addr64_t)addr, size, FALSE);
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* Stock SMMU tables remain writable by HLOS. The ARP payload is owned by video. */
static bool
video_memory_ownership(uint64_t pa, unsigned long size, bool tables, bool grant)
{
	struct iris_assign_request {
		_Alignas(64) uint64_t region[2];
		_Alignas(64) uint32_t sources[2];
		_Alignas(64) struct {
			uint32_t vmid, permissions;
			uint64_t context;
			uint32_t context_size, reserved;
		} destinations[2];
		_Alignas(64) uint64_t extra_args[4];
	};
	vm_offset_t request = 0;
	const unsigned flags = KMA_KOBJECT | KMA_ZERO | KMA_DATA;
	if (!pa || kmem_alloc(kernel_map, &request, PAGE_SIZE, flags, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	uint64_t request_pa = kvtophys(request);
	if (!request_pa) {
		kmem_free(kernel_map, request, PAGE_SIZE);
		return false;
	}
	struct iris_assign_request *args = (void *)request;
	uint64_t sources_pa = request_pa + offsetof(struct iris_assign_request, sources);
	uint64_t destinations_pa = request_pa + offsetof(struct iris_assign_request, destinations);
	uint64_t extra_pa = request_pa + offsetof(struct iris_assign_request, extra_args);
	args->region[0] = pa;
	args->region[1] = size;
	args->extra_args[0] = sizeof(args->sources[0]);
	args->extra_args[1] = destinations_pa;
	args->extra_args[2] = sizeof(args->destinations[0]);
	args->sources[0] = grant || tables ? VMID_HLOS : VMID_VIDEO_NONPIXEL;
	args->destinations[0].permissions = VM_PERM_RWX;
	args->destinations[0].vmid = VMID_HLOS;
	if (grant && tables) {
		args->destinations[0].permissions = VM_PERM_RW;
		args->destinations[1].vmid = VMID_VIDEO_NONPIXEL;
		args->destinations[1].permissions = VM_PERM_R;
		args->extra_args[2] = sizeof(args->destinations);
	} else if (grant) {
		args->destinations[0].vmid = VMID_VIDEO_NONPIXEL;
		args->destinations[0].permissions = VM_PERM_RW;
	} else if (tables) {
		args->sources[1] = VMID_VIDEO_NONPIXEL;
		args->extra_args[0] = sizeof(args->sources);
	}
	hfi_sync(args, sizeof(*args));
	const char *name = tables ? (grant ? "secure table assignment" : "secure table return") :
	    (grant ? "secure ARP assignment" : "secure ARP return");
	bool ok = scm(name, SCM_MP_ASSIGN, SCM_ASSIGN_ARGS, request_pa,
	    sizeof(args->region), sources_pa, extra_pa);
	kmem_free(kernel_map, request, PAGE_SIZE);
	return ok;
}

static bool
video_table_ownership(unsigned long long pa, unsigned long size, bool grant)
{
	return video_memory_ownership(pa, size, true, grant);
}

static int
probe_table_assignment(void)
{
	vm_offset_t backing = 0;
	const unsigned flags = KMA_KOBJECT | KMA_ZERO | KMA_DATA;
	if (kmem_alloc(kernel_map, &backing, PAGE_SIZE, flags, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return -1;
	}
	uint64_t pa = kvtophys(backing);
	if (!pa) {
		kmem_free(kernel_map, backing, PAGE_SIZE);
		return -1;
	}
	volatile uint64_t *sentinel = (void *)backing;
	*sentinel = UINT64_C(0x4952495332505445);
	hfi_sync(sentinel, PAGE_SIZE);
	if (!video_table_ownership(pa, PAGE_SIZE, true) ||
	    !video_table_ownership(pa, PAGE_SIZE, false)) {
		iris_log("iris_probe: retaining scratch page after uncertain ownership\n");
		return -2;
	}
	int result = *sentinel == UINT64_C(0x4952495332505445) ? 1 : -1;
	kmem_free(kernel_map, backing, PAGE_SIZE);
	return result;
}

/*
 * The HFI queues' and the secure ARP buffer's physically contiguous memory. /dev/hakios-iris (level 7) takes both
 * once, when it starts and memory is not yet in pieces, and every photograph reuses them: a 3 MiB contiguous
 * allocation made per photograph failed on the third one in a Camera.app session (Live Photo's staging moves 41 MB
 * buffers), and that photograph went to the software encoder. The diagnostic levels allocate per run as before.
 */
static vm_offset_t kept_hfi_backing, kept_arp_backing;
static bool keep_backings;

static bool
contig_backing(vm_offset_t *backing, vm_offset_t *kept, vm_size_t size, const char *what)
{
	if (keep_backings && *kept) {
		*backing = *kept;
		bzero((void *)*backing, size);
		return true;
	}
	kern_return_t kr = kmem_alloc_contig(kernel_map, backing, size, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS) {
		*backing = 0;
		iris_log("iris_probe: %s: %lu contiguous bytes not allocated (%d)\n", what, (unsigned long)size, kr);
		return false;
	}
	if (keep_backings) {
		*kept = *backing;
	}
	return true;
}

/* Free a contiguous backing, or keep it for the next request. */
static void
free_backing(vm_offset_t backing, vm_offset_t kept, vm_size_t size)
{
	if (!keep_backings || backing != kept) {
		kmem_free(kernel_map, backing, size);
	}
}

static bool
setup_queues(struct iris_probe *p, bool encode)
{
	if (!contig_backing(&p->backing, &kept_hfi_backing, HFI_DMA_SIZE, "HFI queues")) {
		return false;
	}
	uint64_t pa = kvtophys(p->backing);
	if (!pa) {
		iris_log("iris_probe: HFI queues: no physical address\n");
		return false;
	}
	/* Use the uncached CPU alias for all queue accesses after clearing the
	 * cached alias. Firmware treats the shared window as uncached. This
	 * also avoids cleaning a line the other side may be updating. */
	hfi_sync((void *)p->backing, HFI_DMA_SIZE);
	p->queues = ml_io_map_unmappable(pa, HFI_DMA_SIZE, VM_WIMG_WCOMB);
	if (!p->queues) {
		iris_log("iris_probe: HFI queues: no uncached mapping\n");
		return false;
	}
	p->smmu = hakios_smmu_claim(0x2180, 0x400, HFI_IOVA,
	    HFI_DMA_SIZE + (encode ? p->media_size : 0), "Iris2 HFI");
	if (!p->smmu) {
		iris_log("iris_probe: HFI queues: SMMU context not claimed\n");
		return false;
	}
	if (hakios_smmu_map(p->smmu, HFI_IOVA, pa, HFI_DMA_SIZE, HAKIOS_SMMU_READ | HAKIOS_SMMU_WRITE)) {
		iris_log("iris_probe: HFI queues: SMMU map failed\n");
		return false;
	}
	p->mapped = true;
	struct hfi_table *table = (struct hfi_table *)p->queues;
	*table = (struct hfi_table){ .size = sizeof(*table), .queue_offset = offsetof(struct hfi_table, queue),
		.queue_header_size = sizeof(struct hfi_queue), .count = 3, .active = 3, .name = "msm_v4l2_vidc" };
	for (unsigned i = 0; i < 3; ++i) {
		table->queue[i] = (struct hfi_queue){ .status = 1,
			.address = HFI_IOVA + sizeof(*table) + i * HFI_RING_WORDS * sizeof(uint32_t),
			.type = 0x01010000u | i, .words = HFI_RING_WORDS,
			.rx_watermark = 1, .tx_watermark = 1, .rx_request = i != 2 };
	}
	*(uint32_t *)(p->queues + HFI_SFR_OFFSET) = 0x1000;
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

static uint32_t
read32(const uint8_t *at)
{
	uint32_t value;
	memcpy(&value, at, sizeof(value));
	return value;
}

static uint16_t
read16(const uint8_t *at)
{
	uint16_t value;
	memcpy(&value, at, sizeof(value));
	return value;
}

/* Split the MBN as the stock mdt loader does: headers plus hash segment, then the load segments by address. */
static bool
parse_firmware(void)
{
	if (fw.loads) {
		return true;
	}
	uint64_t size = 0;
	const uint8_t *file = hakios_image_file("fw", IRIS_FIRMWARE, &size, NULL);
	const char *problem = NULL;
	uint32_t phoff = 0, phnum = 0;
	if (!file) {
		problem = "not in the boot image";
	} else if (size < 52 || size > UINT32_MAX || memcmp(file, "\x7f" "ELF\x01\x01\x01", 7) != 0 ||
	    read16(file + 42) != 32) {
		problem = "not an ELF32 image";
	} else {
		phoff = read32(file + 28);
		phnum = read16(file + 44);
		if (phoff < 52 || phnum < 2 || phnum > MBN_MAX_SEGMENTS || phoff + 32u * phnum > size) {
			problem = "invalid program header table";
		}
	}
	uint32_t header_size = 0, hash_offset = 0, hash_size = 0, hashes = 0, loads = 0;
	uint32_t offset[MBN_MAX_SEGMENTS], address[MBN_MAX_SEGMENTS], file_size[MBN_MAX_SEGMENTS], memory_size[MBN_MAX_SEGMENTS];
	bool relocatable = false;
	if (!problem) {
		header_size = read32(file + phoff + 16);
		if (read32(file + phoff) == ELF_PT_LOAD || header_size < phoff + 32u * phnum || header_size > size) {
			problem = "invalid PAS metadata headers";
		}
	}
	for (uint32_t i = 1; !problem && i < phnum; i++) {
		const uint8_t *ph = file + phoff + 32u * i;
		uint32_t type = read32(ph), flags = read32(ph + 24);
		if ((flags & MDT_TYPE_MASK) == MDT_TYPE_HASH) {
			hash_offset = read32(ph + 4);
			hash_size = read32(ph + 16);
			hashes++;
		} else if (type == ELF_PT_LOAD && read32(ph + 20)) {
			/* Insertion by physical address. */
			uint32_t at = loads++;
			while (at && address[at - 1] > read32(ph + 12)) {
				offset[at] = offset[at - 1];
				address[at] = address[at - 1];
				file_size[at] = file_size[at - 1];
				memory_size[at] = memory_size[at - 1];
				at--;
			}
			offset[at] = read32(ph + 4);
			address[at] = read32(ph + 12);
			file_size[at] = read32(ph + 16);
			memory_size[at] = read32(ph + 20);
			relocatable = relocatable || (flags & MDT_RELOCATABLE);
		}
	}
	if (!problem && (hashes != 1 || hash_offset < header_size || !hash_size ||
	    (uint64_t)hash_offset + hash_size > size || header_size + hash_size > PAGE_SIZE)) {
		problem = "invalid PAS hash segment";
	}
	if (!problem && (!loads || !relocatable)) {
		problem = "no relocatable load segments";
	}
	uint64_t end = 0;
	for (uint32_t i = 0; !problem && i < loads; i++) {
		uint64_t at = address[i] - address[0];
		if (at < end || at + memory_size[i] > FW_SIZE || file_size[i] > memory_size[i] ||
		    (file_size[i] && (uint64_t)offset[i] + file_size[i] > size)) {
			problem = "invalid load segment";
		}
		fw.load[i].offset = offset[i];
		fw.load[i].destination = (uint32_t)at;
		fw.load[i].size = file_size[i];
		end = at + memory_size[i];
	}
	if (!problem && ((end + 0xfff) & ~0xfffull) != FW_SIZE) {
		problem = "span differs from the stock PAS memory";
	}
	if (problem) {
		if (!fw.reported) {
			iris_log("iris_probe: fw/%s %s\n", IRIS_FIRMWARE, problem);
		}
		fw.reported = true;
		return false;
	}
	fw.file = file;
	fw.header_size = header_size;
	fw.hash_offset = hash_offset;
	fw.hash_size = hash_size;
	fw.loads = loads;
	iris_log("iris_probe: fw/%s, %llu bytes: %u load segments, %#x bytes of PAS metadata\n", IRIS_FIRMWARE, size,
	    loads, header_size + hash_size);
	return true;
}

static bool
load_firmware(struct iris_probe *p, const char **step)
{
	*step = "firmware";
	if (!parse_firmware()) {
		return false;
	}
	*step = "reserved firmware memory";
	if (FW_PA < gPhysBase + gPhysSize && FW_PA + FW_SIZE > gPhysBase) {
		return false;
	}
	*step = "PAS metadata allocation";
	if (kmem_alloc(kernel_map, &p->metadata, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	uint64_t pa = kvtophys(p->metadata);
	if (!pa) {
		return false;
	}
	memcpy((void *)p->metadata, fw.file, fw.header_size);
	memcpy((void *)(p->metadata + fw.header_size), fw.file + fw.hash_offset, fw.hash_size);
	hfi_sync((void *)p->metadata, PAGE_SIZE);
	*step = "PAS INIT_IMAGE";
	if (!scm("PAS INIT_IMAGE", PAS_INIT_IMAGE, 2 | (2 << 6), PAS_ID, pa, 0, 0)) {
		return false;
	}
	p->pas_initialized = true;
	*step = "PAS MEM_SETUP";
	if (!scm("PAS MEM_SETUP", PAS_MEM_SETUP, 3, PAS_ID, FW_PA, FW_SIZE, 0)) {
		return false;
	}
	*step = "copy stock firmware";
	vm_offset_t firmware = ml_io_map_unmappable(FW_PA, FW_SIZE, VM_WIMG_WCOMB);
	if (!firmware) {
		return false;
	}
	/* (plain word stores: carveout.h) */
	hakios_carveout_clear((volatile void *)firmware, FW_SIZE);
	for (uint32_t i = 0; i < fw.loads; i++) {
		hakios_carveout_copy((volatile void *)(firmware + fw.load[i].destination), fw.file + fw.load[i].offset,
		    fw.load[i].size);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	ml_io_unmap(firmware, FW_SIZE);
	*step = "PAS AUTH_AND_RESET";
	p->auth_attempted = true;
	return scm("PAS AUTH_AND_RESET", PAS_AUTH_AND_RESET, 1, PAS_ID, 0, 0, 0);
}

static bool
boot_codec(struct iris_probe *p)
{
	vm_offset_t regs = p->regs;
	/* Poll the message queue. Leave the hardware-to-host IRQ masked. */
	if (!change_reg(p, regs + WRAPPER_INTR_MASK, 0xc, 0xc, 0, 0, false) ||
	    !change_reg(p, regs + CORE_CLOCK_CONFIG, 0x11, 0, 0, 0, false) ||
	    !write_reg(regs + UC_REGION_ADDR, HFI_IOVA) ||
	    !write_reg(regs + UC_REGION_SIZE, HFI_DMA_SIZE) ||
	    !write_reg(regs + QTBL_ADDR, HFI_IOVA) || !write_reg(regs + QTBL_INFO, 1) ||
	    !write_reg(regs + SFR_ADDR, HFI_IOVA + HFI_SFR_OFFSET + 1) ||
	    !write_reg(regs + CTRL_INIT, 1) ||
	    !write_reg(regs + HFI_VERSION_INFO, 1)) {
		return false;
	}
	uint32_t status = 0;
	for (unsigned i = 0; i < 2000; ++i) {
		if (!read_reg(regs + CTRL_STATUS, &status) || (status & 0xfe)) {
			iris_log("iris_probe: codec boot control error %#x\n", status);
			return false;
		}
		if (status & 1) {
			iris_log("iris_probe: codec boot control ready %#x\n", status);
			return write_reg(regs + H2XSOFTINTEN, 1) && write_reg(regs + X2RPMH, 0);
		}
		delay(50);
	}
	uint32_t init = UINT32_MAX, cpu = UINT32_MAX, intr = UINT32_MAX;
	(void)read_reg(regs + CTRL_INIT, &init);
	(void)read_reg(regs + WRAPPER_TZ_CPU_STATUS, &cpu);
	(void)read_reg(regs + WRAPPER_INTR_STATUS, &intr);
	iris_log("iris_probe: codec boot control timed out (init %#x status %#x cpu %#x irq %#x)\n",
	    init, status, cpu, intr);
	return false;
}

static bool
hfi_send(struct iris_probe *p, const void *packet, unsigned size)
{
	volatile struct hfi_table *table = (volatile struct hfi_table *)p->queues;
	volatile struct hfi_queue *queue = &table->queue[0];
	unsigned words = size / sizeof(uint32_t);
	unsigned start = queue->write_index;
	unsigned read = __atomic_load_n(&queue->read_index, __ATOMIC_ACQUIRE);
	if (start >= HFI_RING_WORDS || read >= HFI_RING_WORDS || (size & 3) || words >= HFI_RING_WORDS) {
		return false;
	}
	unsigned free_words = read > start ? read - start - 1 : HFI_RING_WORDS - start + read - 1;
	if (words > free_words) {
		return false;
	}
	const uint32_t *src = (const uint32_t *)packet;
	volatile uint32_t *ring = (volatile uint32_t *)(p->queues + sizeof(*table));
	unsigned at = start;
	for (unsigned w = 0; w < words; ++w) {
		ring[at] = src[w];
		if (++at == HFI_RING_WORDS) {
			at = 0;
		}
	}
	/* Publish payload before the write index, then ring the MMIO doorbell. */
	__atomic_store_n(&queue->write_index, at, __ATOMIC_RELEASE);
	__asm__ volatile ("dsb sy" ::: "memory");
	return write_reg(p->regs + HOST_DOORBELL, 1);
}

static int
hfi_response(struct iris_probe *p, const uint32_t *words, unsigned count,
    uint32_t session, uint32_t wanted)
{
	if (count < 8 || (words[1] != 0 && words[1] != session)) {
		return -1;
	}
	int result = 0;
	unsigned at = 8;
	for (unsigned i = 0; i < words[7]; ++i) {
		if (count - at < 8) {
			return -1;
		}
		const uint32_t *pkt = words + at;
		unsigned size = pkt[0];
		if ((size & 3) || size < 32 || size / 4 > count - at) {
			return -1;
		}
		if (pkt[1] != HFI_CMD_BUFFER || (pkt[2] & HFI_FW_ERROR)) {
			iris_log("iris_probe: HFI packet type %#x flags %#x bytes %u id %u port %u\n",
			    pkt[1], pkt[2], size, pkt[5], pkt[4]);
		}
		if (pkt[2] & HFI_FW_ERROR) {
			return -1;
		}
		if (words[1] == session && pkt[1] == wanted) {
			if (wanted == HFI_CMD_BUFFER &&
			    (pkt[4] != HFI_PORT_BITSTREAM || size != 32 + sizeof(struct hfi_buffer))) {
				at += size / 4;
				continue;
			}
			if (wanted != HFI_IMAGE_VERSION && wanted != HFI_CMD_BUFFER &&
			    !(pkt[2] & HFI_FW_SUCCESS)) {
				return -1;
			}
			if (wanted == HFI_CMD_BUFFER) {
				if (p->pending_count == sizeof(p->pending) / sizeof(p->pending[0])) {
					return -1;
				}
				memcpy(&p->pending[p->pending_count++], pkt + 8, sizeof(p->pending[0]));
			}
			if (wanted == HFI_IMAGE_VERSION) {
				static const char expected[] = "video-firmware.2.4-74704eec8d7d8abb3a3628b38c3ac44b4169b83e";
				char text[129];
				unsigned n = MIN(size - 32, sizeof(text) - 1);
				const uint8_t *payload = (const uint8_t *)(pkt + 8);
				for (unsigned j = 0; j < n; ++j) {
					text[j] = payload[j] >= 32 && payload[j] < 127 ? (char)payload[j] : ' ';
				}
				text[n] = '\0';
				iris_log("iris_probe: firmware version %s\n", text);
				unsigned start = 0;
				while (start + sizeof(expected) - 1 <= n &&
				    memcmp(text + start, expected, sizeof(expected) - 1) != 0) {
					++start;
				}
				if (start + sizeof(expected) - 1 > n) {
					return -1;
				}
			}
			result = 1;
		}
		at += size / 4;
	}
	return at == count ? result : -1;
}

/* A short sleep that ends when it says: delay(1000), and any wait with the timers' leeway, oversleeps by milliseconds. */
static void
iris_sleep_us(uint32_t us)
{
	uint64_t deadline;

	clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
	assert_wait_deadline_with_leeway((event_t)&iris_sleep_us, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
	thread_block(THREAD_CONTINUE_NULL);
}

/* One message from the firmware, if there is one: 1 the answer wanted (to pending[] when it is a buffer), 0 another,
 * -1 an error; HFI_NOTHING when the queue is empty. */
#define HFI_NOTHING 2
static int
hfi_receive(struct iris_probe *p, uint32_t session, uint32_t wanted)
{
	volatile struct hfi_table *table = (volatile struct hfi_table *)p->queues;
	volatile struct hfi_queue *queue = &table->queue[1];
	volatile const uint32_t *ring = (volatile const uint32_t *)
	    (p->queues + sizeof(*table) + HFI_RING_WORDS * sizeof(uint32_t));
	unsigned consumed = queue->read_index;
	unsigned end = __atomic_load_n(&queue->write_index, __ATOMIC_ACQUIRE);
	if (end >= HFI_RING_WORDS || consumed >= HFI_RING_WORDS) {
		return -1;
	}
	if (end == consumed) {
		return HFI_NOTHING;
	}
	unsigned avail = end >= consumed ? end - consumed : HFI_RING_WORDS - consumed + end;
	unsigned size = ring[consumed];
	uint32_t words[256];
	if ((size & 3) || size < 32 || size > sizeof(words) || size / 4 > avail) {
		iris_log("iris_probe: invalid HFI response size %u indices %u/%u\n", size, consumed, end);
		return -1;
	}
	for (unsigned w = 0; w < size / 4; ++w) {
		words[w] = ring[consumed];
		if (++consumed == HFI_RING_WORDS) {
			consumed = 0;
		}
	}
	__atomic_store_n(&queue->read_index, consumed, __ATOMIC_RELEASE);
	return hfi_response(p, words, size / 4, session, wanted);
}

static bool
hfi_wait(struct iris_probe *p, uint32_t session, uint32_t wanted, struct hfi_buffer *output)
{
	if (output && p->pending_read < p->pending_count) {
		*output = p->pending[p->pending_read++];
		return true;
	}
	p->pending_read = p->pending_count = 0;
	volatile struct hfi_table *table = (volatile struct hfi_table *)p->queues;
	volatile struct hfi_queue *queue = &table->queue[1];
	uint64_t until;
	clock_interval_to_deadline(3000, NSEC_PER_MSEC, &until);
	while (mach_absolute_time() < until) {
		int result = hfi_receive(p, session, wanted);
		if (result == HFI_NOTHING) {
			iris_sleep_us(250);
			continue;
		}
		if (result) {
			if (result > 0 && output) {
				*output = p->pending[p->pending_read++];
			}
			return result > 0;
		}
	}
	uint32_t ctrl = UINT32_MAX, irq = UINT32_MAX, cpu = UINT32_MAX, soft = UINT32_MAX;
	(void)read_reg(p->regs + CTRL_STATUS, &ctrl);
	(void)read_reg(p->regs + WRAPPER_INTR_STATUS, &irq);
	(void)read_reg(p->regs + WRAPPER_TZ_CPU_STATUS, &cpu);
	(void)read_reg(p->regs + H2XSOFTINTEN, &soft);
	iris_log("iris_probe: HFI response %#x timed out (ctrl %#x irq %#x cpu %#x h2x %#x)\n",
	    wanted, ctrl, irq, cpu, soft);
	iris_log("iris_probe: HFI read/write indices cmd %u/%u msg %u/%u dbg %u/%u\n",
	    table->queue[0].read_index, table->queue[0].write_index,
	    queue->read_index, queue->write_index, table->queue[2].read_index, table->queue[2].write_index);
	const volatile uint8_t *sfr = (const volatile uint8_t *)(p->queues + HFI_SFR_OFFSET + 4);
	char text[129];
	unsigned n = 0;
	while (n < sizeof(text) - 1 && sfr[n]) {
		text[n] = sfr[n] >= 32 && sfr[n] < 127 ? (char)sfr[n] : ' ';
		++n;
	}
	text[n] = '\0';
	if (n) {
		iris_log("iris_probe: firmware failure record %s\n", text);
	}
	return false;
}

static bool
hfi_command(struct iris_probe *p, uint32_t session, uint32_t type,
    uint32_t flags, uint32_t port, uint32_t payload_type, const void *payload, unsigned bytes)
{
	unsigned size = 64 + bytes;
	uint32_t message[16 + sizeof(struct hfi_buffer) / sizeof(uint32_t)] = {
		size, session, p->command_header++, 0, 0, 0, 0, 1,
		size - 32, type, flags, payload_type, port, p->command_packet++, 0, 0,
	};
	if (bytes) {
		memcpy(message + 16, payload, bytes);
	}
	return hfi_send(p, message, size);
}

static bool
hfi_u32_command(struct iris_probe *p, uint32_t session, uint32_t type,
    uint32_t flags, uint32_t port, uint32_t payload_type, uint32_t low, uint32_t high)
{
	uint32_t values[] = { low, high };
	unsigned bytes = payload_type == HFI_PAYLOAD_NONE ? 0 :
	    (payload_type == HFI_PAYLOAD_PACK64 || payload_type == HFI_PAYLOAD_U64 ? 8 : 4);
	return hfi_command(p, session, type, flags, port, payload_type, values, bytes);
}

static bool
resume_idle_codec(struct iris_probe *p, const char **step)
{
	vm_offset_t status = p->regs + CTRL_STATUS;
	vm_offset_t wfi = p->regs + WRAPPER_TZ_CPU_STATUS;
	*step = "HFI power-collapse readiness";
	if (!poll_reg(status, 1u << 30, 1u << 30, 30000) ||
	    !poll_reg(wfi, 1, 1, 30000) ||
	    !hfi_command(p, 0, HFI_POWER_COLLAPSE, 0, HFI_PORT_NONE, HFI_PAYLOAD_NONE, NULL, 0) ||
	    !poll_reg(status, 0x100, 0x100, 10000) ||
	    !poll_reg(wfi, 1, 1, 10000)) {
		return false;
	}
	*step = "video TrustZone suspend and resume";
	if (!scm("VIDEO SUSPEND", SCM_REMOTE_STATE, 2, 0, 0, 0, 0) ||
	    !scm("VIDEO RESUME", SCM_REMOTE_STATE, 2, 1, 0, 0, 0)) {
		return false;
	}
	*step = "HFI restart after video resume";
	return boot_codec(p) &&
	    hfi_u32_command(p, 0, HFI_IMAGE_VERSION, HFI_HOST_REPLY, HFI_PORT_NONE, HFI_PAYLOAD_NONE, 0, 0) &&
	    hfi_wait(p, 0, HFI_IMAGE_VERSION, NULL);
}

static bool
setup_arp(struct iris_probe *p)
{
	const unsigned size = round_page(IRIS_ARP_SIZE);
	if (!contig_backing(&p->arp_backing, &kept_arp_backing, size, "secure ARP")) {
		return false;
	}
	p->arp_pa = kvtophys(p->arp_backing);
	if (!p->arp_pa) {
		return false;
	}
	p->arp = hakios_smmu_claim_with_table_ownership(0x2184, 0x400, IRIS_ARP_IOVA,
	    size, "Iris2 secure ARP", video_table_ownership);
	if (!p->arp || hakios_smmu_map(p->arp, IRIS_ARP_IOVA, p->arp_pa, size,
	    HAKIOS_SMMU_READ | HAKIOS_SMMU_WRITE)) {
		return false;
	}
	hfi_sync((void *)p->arp_backing, size);
	p->arp_assignment_attempted = true;
	return video_memory_ownership(p->arp_pa, size, false, true);
}

static unsigned
still_width(const struct hakios_iris_still *still)
{
	return still && still->size ? still->size & 0xffff : IRIS_GRID_WIDTH;
}

static unsigned
still_height(const struct hakios_iris_still *still)
{
	return still && still->size ? still->size >> 16 : IRIS_GRID_HEIGHT;
}

static bool
setup_media(struct iris_probe *p)
{
	unsigned total = p->media_size + p->pixel_size;
	unsigned pixel_iova = IRIS_MEDIA_IOVA + p->media_size;
	const unsigned flags = KMA_KOBJECT | KMA_ZERO | KMA_DATA;
	kern_return_t allocated = p->still ?
	    kmem_alloc(kernel_map, &p->media_backing, total, flags, VM_KERN_MEMORY_IOKIT) :
	    kmem_alloc_contig(kernel_map, &p->media_backing, total, 0, 0, 0, flags, VM_KERN_MEMORY_IOKIT);
	if (allocated != KERN_SUCCESS) {
		iris_log("iris_probe: media allocation of %u bytes failed (%d)\n", total, allocated);
		return false;
	}
	if (p->still) {
		/* The camera already has a wired ring. Map the still by page through the SMMU. */
		uint8_t *nv12 = (uint8_t *)(p->media_backing + p->media_size);
		const struct hakios_iris_still *still = p->still;
		const user_addr_t planes[2] = { still->input, still->input_uv };
		const unsigned strides[2] = { still->stride, still->stride_uv };
		const unsigned width = still_width(still);
		for (unsigned plane = 0; plane < 2; ++plane) {
			unsigned rows = IRIS_GRID_LINES >> plane;
			unsigned height = still_height(still) >> plane;
			user_addr_t input = planes[plane];
			memset(nv12, plane ? 128 : 16, rows * IRIS_GRID_STRIDE);
			for (unsigned y = 0; y < height; ++y) {
				/* Padding rows repeat the last image row, which keeps the edge tiles' padding cheap. */
				int error = copyin(input + (user_addr_t)y * strides[plane], nv12 + y * IRIS_GRID_STRIDE, width);
				if (error != 0) {
					iris_log("iris_probe: copyin of NV12 plane %u row %u failed (%d)\n", plane, y, error);
					return false;
				}
			}
			for (unsigned y = height; y < rows; ++y) {
				memcpy(nv12 + y * IRIS_GRID_STRIDE, nv12 + (height - 1) * IRIS_GRID_STRIDE, IRIS_GRID_STRIDE);
			}
			for (unsigned y = 0; y < rows; ++y) {
				uint8_t *row = nv12 + y * IRIS_GRID_STRIDE;
				if (plane == 0) {
					memset(row + width, row[width - 1], IRIS_GRID_STRIDE - width);
				} else {
					for (unsigned x = width; x < IRIS_GRID_STRIDE; x += 2) {
						row[x] = row[width - 2];
						row[x + 1] = row[width - 1];
					}
				}
			}
			nv12 += rows * IRIS_GRID_STRIDE;
		}
	}
	hfi_sync((void *)p->media_backing, total);
	uint64_t pa = p->still ? 0 : kvtophys(p->media_backing);
	p->media = p->still ? p->media_backing : pa ? ml_io_map_unmappable(pa, total, VM_WIMG_WCOMB) : 0;
	const unsigned perms = HAKIOS_SMMU_READ | HAKIOS_SMMU_WRITE;
	if (!p->media) {
		iris_log("iris_probe: uncached media mapping failed\n");
		return false;
	}
	int mapped = p->still ? hakios_smmu_map_kva(p->smmu, IRIS_MEDIA_IOVA, p->media_backing, p->media_size, perms) :
	    hakios_smmu_map(p->smmu, IRIS_MEDIA_IOVA, pa, p->media_size, perms);
	if (mapped) {
		iris_log("iris_probe: media SMMU map failed (%d)\n", mapped);
		return false;
	}
	p->media_mapped = true;
	p->pixels = hakios_smmu_claim(0x2187, 0x400, pixel_iova, p->pixel_size, "Iris2 pixels");
	if (!p->pixels) {
		return false;
	}
	mapped = p->still ? hakios_smmu_map_kva(p->pixels, pixel_iova, p->media_backing + p->media_size, p->pixel_size, perms) :
	    hakios_smmu_map(p->pixels, pixel_iova, pa + p->media_size, p->pixel_size, perms);
	if (mapped) {
		iris_log("iris_probe: pixel SMMU map failed (%d)\n", mapped);
		return false;
	}
	p->pixels_mapped = true;
	if (p->still) {
		return true;
	}

	/* Four flat luma bars and neutral chroma for an independent decode check. */
	uint8_t *nv12 = (uint8_t *)(p->media + p->media_size);
	if (p->grid) {
		for (unsigned y = 0; y < IRIS_GRID_LINES; ++y) {
			for (unsigned x = 0; x < IRIS_GRID_STRIDE; x += IRIS_GRID_TILE) {
				unsigned tile = 3 * (x / IRIS_GRID_TILE) + 5 * (y / IRIS_GRID_TILE);
				memset(nv12 + y * IRIS_GRID_STRIDE + x, 40 + 22 * (tile % 8), IRIS_GRID_TILE);
			}
		}
		memset(nv12 + IRIS_GRID_STRIDE * IRIS_GRID_LINES, 128, IRIS_GRID_NV12 / 3);
		__asm__ volatile ("dsb sy" ::: "memory");
		return true;
	}
	for (unsigned y = 0; y < IRIS_TEST_HEIGHT; ++y) {
		for (unsigned x = 0; x < IRIS_TEST_WIDTH; ++x) {
			nv12[y * IRIS_TEST_WIDTH + x] = 32 + 56 * (x / 64);
		}
	}
	memset(nv12 + IRIS_TEST_WIDTH * IRIS_TEST_HEIGHT, 128, IRIS_NV12_SIZE / 3);
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

static bool
hfi_queue_picture(struct iris_probe *p, unsigned type, unsigned index, unsigned port,
    unsigned iova, unsigned size, unsigned used, uint64_t timestamp)
{
	const struct hfi_buffer buffer = {
		.type = type, .index = index, .address = iova, .buffer_size = size, .data_size = used, .timestamp = timestamp,
	};
	return hfi_command(p, IRIS_SESSION_ID, HFI_CMD_BUFFER, 1, port, HFI_PAYLOAD_STRUCT,
	    &buffer, sizeof(buffer));
}

static bool
hfi_queue_buffer(struct iris_probe *p, unsigned type, unsigned index, unsigned port,
    unsigned iova, unsigned size, unsigned used)
{
	return hfi_queue_picture(p, type, index, port, iova, size, used, 0);
}

static bool
encoder_port(struct iris_probe *p, unsigned cmd, unsigned port)
{
	unsigned flags = HFI_HOST_REPLY | (cmd == HFI_CMD_STOP ? HFI_HOST_KEEP : 0);
	return hfi_u32_command(p, IRIS_SESSION_ID, cmd, flags, port, HFI_PAYLOAD_NONE, 0, 0) &&
	    hfi_wait(p, IRIS_SESSION_ID, cmd, NULL);
}

static void
log_firmware_debug(struct iris_probe *p)
{
	if (!p->queues) {
		return;
	}
	volatile struct hfi_table *table = (volatile struct hfi_table *)p->queues;
	volatile struct hfi_queue *queue = &table->queue[2];
	volatile const uint32_t *ring = (volatile const uint32_t *)
	    (p->queues + sizeof(*table) + 2 * HFI_RING_WORDS * sizeof(uint32_t));
	unsigned end = __atomic_load_n(&queue->write_index, __ATOMIC_ACQUIRE);
	if (end >= HFI_RING_WORDS) {
		return;
	}
	for (unsigned at = queue->read_index; at < end;) {
		unsigned size = ring[at];
		if (size < 16 || size % 4 || size / 4 > end - at) {
			break;
		}
		const volatile uint8_t *data = (const volatile uint8_t *)(ring + at + 4);
		char line[193];
		unsigned n = MIN(size - 16, sizeof(line) - 1);
		for (unsigned i = 0; i < n; ++i) {
			uint8_t byte = data[i];
			if (byte == '\0') {
				n = i;
				break;
			}
			line[i] = byte >= 32 && byte < 127 ? (char)byte : ' ';
		}
		line[n] = '\0';
		iris_log("iris_probe: firmware debug %s\n", line);
		at += size / 4;
	}
}

static bool
encode_test_frame(struct iris_probe *p, const char **step)
{
	*step = "encoder DMA buffers";
	if (!setup_media(p)) {
		return false;
	}
	*step = "secure ARP DMA buffer";
	if (!setup_arp(p) || !hfi_queue_buffer(p, HFI_BUF_ARP, 0, HFI_PORT_NONE,
	    IRIS_ARP_IOVA, IRIS_ARP_SIZE, 0)) {
		return false;
	}
	/* Stock NE2213 non-secure work buffers for 256x128 HEVC at 300 kbit/s.
	 * The stock session also queues ARP in its secure non-pixel context. */
	static const struct {
		unsigned type, index, size, iova;
	} work[] = {
		{ HFI_BUF_BIN, 0, 1293824, IRIS_MEDIA_IOVA + 0x20000 },
		{ HFI_BUF_COMV, 0, 8192, IRIS_MEDIA_IOVA + 0x15c000 },
		{ HFI_BUF_NON_COMV, 0, 265472, IRIS_MEDIA_IOVA + 0x160000 },
		{ HFI_BUF_LINE, 0, 326144, IRIS_MEDIA_IOVA + 0x1a4000 },
		{ HFI_BUF_DPB, 0, 57344, IRIS_PIXEL_IOVA + 0xc000 },
		{ HFI_BUF_DPB, 1, 57344, IRIS_PIXEL_IOVA + 0x1c000 },
	};
	*step = "HFI encoder controls";
	if (!hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_STAGE, 0,
	    HFI_PORT_NONE, HFI_PAYLOAD_U32, 2, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_PIPE, 0,
	    HFI_PORT_NONE, HFI_PAYLOAD_U32, 4, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_PROFILE, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 0, 0) || /* HEVC Main */
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_FRAME_RATE, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_Q16, 30u << 16, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_GOP, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 0, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_B_FRAMES, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 0, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_LAYER_TYPE, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 1, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_LAYER_COUNT, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 1, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_RC, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 0, 0) || /* VBR CFR */
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_BITRATE, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 300000, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_BLUR, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 0, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_SEQ_HEADER, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 2, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_HOST_COUNT, 0,
	    HFI_PORT_RAW, HFI_PAYLOAD_U32, 64, 0) ||
	    !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_HOST_COUNT, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 64, 0)) {
		return false;
	}
	*step = "HFI encoder raw START";
	if (!hfi_queue_buffer(p, HFI_BUF_VPSS, 0, HFI_PORT_RAW,
	    IRIS_PIXEL_IOVA + 0x2c000, 57344, 0) ||
	    !encoder_port(p, HFI_CMD_START, HFI_PORT_RAW)) {
		return false;
	}
	*step = "HFI encoder work buffers";
	for (unsigned i = 0; i < sizeof(work) / sizeof(work[0]); ++i) {
		if (!hfi_queue_buffer(p, work[i].type, work[i].index, HFI_PORT_BITSTREAM,
		    work[i].iova, work[i].size, 0)) {
			return false;
		}
	}
	*step = "HFI encoder quality mode";
	if (!hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_QUALITY, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 1, 0)) { /* Maximum quality */
		return false;
	}
	*step = "HFI encoder bitstream START";
	if (!encoder_port(p, HFI_CMD_START, HFI_PORT_BITSTREAM)) {
		return false;
	}
	*step = "HFI encoder frame";
	struct hfi_buffer output = { 0 };
	uint64_t started = mach_absolute_time();
	if (!hfi_queue_buffer(p, HFI_BUF_BITSTREAM, 0, HFI_PORT_BITSTREAM,
	    IRIS_MEDIA_IOVA, IRIS_OUTPUT_SIZE, 0) ||
	    !hfi_queue_buffer(p, HFI_BUF_RAW, 0, HFI_PORT_RAW, IRIS_PIXEL_IOVA,
	    IRIS_NV12_SIZE, IRIS_NV12_SIZE) ||
	    !hfi_wait(p, IRIS_SESSION_ID, HFI_CMD_BUFFER, &output)) {
		return false;
	}
	if (output.type != HFI_BUF_BITSTREAM || output.index != 0 ||
	    output.address != IRIS_MEDIA_IOVA || output.address_offset != 0 ||
	    output.data_offset > IRIS_OUTPUT_SIZE || output.data_size < 5 ||
	    output.data_size > IRIS_OUTPUT_SIZE - output.data_offset || output.data_size > 8192) {
		iris_log("iris_probe: invalid bitstream type %u index %u address %#llx offset %u/%u size %u\n",
		    output.type, output.index, output.address, output.address_offset,
		    output.data_offset, output.data_size);
		return false;
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
	__asm__ volatile ("dsb sy" ::: "memory");
	const uint8_t *bytes = (const uint8_t *)(p->media + output.data_offset);
	if (bytes[0] || bytes[1] || (bytes[2] != 1 && (bytes[2] || bytes[3] != 1))) {
		iris_log("iris_probe: missing Annex B start code\n");
		return false;
	}
	iris_log("iris_probe: encoded %u bytes in %llu us\n", output.data_size, ns / 1000);
	static const char hex[] = "0123456789abcdef";
	for (unsigned offset = 0; offset < output.data_size; offset += 64) {
		char line[129];
		unsigned count = MIN(64, output.data_size - offset);
		for (unsigned i = 0; i < count; ++i) {
			uint8_t byte = bytes[offset + i];
			line[2 * i] = hex[byte >> 4];
			line[2 * i + 1] = hex[byte & 15];
		}
		line[count * 2] = '\0';
		iris_log("iris_probe: HEVC %u %s\n", offset, line);
	}
	*step = "HFI encoder STOP";
	return encoder_port(p, HFI_CMD_STOP, HFI_PORT_RAW) &&
	    encoder_port(p, HFI_CMD_STOP, HFI_PORT_BITSTREAM);
}

static bool
encode_grid(struct iris_probe *p, const char **step)
{
	const unsigned pixel_iova = IRIS_MEDIA_IOVA + p->media_size;
	*step = "grid DMA buffers";
	if (!setup_media(p) || !setup_arp(p) ||
	    !hfi_queue_buffer(p, HFI_BUF_ARP, 0, HFI_PORT_NONE, IRIS_ARP_IOVA, IRIS_ARP_SIZE, 0)) {
		return false;
	}
	*step = "grid raw START";
	if (!hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_HOST_COUNT, 0,
	    HFI_PORT_RAW, HFI_PAYLOAD_U32, 256, 0) ||
	    (p->still && p->still->color_info && !hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_SIGNAL_COLOR, 0,
	    HFI_PORT_RAW, HFI_PAYLOAD_PACK32, p->still->color_info, 0)) ||
	    !encoder_port(p, HFI_CMD_START, HFI_PORT_RAW)) {
		return false;
	}
	static const struct {
		unsigned type, port, payload, value;
	} properties[] = {
		{ HFI_PROP_HOST_COUNT, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 256 },
		{ HFI_PROP_FRAME_RATE, HFI_PORT_BITSTREAM, HFI_PAYLOAD_Q16, 1u << 16 },
		{ HFI_PROP_SEQ_HEADER, HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 9 },
		{ HFI_PROP_RC, HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 2 },
		{ HFI_PROP_GOP, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 0 },
		{ HFI_PROP_B_FRAMES, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 0 },
		{ HFI_PROP_GRID, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 1 },
		{ HFI_PROP_STAGE, HFI_PORT_NONE, HFI_PAYLOAD_U32, 2 },
		{ HFI_PROP_PIPE, HFI_PORT_NONE, HFI_PAYLOAD_U32, 4 },
		{ HFI_PROP_PROFILE, HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 1 },
		{ HFI_PROP_CQ, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 90 },
	};
	*step = "grid encoder controls";
	for (unsigned i = 0; i < sizeof(properties) / sizeof(properties[0]); ++i) {
		if (!hfi_u32_command(p, IRIS_SESSION_ID, properties[i].type, 0,
		    properties[i].port, properties[i].payload, properties[i].value, 0)) {
			return false;
		}
	}
	static const struct { unsigned type, size; } work[] = {
		{ HFI_BUF_BIN, 4239872 }, { HFI_BUF_COMV, 58368 },
		{ HFI_BUF_NON_COMV, 272128 }, { HFI_BUF_LINE, 381184 },
	};
	*step = "grid encoder work buffers";
	unsigned addr = IRIS_MEDIA_IOVA + IRIS_GRID_SLOTS * IRIS_GRID_OUTPUT;
	for (unsigned i = 0; i < sizeof(work) / sizeof(work[0]); ++i) {
		if (addr + round_page(work[i].size) > pixel_iova ||
		    !hfi_queue_buffer(p, work[i].type, 0, HFI_PORT_BITSTREAM, addr, work[i].size, 0)) {
			return false;
		}
		addr += round_page(work[i].size);
	}
	const unsigned dpb_size = 401408;
	for (unsigned i = 0; i < 2; ++i) {
		addr = pixel_iova + IRIS_GRID_NV12 + i * round_page(dpb_size);
		if (addr + round_page(dpb_size) > pixel_iova + p->pixel_size ||
		    !hfi_queue_buffer(p, HFI_BUF_DPB, i, HFI_PORT_BITSTREAM, addr, dpb_size, 0)) {
			return false;
		}
	}
	*step = "grid bitstream START";
	if (!hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_QUALITY, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 1, 0) ||
	    !encoder_port(p, HFI_CMD_START, HFI_PORT_BITSTREAM)) {
		return false;
	}
	*step = "grid frame submission";
	uint64_t started = mach_absolute_time();
	for (unsigned i = 0; i < IRIS_GRID_SLOTS; ++i) {
		if (!hfi_queue_buffer(p, HFI_BUF_BITSTREAM, i, HFI_PORT_BITSTREAM,
		    IRIS_MEDIA_IOVA + i * IRIS_GRID_OUTPUT, IRIS_GRID_OUTPUT, 0)) {
			return false;
		}
	}
	if (!hfi_queue_buffer(p, HFI_BUF_RAW, 0, HFI_PORT_RAW,
	    pixel_iova, IRIS_GRID_NV12, IRIS_GRID_NV12)) {
		return false;
	}
	*step = "grid output";
	unsigned total = 0;
	unsigned capacity = p->still ? p->still->capacity : 65536;
	for (unsigned i = 0; i <= IRIS_GRID_TILES; ++i) {
		struct hfi_buffer output;
		if (!hfi_wait(p, IRIS_SESSION_ID, HFI_CMD_BUFFER, &output)) {
			return false;
		}
		unsigned slot = output.index;
		addr = IRIS_MEDIA_IOVA + slot * IRIS_GRID_OUTPUT;
		if (slot >= IRIS_GRID_SLOTS || output.type != HFI_BUF_BITSTREAM || output.address != addr ||
		    output.address_offset || output.data_offset > IRIS_GRID_OUTPUT || output.data_size < 5 ||
		    output.data_size > IRIS_GRID_OUTPUT - output.data_offset || output.data_size > capacity - total) {
			iris_log("iris_probe: invalid grid output %u index %u type %u address %#llx size %u\n",
			    i, slot, output.type, output.address, output.data_size);
			return false;
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		const uint8_t *bytes = (const uint8_t *)(p->media + slot * IRIS_GRID_OUTPUT + output.data_offset);
		if (p->still) {
			hfi_sync(bytes, output.data_size);
		}
		if (bytes[0] || bytes[1] || (bytes[2] != 1 && (bytes[2] || bytes[3] != 1))) {
			return false;
		}
		if (p->still) {
			if (copyout(bytes, p->still->output + total, output.data_size) != 0) {
				return false;
			}
			p->still->packet_bytes[i] = output.data_size;
		} else {
			iris_log("iris_probe: grid output %u bytes %u flags %#x\n", i, output.data_size, output.flags);
			static const char hex[] = "0123456789abcdef";
			for (unsigned offset = 0; offset < output.data_size; offset += 64) {
				char line[129];
				unsigned count = MIN(64, output.data_size - offset);
				for (unsigned j = 0; j < count; ++j) {
					uint8_t byte = bytes[offset + j];
					line[2 * j] = hex[byte >> 4];
					line[2 * j + 1] = hex[byte & 15];
				}
				line[count * 2] = '\0';
				iris_log("iris_probe: HEVC %u %s\n", total + offset, line);
			}
		}
		total += output.data_size;
		if (i + IRIS_GRID_SLOTS <= IRIS_GRID_TILES &&
		    !hfi_queue_buffer(p, HFI_BUF_BITSTREAM, slot, HFI_PORT_BITSTREAM, addr, IRIS_GRID_OUTPUT, 0)) {
			return false;
		}
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
	if (p->still) {
		p->still->bytes = total;
		p->still->elapsed_us = ns / 1000;
	}
	iris_log("iris_probe: encoded %u bytes in %llu us (includes %s)\n", total, ns / 1000,
	    p->still ? "userspace copy" : "grid log export");
	*step = "grid encoder STOP";
	return encoder_port(p, HFI_CMD_STOP, HFI_PORT_RAW) &&
	    encoder_port(p, HFI_CMD_STOP, HFI_PORT_BITSTREAM);
}

static bool
probe_encoder_session(struct iris_probe *p, bool encode, const char **step)
{
	/* 256x128 meets the linear NV12 stride and scanline requirements
	 * without padding the visible frame. This level exercises no pixel DMA. */
	const unsigned width = p->grid ? still_width(p->still) : IRIS_TEST_WIDTH;
	const unsigned height = p->grid ? still_height(p->still) : IRIS_TEST_HEIGHT;
	const unsigned stride = p->grid ? IRIS_GRID_STRIDE : width;
	const unsigned scanlines = p->grid ? IRIS_GRID_LINES : height;
	const uint32_t size = (width << 16) | height;
	const uint32_t coded = p->grid ? (IRIS_GRID_TILE << 16) | IRIS_GRID_TILE : size;
	*step = "HFI encoder OPEN";
	if (!hfi_u32_command(p, 0, HFI_CMD_OPEN, HFI_HOST_REPLY, HFI_PORT_NONE,
	    HFI_PAYLOAD_U32, IRIS_SESSION_ID, 0) ||
	    !hfi_wait(p, IRIS_SESSION_ID, HFI_CMD_OPEN, NULL)) {
		return false;
	}

	*step = "HFI encoder properties";
	bool configured = hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_CODEC, 0,
	    HFI_PORT_NONE, HFI_PAYLOAD_ENUM, HFI_ENCODE_HEVC, 0) &&
	    hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_SECURE, 0,
	    HFI_PORT_NONE, HFI_PAYLOAD_U32, 0, 0) &&
	    hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_COLOR, 0,
	    HFI_PORT_RAW, HFI_PAYLOAD_ENUM, HFI_COLOR_NV12, 0) &&
	    hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_RAW, 0,
	    HFI_PORT_RAW, HFI_PAYLOAD_PACK32, size, 0) &&
	    hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_STRIDE, 0,
	    HFI_PORT_RAW, HFI_PAYLOAD_PACK64, (stride << 16) | scanlines, (stride << 16) | (scanlines / 2)) &&
	    hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_BITSTREAM, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_PACK32, coded, 0) &&
	    hfi_u32_command(p, IRIS_SESSION_ID, HFI_PROP_CROP, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_PACK64, 0, 0);

	if (configured && encode) {
		configured = p->grid ? encode_grid(p, step) : encode_test_frame(p, step);
	}
	if (configured) {
		*step = "HFI encoder CLOSE";
	}
	bool closed = hfi_u32_command(p, IRIS_SESSION_ID, HFI_CMD_CLOSE,
	    HFI_HOST_REPLY | HFI_HOST_KEEP, HFI_PORT_NONE, HFI_PAYLOAD_NONE, 0, 0) &&
	    hfi_wait(p, IRIS_SESSION_ID, HFI_CMD_CLOSE, NULL);
	if (configured && closed) {
		iris_log("iris_probe: HEVC session opened, %ux%u NV12 properties sent, session closed\n", width, height);
	}
	return configured && closed;
}

static bool
cleanup(struct iris_probe *p)
{
	bool ok = true;
	if (p->pas_initialized) {
		bool shutdown = scm("PAS SHUTDOWN", PAS_SHUTDOWN, 1, PAS_ID, 0, 0, 0);
		if (!shutdown && p->auth_attempted) {
			iris_log("iris_probe: preserving power and DMA after uncertain PAS shutdown\n");
			return false;
		}
		ok = shutdown;
		/* Stock order: PAS shutdown, power off, then the queue and buffer memory. */
		ok = quiesce_codec(p) && ok;
	}
	if (p->arp_backing) {
		bool clean = !p->arp || hakios_smmu_faults(p->arp);
		int release = hakios_smmu_release(p->arp);
		iris_log("iris_probe: ARP SMMU %s, release %d\n", clean ? "clean" : "faulted", release);
		bool reclaimed = !release && (!p->arp_assignment_attempted ||
		    video_memory_ownership(p->arp_pa, round_page(IRIS_ARP_SIZE), false, false));
		if (reclaimed) {
			free_backing(p->arp_backing, kept_arp_backing, round_page(IRIS_ARP_SIZE));
		} else {
			if (p->arp_backing == kept_arp_backing) {
				kept_arp_backing = 0;   /* (still the secure side's: never handed out again) */
			}
			iris_log("iris_probe: retaining ARP backing after uncertain teardown\n");
		}
		ok = ok && clean && reclaimed;
	}
	bool keep_media = false;
	if (p->pixels) {
		bool clean = hakios_smmu_faults(p->pixels);
		int unmap = p->pixels_mapped ? hakios_smmu_unmap(p->pixels, IRIS_MEDIA_IOVA + p->media_size, p->pixel_size) : 0;
		int release = hakios_smmu_release(p->pixels);
		iris_log("iris_probe: pixel SMMU %s, unmap %d, release %d\n", clean ? "clean" : "faulted", unmap, release);
		ok = ok && clean && !unmap && !release;
		keep_media = p->pixels_mapped && unmap && release;
	}
	if (p->smmu) {
		bool clean = hakios_smmu_faults(p->smmu);
		int unmap = p->mapped ? hakios_smmu_unmap(p->smmu, HFI_IOVA, HFI_DMA_SIZE) : 0;
		int media_unmap = p->media_mapped ? hakios_smmu_unmap(p->smmu, IRIS_MEDIA_IOVA, p->media_size) : 0;
		int release = hakios_smmu_release(p->smmu);
		iris_log("iris_probe: SMMU %s, unmap %d, release %d\n", clean ? "clean" : "faulted", unmap, release);
		ok = ok && clean && !unmap && !media_unmap && !release;
		if (p->media_mapped) {
			iris_log("iris_probe: media SMMU unmap %d\n", media_unmap);
			keep_media = keep_media || (media_unmap && release);
		}
		if (release && (!p->mapped || unmap)) {
			if (p->backing == kept_hfi_backing) {
				kept_hfi_backing = 0;
			}
			p->backing = 0; /* Translations could still reference the wired backing. */
		}
	}
	if (p->media && p->media != p->media_backing) {
		ml_io_unmap(p->media, p->media_size + p->pixel_size);
	}
	if (p->media_backing && !keep_media) {
		kmem_free(kernel_map, p->media_backing, p->media_size + p->pixel_size);
	}
	if (p->queues) {
		ml_io_unmap(p->queues, HFI_DMA_SIZE);
	}
	if (p->backing) {
		free_backing(p->backing, kept_hfi_backing, HFI_DMA_SIZE);
	}
	if (p->metadata) {
		kmem_free(kernel_map, p->metadata, PAGE_SIZE);
	}
	ok = restore_power(p) && ok;
	if (p->regs) {
		ml_io_unmap(p->regs, IRIS_REG_SIZE);
	}
	if (p->cc) {
		ml_io_unmap(p->cc, 0x10000);
	}
	if (p->gcc) {
		ml_io_unmap(p->gcc - (GCC_VIDEO_PA & PAGE_MASK), PAGE_SIZE);
	}
	return ok;
}

static int
run_probe(unsigned level, struct hakios_iris_still *still)
{
	if (level == 5) {
		int result = probe_table_assignment();
		iris_log("iris_probe: level 5 %s (secure IOMMU table ownership, teardown %s)\n",
		    result == 1 ? "PASS" : "FAIL", result == -2 ? "FAILED" : "OK");
		return result;
	}
	bool grid = level >= 6;
	struct iris_probe p = {
		.grid = grid,
		.media_size = grid ? IRIS_GRID_MEDIA : IRIS_MEDIA_SIZE,
		.pixel_size = grid ? IRIS_GRID_PIXELS : IRIS_PIXEL_SIZE,
		.still = still,
	};
	iris_log("iris_probe: level %u starting, RAM %#lx + %#lx\n", level, gPhysBase, gPhysSize);
	const char *step = "RPMh power and bandwidth";
	bool ok = hakios_cam_power_vote(&p.power, HAKIOS_RPMH_IRIS, true);
	if (ok) {
		step = "map codec registers";
		p.gcc = ml_io_map_unmappable(trunc_page(GCC_VIDEO_PA), PAGE_SIZE, VM_WIMG_IO);
		if (p.gcc) {
			p.gcc += GCC_VIDEO_PA & PAGE_MASK;
		}
		p.cc = ml_io_map_unmappable(VIDEO_CC_PA, 0x10000, VM_WIMG_IO);
		p.regs = ml_io_map_unmappable(IRIS_PA, IRIS_REG_SIZE, VM_WIMG_IO);
		ok = p.gcc && p.cc && p.regs && power_up(&p, level, &step);
	}
	bool encode = level == 4 || grid;
	if (ok && level >= 2) {
		step = "HFI queues and SMMU";
		ok = setup_queues(&p, encode) && load_firmware(&p, &step);
		if (ok) {
			step = "codec control boot";
			ok = scm("VIDEO_PROTECT", SCM_VIDEO_PROTECT, 4, 0, HFI_IOVA, 0x01000000, 0x24800000) &&
			    boot_codec(&p);
		}
		if (ok) {
			step = "HFI INIT";
			ok = hfi_send(&p, hfi_init_message, sizeof(hfi_init_message)) &&
			    hfi_wait(&p, 0, HFI_CMD_INIT, NULL);
		}
		if (ok) {
			step = "HFI IMAGE_VERSION";
			ok = hfi_send(&p, hfi_version_message, sizeof(hfi_version_message)) &&
			    hfi_wait(&p, 0, HFI_IMAGE_VERSION, NULL);
		}
		if (ok && level >= 3) {
			p.command_header = 2;
			p.command_packet = 9;
			if (encode) {
				ok = resume_idle_codec(&p, &step);
				if (ok) {
					step = "HFI firmware debug level";
					ok = hfi_u32_command(&p, 0, HFI_DEBUG_LEVEL, 0,
					    HFI_PORT_NONE, HFI_PAYLOAD_ENUM, 0x3f, 0);
				}
			}
			if (ok) {
				ok = probe_encoder_session(&p, encode, &step);
			}
			if (!ok && encode) {
				log_firmware_debug(&p);
			}
		}
	}
	bool restored = cleanup(&p);
	int result = restored ? (ok ? 1 : -1) : -2;
	iris_log("iris_probe: level %u %s (%s, teardown %s)\n", level,
	    result == 1 ? "PASS" : "FAIL", ok ? "checkpoint reached" : step, restored ? "OK" : "FAILED");
	return result;
}

static void
probe_thread(void *arg, __unused wait_result_t wait)
{
	iris_result = run_probe((unsigned)(uintptr_t)arg, NULL);
	thread_terminate(current_thread());
}

static LCK_GRP_DECLARE(iris_group, "Iris2");
static LCK_MTX_DECLARE(iris_lock, &iris_group);

/* ---- Iris2 HFI Gen2 decode session (HEVC / H.264 -> linear NV12 or P010) ---- */

/* (a 4K movie's encoder and a 4K decoder beside it take 320 MB of the first and 450 of the second) */
#define DEC_MEDIA_WINDOW    0x20000000u /* 512 MiB non-pixel IOVA window (0x25800000..0x45800000) */
#define DEC_PIXEL_IOVA      0x40000000u
#define DEC_PIXEL_WINDOW    0x40000000u /* 1 GiB pixel IOVA window (0x40000000..0x80000000) */
#define DEC_BS_SLOTS        4u
#define BS_ROOM             5u  /* (a movie has one more: MOVIE_STREAMS) */
#define DEC_MAX_RAW         16u
#define DEC_MAX_DPB         20u
#define DEC_READY_RING      16u
#define DEC_MAX_RETIRED     8u

struct iris_dma_buf {
	vm_offset_t kva;
	uint32_t iova;
	uint32_t size;       /* whole pages */
	uint32_t asked;      /* as asked for, and as the firmware is told */
	bool mapped;
};

struct iris_dec_sizes {
	uint32_t persist;
	uint32_t bin;
	uint32_t comv;
	uint32_t non_comv;
	uint32_t line;
	uint32_t dpb;
	uint32_t raw_stride_y;
	uint32_t raw_scanlines_y;
	uint32_t raw_stride_uv;
	uint32_t raw_scanlines_uv;
	uint32_t raw_size;
};

/* A surface whose memory the encoder reads, kept in its address space for the next time it comes round. */
#define MOVIE_MAPS          12u
struct movie_map {
	void *surface;                  /* held; NULL: a free place */
	const uint8_t *y, *uv;
	vm_offset_t chroma;             /* the encoder's chroma when it cannot read the surface's (0: it does) */
	uint32_t chroma_bytes;
	uint32_t sid, iova, bytes;
	uint32_t start;                 /* where in its first page the luma begins */
	unsigned coding;                /* frames of it with the encoder */
	uint64_t used;
};

/*
 * A movie's stream buffers: the firmware has them all from the start, more than there are frames with it, and each again
 * once it is read, as Qualcomm's driver does it. Given one with each frame, the one just come back, it lost the second
 * frame's in one session of thirty ("Missing corresponding Output Buffer for FBD") and the recording ended there.
 */
#define MOVIE_STREAMS (HAKIOS_IRIS_MOVIE_DEPTH + 2)
_Static_assert(MOVIE_STREAMS == BS_ROOM, "a movie's stream buffers");

/* A frame with the encoder. */
struct movie_frame {
	uint64_t tag, since;
	uint64_t timestamp;             /* ns; the firmware gives it back with the stream */
	struct movie_map *map;          /* NULL: copied to raw[1 + its place] */
	bool coded;                     /* its stream is there: */
	uint32_t stream, offset, bytes; /* the stream buffer it is in, and where */
	uint64_t took;
};

/*
 * A surface for a frame of a session that decodes into the caller's (HAKIOS_IRIS_DEC_SURFACES). The firmware's number for
 * it is its place in maps[], or MOVIE_MAPS and its place in raw[] where the frame is decoded there and copied.
 */
#define DEC_OFFERS          8u
struct dec_offer {
	void *surface;                  /* held here, or by its map; NULL: a free place */
	struct hakios_surface_view view;
	struct movie_map *map;
	uint32_t sid, number;
	bool queued;                    /* the firmware has it (none does before it has said how large the frames are) */
};

struct iris_dec_session {
	bool active;
	uint32_t id;
	pid_t owner_pid;
	uint32_t codec;          /* HFI_DECODE_AVC, HFI_DECODE_HEVC or a movie's HFI_ENCODE_HEVC */
	uint32_t flags;          /* HAKIOS_IRIS_DEC_* */
	uint32_t width, height;  /* coded bitstream dimensions */
	uint32_t crop_left, crop_top, crop_width, crop_height;
	uint32_t bit_depth;      /* 8 or 10 */
	uint32_t fw_min_out;     /* firmware reported min DPB/output count */
	uint32_t color_info;
	uint32_t profile, level, tier, coded_frames, poc_type;
	uint32_t stride_y, scanlines_y, stride_uv, scanlines_uv, raw_size;
	uint32_t next_media_iova;
	uint32_t next_pixel_iova;

	struct iris_probe *core; /* &dec_core */
	uint32_t hfi;            /* the firmware's number for it: its place, from 1 */
	bool session_open;
	bool bs_started;
	bool raw_started;
	bool ipsc_pending;
	bool opsc_pending;
	bool draining;
	bool eos_seen;
	bool error;
	bool bs_busy[BS_ROOM];
	bool bs_released;

	struct iris_dma_buf bs[BS_ROOM];
	struct iris_dma_buf persist;
	struct iris_dma_buf bin;
	struct iris_dma_buf comv;
	struct iris_dma_buf non_comv;
	struct iris_dma_buf line;
	/* Internal buffers a larger one replaced: the firmware's until it answers their release. */
	struct iris_dma_buf retired[DEC_MAX_RETIRED];
	struct iris_dma_buf dpb[DEC_MAX_DPB];
	uint32_t dpb_count;
	struct iris_dma_buf raw[DEC_MAX_RAW];
	uint32_t raw_count;

	struct hfi_buffer ready[DEC_READY_RING];
	unsigned ready_head, ready_tail;

	/* a movie's (movie_init) */
	uint32_t row, lines;            /* the input's rows, and how many of them its chroma comes after */
	struct iris_dma_buf blank;      /* what the encoder reads around a surface's planes (not mapped by itself) */
	struct movie_map maps[MOVIE_MAPS];
	uint32_t map_iova, map_window;
	struct dec_offer offers[DEC_OFFERS];
	uint32_t given, copied;         /* frames decoded into surfaces, and those of them copied */
	struct movie_frame frames[HAKIOS_IRIS_MOVIE_DEPTH];
	unsigned in, out;               /* frames handed over and taken out, ever */
	uint32_t fps;
	uint8_t headers[256];           /* parameter sets that came in a buffer of their own: the next stream's beginning */
	uint32_t header_bytes;
};

/*
 * The codec runs once for all the sessions there are: the first starts it, the last to close stops it. Photos opens its
 * thumbnails' and Live Photos' decoders beside the video's, and a movie written again (an export, a trimmed one) is decoded
 * and coded at the same time. The last places are kept for movies: a recording finds one whatever is being played.
 */
#define DEC_SESSIONS        6u
#define DEC_DECODERS        4u
static struct iris_dec_session dec_sess[DEC_SESSIONS];
static struct iris_probe dec_core;
static bool dec_core_up, dec_core_ill;  /* ill: it no longer answers for any session */
static uint32_t dec_next_id = 1;

static struct iris_dec_session *
dec_active(const struct iris_dec_session *but)
{
	for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
		if (dec_sess[i].active && &dec_sess[i] != but) {
			return &dec_sess[i];
		}
	}
	return NULL;
}

static struct iris_dec_session *
dec_find(uint32_t id)
{
	for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
		if (dec_sess[i].active && dec_sess[i].id == id) {
			return &dec_sess[i];
		}
	}
	return NULL;
}

/* The firmware or the codec itself failed: no session of it goes on. */
static void
dec_all_failed(void)
{
	dec_core_ill = true;
	for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
		dec_sess[i].error = true;
	}
}

static uint32_t
iris_align(uint32_t v, uint32_t a)
{
	return (a & (a - 1u)) ? (((v + a - 1u) / a) * a) : ((v + a - 1u) & ~(a - 1u));
}

static void
dec_calc_sizes(uint32_t codec, uint32_t w, uint32_t h, uint32_t min_out, bool ten, struct iris_dec_sizes *s)
{
	const uint32_t pipes = 4u;
	const uint32_t delay = 2u;
	const uint32_t dma_align = 256u;
	const uint32_t aw = iris_align(w, 16u);
	const uint32_t ah = iris_align(h, 16u);
	const uint32_t mb_w = (w + 15u) >> 4;
	const uint32_t mb_h = (h + 15u) >> 4;
	if (min_out < delay + 1u) {
		min_out = delay + 1u;
	}

	/* BIN buffer (H265D / H264D) */
	uint32_t thresh = 1280u * 736u;
	uint32_t yuv = (aw * ah <= thresh) ? ((thresh * 3u) >> 1) : ((aw * ah * 3u) >> 1);
	uint32_t hdr_ratio = (codec == HFI_DECODE_AVC) ? 1u : 2u;
	uint32_t res_ratio = (codec == HFI_DECODE_AVC) ? 3u : 2u;
	uint32_t bin_hdr = iris_align((yuv * hdr_ratio) / pipes, dma_align) * pipes;
	uint32_t bin_res = iris_align((yuv * res_ratio) / pipes, dma_align) * pipes;
	s->bin = bin_hdr + bin_res;

	/* VPSS line buffer for linear OPB output */
	uint32_t opb_top = iris_align((iris_align(w, 32u) / 32u) * 256u, dma_align) + 31u * 256u;
	uint32_t opb_h8 = 32u * iris_align(h, 8u);
	if (opb_top < opb_h8) {
		opb_top = opb_h8;
	}
	uint32_t opb_llb = iris_align((iris_align(h, 8u) / 2u) * 64u, 32u);
	uint32_t vpss_lb = opb_top * 2u + opb_llb * 2u;

	if (codec == HFI_DECODE_AVC) {
		/* PERSIST */
		s->persist = iris_align(512u * (256u + 32u) + 32u * 4096u, dma_align);

		/* COMV */
		uint32_t cmv_w = iris_align(mb_w << 7, 16u);
		uint32_t cz_w = iris_align(mb_w << 2, 16u);
		uint32_t cz = iris_align(iris_align(cz_w * ((mb_h + 1u) >> 1), 64u) << 1, 512u);
		uint32_t colloc = iris_align(iris_align(cmv_w * ((mb_h + 1u) >> 1), 64u) << 1, 512u);
		s->comv = (colloc + cz + 512u) * min_out + 512u;

		/* NON_COMV */
		uint32_t h32 = iris_align(h, 32u);
		uint32_t slices = MIN(((h32 + 15u) >> 4) * 12u, 1800u);
		uint32_t bse = slices * 128u;
		uint32_t vpp = MIN(slices * 512u, 1u << 20);
		s->non_comv = iris_align(iris_align(bse, dma_align) + iris_align(vpp, dma_align) +
		    iris_align(32u * 2048u, dma_align), dma_align);

		/* LINE */
		uint32_t fe_top_d = 640u * aw * 3u;
		uint32_t fe_top_c = 64u * mb_w;
		uint32_t fe_left_c = 64u * mb_h;
		uint32_t se_top_c = 16u * mb_w;
		uint32_t se_left_c = 16u * mb_h;
		uint32_t pe_top_d = 384u * mb_w;
		uint32_t vsp_top = mb_w << 7;
		uint32_t recon = ah * 32u;
		uint32_t qp = ((w + 63u) >> 6) * ((h + 63u) >> 6) * 128u;
		uint32_t lb = iris_align(fe_top_d, dma_align) + iris_align(fe_top_c, dma_align) +
		    iris_align(fe_left_c, dma_align) * pipes + iris_align(se_top_c, dma_align) +
		    iris_align(se_left_c, dma_align) * pipes + iris_align(pe_top_d, dma_align) +
		    iris_align(vsp_top, dma_align) + iris_align(recon, dma_align) * 2u +
		    iris_align(qp, dma_align);
		s->line = iris_align(iris_align(lb, dma_align) + vpss_lb, dma_align);
	} else {
		/* HEVC PERSIST */
		s->persist = iris_align(1024u * 100u + (128u * 32u + 1u) * 4u + 32u * 4096u, dma_align);

		/* HEVC COMV */
		s->comv = iris_align((mb_w * mb_h) << 8, 512u) * min_out + 512u;

		/* HEVC NON_COMV */
		uint32_t lcu_w = iris_align(w, 64u) / 16u;
		uint32_t lcu_h = iris_align(h, 64u) / 16u;
		uint32_t n_bse = MIN(iris_align(lcu_w * lcu_h * 32u, dma_align), 1201u);
		uint32_t bse = 2u * n_bse * 64u;
		uint32_t n_vpp = iris_align(n_bse, 4u);
		uint32_t vpp = MIN(2u * n_vpp * 256u, 1u << 20);
		s->non_comv = iris_align(iris_align(bse, dma_align) + iris_align(vpp, dma_align) +
		    iris_align(32u * 20u * 22u * 4u, dma_align) +
		    iris_align(4u * lcu_w * lcu_h, dma_align) +
		    iris_align(32u * 2048u, dma_align) + 4096u, dma_align);

		/* HEVC LINE */
		uint32_t fe_top_d = 640u * (iris_align(w, 64u) + 8u) * 2u;
		uint32_t fe_top_c = 64u * lcu_w;
		uint32_t fe_left_c = 64u * lcu_h;
		uint32_t se_top_c = 128u * mb_w;
		uint32_t se_left_c = ((h + 63u) / 8u) * 16u;
		uint32_t pe_top_d = 384u * (iris_align(w, 16u) / 16u);
		uint32_t vsp_top = ((w + 63u) >> 6) * 128u;
		uint32_t vsp_left = ((h + 63u) >> 6) * 128u;
		uint32_t recon = ah * 32u;
		uint32_t qp = ((w + 63u) >> 6) * ((h + 63u) >> 6) * 128u;
		uint32_t lb = iris_align(fe_top_d, dma_align) + iris_align(fe_top_c, dma_align) +
		    iris_align(fe_left_c, dma_align) * pipes + iris_align(se_left_c, dma_align) * pipes +
		    iris_align(se_top_c, dma_align) + iris_align(pe_top_d, dma_align) +
		    iris_align(vsp_top, dma_align) + iris_align(vsp_left, dma_align) * pipes +
		    iris_align(recon, dma_align) * 4u + iris_align(qp, dma_align);
		s->line = iris_align(lb + vpss_lb, dma_align);
	}

	/* UBWC DPB size (HFI_NV12_UBWC_IL_CALC_BUF_SIZE_V2) */
	uint32_t ubwc_y_stride = iris_align(w, 128u);
	uint32_t ubwc_y_scl = iris_align(h, 32u);
	uint32_t ubwc_uv_scl = iris_align((h + 1u) >> 1, 32u);
	uint32_t y_meta_stride = iris_align((w + 31u) / 32u, 64u);
	uint32_t y_meta_scl = iris_align((h + 7u) / 8u, 16u);
	uint32_t uv_meta_stride = iris_align((((w + 1u) >> 1) + 15u) / 16u, 64u);
	uint32_t uv_meta_scl = iris_align((((h + 1u) >> 1) + 7u) / 8u, 16u);
	uint32_t y_sz = iris_align(ubwc_y_stride * ubwc_y_scl, 4096u);
	uint32_t uv_sz = iris_align(ubwc_y_stride * ubwc_uv_scl, 4096u);
	uint32_t ym_sz = iris_align(y_meta_stride * y_meta_scl, 4096u);
	uint32_t uvm_sz = iris_align(uv_meta_stride * uv_meta_scl, 4096u);
	if (ten) {
		/* TP10 UBWC: three samples in four bytes, tiles of 48 by 4 */
		ubwc_y_stride = iris_align(iris_align(w, 192u) * 4u / 3u, 256u);
		y_sz = iris_align(ubwc_y_stride * ubwc_y_scl, 4096u);
		uv_sz = iris_align(ubwc_y_stride * ubwc_uv_scl, 4096u);
		ym_sz = iris_align(iris_align((w + 47u) / 48u, 64u) * iris_align((h + 3u) / 4u, 16u), 4096u);
		uvm_sz = iris_align(iris_align((((w + 1u) >> 1) + 23u) / 24u, 64u) * iris_align((((h + 1u) >> 1) + 3u) / 4u, 16u), 4096u);
	}
	s->dpb = (y_sz + uv_sz + ym_sz + uvm_sz) << 1;

	/* Linear NV12 output; of ten bits P010 */
	s->raw_stride_y = ten ? iris_align(w * 2u, 256u) : iris_align(w, 128u);
	s->raw_scanlines_y = iris_align(h, 32u);
	s->raw_stride_uv = s->raw_stride_y;
	s->raw_scanlines_uv = s->raw_scanlines_y / 2u;
	s->raw_size = iris_align(s->raw_stride_y * s->raw_scanlines_y +
	    s->raw_stride_uv * s->raw_scanlines_uv, 4096u);
}

/* The addresses the sessions' buffers have, in either address space of the codec's. */
static struct {
	struct hakios_smmu_context *ctx;
	uint32_t at, size;
} dec_taken[DEC_SESSIONS * (BS_ROOM + 6u + DEC_MAX_RETIRED + DEC_MAX_DPB + DEC_MAX_RAW)];
#define DEC_TAKEN (sizeof(dec_taken) / sizeof(dec_taken[0]))

/* The first SIZE bytes nobody has from FROM up to LIMIT, taken at *PLACE; 0: there are none. */
static uint32_t
dec_take(struct hakios_smmu_context *ctx, uint32_t from, uint32_t limit, uint32_t size, unsigned *place)
{
	unsigned free = DEC_TAKEN;

	for (unsigned i = 0; i < DEC_TAKEN;) {
		if (!dec_taken[i].ctx) {
			free = i;
		} else if (dec_taken[i].ctx == ctx && dec_taken[i].at < from + size && from < dec_taken[i].at + dec_taken[i].size) {
			from = dec_taken[i].at + dec_taken[i].size;
			i = 0;
			continue;
		}
		++i;
	}
	if (free == DEC_TAKEN || from >= limit || size > limit - from) {
		return 0;
	}
	dec_taken[free].ctx = ctx;
	dec_taken[free].at = from;
	dec_taken[free].size = size;
	*place = free;
	return from;
}

static void
dec_give(struct hakios_smmu_context *ctx, uint32_t at)
{
	for (unsigned i = 0; i < DEC_TAKEN; ++i) {
		if (dec_taken[i].ctx == ctx && dec_taken[i].at == at) {
			dec_taken[i].ctx = NULL;
		}
	}
}

/* *CURSOR: past the highest address the session has had there. */
static bool
dec_alloc_buf(struct hakios_smmu_context *ctx, uint32_t *cursor, uint32_t limit,
    uint32_t size, struct iris_dma_buf *buf)
{
	uint32_t alloc_sz = (uint32_t)round_page(size);
	unsigned place = 0;
	uint32_t iova = alloc_sz ? dec_take(ctx, ctx == dec_core.pixels ? DEC_PIXEL_IOVA : HFI_IOVA + HFI_DMA_SIZE, limit,
	    alloc_sz, &place) : 0;
	if (!iova) {
		iris_log("iris_dec: no room for %#x bytes below %#x\n", alloc_sz, limit);
		return false;
	}
	vm_offset_t kva = 0;
	kern_return_t kr = kmem_alloc(kernel_map, &kva, alloc_sz,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS) {
		iris_log("iris_dec: kmem_alloc %u bytes failed (%d)\n", alloc_sz, kr);
		dec_taken[place].ctx = NULL;
		return false;
	}
	hfi_sync((void *)kva, alloc_sz);
	int err = hakios_smmu_map_kva(ctx, iova, kva, alloc_sz, HAKIOS_SMMU_READ | HAKIOS_SMMU_WRITE);
	if (err != 0) {
		iris_log("iris_dec: SMMU map %#x (%u B) failed (%d)\n", iova, alloc_sz, err);
		kmem_free(kernel_map, kva, alloc_sz);
		dec_taken[place].ctx = NULL;
		return false;
	}
	*cursor = MAX(*cursor, iova + alloc_sz);
	buf->kva = kva;
	buf->iova = iova;
	buf->size = alloc_sz;
	buf->asked = size;
	buf->mapped = true;
	return true;
}

static void
dec_unmap_buf(struct hakios_smmu_context *ctx, struct iris_dma_buf *buf)
{
	if (buf->mapped && ctx) {
		(void)hakios_smmu_unmap(ctx, buf->iova, buf->size);
		buf->mapped = false;
		dec_give(ctx, buf->iova);
	}
}

static void
dec_free_buf(struct iris_dma_buf *buf)
{
	if (buf->kva) {
		kmem_free(kernel_map, buf->kva, buf->size);
		buf->kva = 0;
		buf->iova = 0;
		buf->size = 0;
		buf->asked = 0;
	}
}

/* The firmware let go of the internal buffer at IOVA. */
static void
dec_released(struct iris_dec_session *d, uint64_t iova)
{
	for (unsigned i = 0; i < DEC_MAX_RETIRED; ++i) {
		if (d->retired[i].kva && d->retired[i].iova == iova) {
			dec_unmap_buf(d->core->smmu, &d->retired[i]);
			dec_free_buf(&d->retired[i]);
			return;
		}
	}
}

static bool
dec_queue_buffer(struct iris_dec_session *d, unsigned type, unsigned index, unsigned port,
    unsigned iova, unsigned size, unsigned used)
{
	const struct hfi_buffer buffer = {
		.type = type, .index = index, .address = iova, .buffer_size = size, .data_size = used,
	};
	return hfi_command(d->core, d->hfi, HFI_CMD_BUFFER, 1, port, HFI_PAYLOAD_STRUCT, &buffer, sizeof(buffer));
}

static const char *movie_answer(struct iris_dec_session *d, const struct hfi_buffer *out);
static bool dec_offers_layout(struct iris_dec_session *d);
static bool dec_offers_queue(struct iris_dec_session *d);
static bool dec_offer_again(struct iris_dec_session *d, uint32_t number);

/* A message, D's or the firmware's own. */
static int
dec_dispatch_msg(struct iris_dec_session *d, const uint32_t *words, unsigned count, uint32_t wait_cmd)
{
	int found = 0;
	unsigned at = 8;
	for (unsigned i = 0; i < words[7]; ++i) {
		if (count - at < 8) {
			return -1;
		}
		const uint32_t *pkt = words + at;
		unsigned size = pkt[0];
		if ((size & 3) || size < 32 || size / 4 > count - at) {
			return -1;
		}
		uint32_t type = pkt[1];
		uint32_t flags = pkt[2];
		uint32_t port = pkt[4];
		unsigned pwords = (size - 32) / 4;
		if (flags & HFI_FW_ERROR) {
			iris_log("iris_dec: session %u: HFI error packet type %#x flags %#x port %u\n", words[1] ? d->id : 0, type, flags, port);
			d->error = true;
			if (words[1] == 0) {
				dec_all_failed();
			}
			return -1;
		}
		if (d->codec == HFI_ENCODE_HEVC) {
			/* (a movie's: its streams. Its settings are what it was told, and its pictures' return says nothing) */
			struct hfi_buffer b;
			if (type == HFI_CMD_BUFFER && port == HFI_PORT_BITSTREAM && size == 32 + sizeof(b) && d->bs_started) {
				memcpy(&b, pkt + 8, sizeof(b));
				if (movie_answer(d, &b)) {
					d->error = true;
					return -1;
				}
			}
		} else if (type == HFI_PROP_BITSTREAM && pwords >= 1) {
			d->width = pkt[8] >> 16;
			d->height = pkt[8] & 0xffffu;
		} else if (type == HFI_PROP_CROP && pwords >= 2) {
			uint32_t l = pkt[8] >> 16, t = pkt[8] & 0xffffu;
			uint32_t r = pkt[9] >> 16, b = pkt[9] & 0xffffu;
			d->crop_left = l;
			d->crop_top = t;
			d->crop_width = (d->width > l + r) ? (d->width - l - r) : d->width;
			d->crop_height = (d->height > t + b) ? (d->height - t - b) : d->height;
		} else if (type == HFI_PROP_BIT_DEPTH && pwords >= 1) {
			d->bit_depth = pkt[8] >> 16;
		} else if (type == HFI_PROP_FW_MIN_OUT && pwords >= 1) {
			d->fw_min_out = pkt[8];
		} else if (type == HFI_PROP_SIGNAL_COLOR && pwords >= 1) {
			d->color_info = pkt[8];
		} else if (type == HFI_PROP_PROFILE && pwords >= 1) {
			d->profile = pkt[8];
		} else if (type == HFI_PROP_LEVEL && pwords >= 1) {
			d->level = pkt[8];
		} else if (type == HFI_PROP_TIER && pwords >= 1) {
			d->tier = pkt[8];
		} else if (type == HFI_PROP_CODED_FRM && pwords >= 1) {
			d->coded_frames = pkt[8];
		} else if (type == HFI_PROP_POC_TYPE && pwords >= 1) {
			d->poc_type = pkt[8];
		} else if (type == HFI_CMD_SETTINGS) {
			if (port == HFI_PORT_BITSTREAM) {
				d->ipsc_pending = true;
			} else if (port == HFI_PORT_RAW) {
				d->opsc_pending = true;
			}
		} else if (type == HFI_CMD_BUFFER && size == 32 + sizeof(struct hfi_buffer)) {
			struct hfi_buffer b;
			memcpy(&b, pkt + 8, sizeof(b));
			if (b.type == HFI_BUF_BITSTREAM) {
				if (b.index < DEC_BS_SLOTS) {
					d->bs_busy[b.index] = false;
				}
				d->bs_released = true;
			} else if (b.type == HFI_BUF_RAW) {
				if ((b.flags & HFI_BUF_FW_LAST) && d->draining) {
					d->eos_seen = true;
				}
				if (b.data_size > 0 && !(b.flags & HFI_BUF_FW_RELEASE)) {
					unsigned next = (d->ready_tail + 1u) % DEC_READY_RING;
					if (next != d->ready_head) {
						d->ready[d->ready_tail] = b;
						d->ready_tail = next;
					}
				} else if (d->flags & HAKIOS_IRIS_DEC_SURFACES) {
					if (d->raw_started && !(b.flags & HFI_BUF_FW_RELEASE)) {
						(void)dec_offer_again(d, b.index);
					}
				} else if (d->raw_started && !(b.flags & HFI_BUF_FW_RELEASE) &&
				    !((b.flags & HFI_BUF_FW_LAST) && d->draining) && b.index < d->raw_count) {
					(void)dec_queue_buffer(d, HFI_BUF_RAW, b.index, HFI_PORT_RAW,
					    d->raw[b.index].iova, d->raw_size, 0);
				}
			} else if (b.flags & HFI_BUF_FW_RELEASE) {
				dec_released(d, b.address);
			}
		}
		if (wait_cmd && words[1] == d->hfi && type == wait_cmd) {
			if (wait_cmd != HFI_CMD_BUFFER && !(flags & HFI_FW_SUCCESS)) {
				iris_log("iris_dec: HFI cmd %#x missing success flag (%#x)\n", type, flags);
				d->error = true;
				return -1;
			}
			found = 1;
		}
		at += size / 4;
	}
	return at == count ? found : -1;
}

static int
dec_poll_msg(struct iris_dec_session *d, unsigned timeout_ms, uint32_t wait_cmd)
{
	if (!dec_core_up) {
		return -1;
	}
	volatile struct hfi_table *table = (volatile struct hfi_table *)d->core->queues;
	volatile struct hfi_queue *queue = &table->queue[1];
	volatile const uint32_t *ring = (volatile const uint32_t *)
	    (d->core->queues + sizeof(*table) + HFI_RING_WORDS * sizeof(uint32_t));
	unsigned loops = timeout_ms ? timeout_ms * 10u : 1u;
	for (unsigned i = 0; i < loops; ++i) {
		unsigned consumed = queue->read_index;
		unsigned end = __atomic_load_n(&queue->write_index, __ATOMIC_ACQUIRE);
		if (end >= HFI_RING_WORDS || consumed >= HFI_RING_WORDS) {
			dec_all_failed();
			return -1;
		}
		if (end == consumed) {
			if (timeout_ms == 0) {
				return 0;
			}
			delay(100);
			continue;
		}
		unsigned avail = end >= consumed ? end - consumed : HFI_RING_WORDS - consumed + end;
		unsigned size = ring[consumed];
		uint32_t words[256];
		if ((size & 3) || size < 32 || size > sizeof(words) || size / 4 > avail) {
			iris_log("iris_dec: invalid HFI msg size %u (%u/%u)\n", size, consumed, end);
			dec_all_failed();
			return -1;
		}
		for (unsigned w = 0; w < size / 4; ++w) {
			words[w] = ring[consumed];
			if (++consumed == HFI_RING_WORDS) {
				consumed = 0;
			}
		}
		__atomic_store_n(&queue->read_index, consumed, __ATOMIC_RELEASE);
		/* (another session's goes to that one, whoever reads it; one closed since has nobody) */
		struct iris_dec_session *to = words[1] == 0 || words[1] == d->hfi ? d :
		    words[1] <= DEC_SESSIONS && dec_sess[words[1] - 1].active ? &dec_sess[words[1] - 1] : NULL;
		int rc = to ? dec_dispatch_msg(to, words, size / 4, to == d ? wait_cmd : 0) : 0;
		if (rc < 0 && to != d) {
			to->error = true;
			rc = 0;
		}
		if (rc < 0 || d->error) {
			return -1;
		}
		if (wait_cmd == 0 || rc > 0) {
			return 1;
		}
	}
	return 0;
}

static bool
dec_wait_cmd(struct iris_dec_session *d, uint32_t cmd, unsigned timeout_ms)
{
	int rc = dec_poll_msg(d, timeout_ms, cmd);
	if (rc <= 0) {
		iris_log("iris_dec: wait for cmd %#x %s\n", cmd, rc < 0 ? "failed" : "timed out");
		log_firmware_debug(d->core);
		return false;
	}
	return true;
}

static bool
dec_subscribe_psc(struct iris_dec_session *d, uint32_t port, bool force_invalid_crop)
{
	uint32_t payload[10];
	unsigned n = 0;
	payload[n++] = HFI_MODE_PSC;
	payload[n++] = HFI_PROP_BITSTREAM;
	payload[n++] = HFI_PROP_CROP;
	if (d->codec == HFI_DECODE_AVC) {
		payload[n++] = HFI_PROP_CODED_FRM;
		payload[n++] = HFI_PROP_FW_MIN_OUT;
		payload[n++] = HFI_PROP_POC_TYPE;
		payload[n++] = HFI_PROP_PROFILE;
		payload[n++] = HFI_PROP_LEVEL;
		payload[n++] = HFI_PROP_SIGNAL_COLOR;
	} else {
		payload[n++] = HFI_PROP_BIT_DEPTH;
		payload[n++] = HFI_PROP_FW_MIN_OUT;
		payload[n++] = HFI_PROP_PROFILE;
		payload[n++] = HFI_PROP_LEVEL;
		payload[n++] = HFI_PROP_TIER;
		payload[n++] = HFI_PROP_SIGNAL_COLOR;
	}
	if (!hfi_command(d->core, d->hfi, HFI_CMD_SUBSCRIBE, HFI_HOST_REPLY, port,
	    HFI_PAYLOAD_U32_ARR, payload, n * sizeof(uint32_t)) ||
	    !dec_wait_cmd(d, HFI_CMD_SUBSCRIBE, 500)) {
		return false;
	}
	uint32_t res = (d->width << 16) | d->height;
	uint32_t crop_lo = force_invalid_crop ? ((1u << 16) | 1u) : ((d->crop_left << 16) | d->crop_top);
	uint32_t crop_hi = force_invalid_crop ? ((1u << 16) | 1u) :
	    (((d->width - d->crop_left - d->crop_width) << 16) | (d->height - d->crop_top - d->crop_height));
	bool ok = hfi_u32_command(d->core, d->hfi, HFI_PROP_BITSTREAM, 0, port,
	    HFI_PAYLOAD_U32, res, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_CROP, 0, port,
	    HFI_PAYLOAD_PACK64, crop_lo, crop_hi) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_FW_MIN_OUT, 0, port,
	    HFI_PAYLOAD_U32, d->fw_min_out ? d->fw_min_out : 1u, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_PROFILE, 0, port,
	    HFI_PAYLOAD_U32, d->profile, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_LEVEL, 0, port,
	    HFI_PAYLOAD_U32, d->level, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_SIGNAL_COLOR, 0, port,
	    HFI_PAYLOAD_U32, d->color_info, 0);
	if (!ok) {
		return false;
	}
	if (d->codec == HFI_DECODE_AVC) {
		ok = hfi_u32_command(d->core, d->hfi, HFI_PROP_CODED_FRM, 0, port,
		    HFI_PAYLOAD_U32, d->coded_frames ? d->coded_frames : 1u, 0) &&
		    hfi_u32_command(d->core, d->hfi, HFI_PROP_POC_TYPE, 0, port,
		    HFI_PAYLOAD_U32, d->poc_type, 0);
	} else {
		ok = hfi_u32_command(d->core, d->hfi, HFI_PROP_BIT_DEPTH, 0, port,
		    HFI_PAYLOAD_U32, d->bit_depth == 10 ? 10u << 16 | 10u : 8u << 16 | 8u, 0) &&
		    hfi_u32_command(d->core, d->hfi, HFI_PROP_TIER, 0, port,
		    HFI_PAYLOAD_U32, d->tier, 0);
	}
	return ok;
}

static bool
dec_start_output_port(struct iris_dec_session *d)
{
	const bool ten = d->bit_depth == 10u && d->codec == HFI_DECODE_HEVC;
	if (d->bit_depth && d->bit_depth != 8u && !ten) {
		iris_log("iris_dec: unsupported %u-bit stream\n", d->bit_depth);
		return false;
	}
	if (!d->width || !d->height || d->width > HAKIOS_IRIS_DEC_MAX_DIM || d->height > HAKIOS_IRIS_DEC_MAX_DIM) {
		iris_log("iris_dec: invalid negotiated size %ux%u\n", d->width, d->height);
		return false;
	}
	if (!d->crop_width || !d->crop_height) {
		d->crop_left = 0;
		d->crop_top = 0;
		d->crop_width = d->width;
		d->crop_height = d->height;
	}
	uint32_t dpb_n = d->fw_min_out ? d->fw_min_out : 2u;
	if (dpb_n < 2u) {
		dpb_n = 2u;
	}
	if (dpb_n > DEC_MAX_DPB) {
		dpb_n = DEC_MAX_DPB;
	}
	struct iris_dec_sizes sz;
	dec_calc_sizes(d->codec, d->width, d->height, dpb_n, ten, &sz);
	d->stride_y = sz.raw_stride_y;
	d->scanlines_y = sz.raw_scanlines_y;
	d->stride_uv = sz.raw_stride_uv;
	d->scanlines_uv = sz.raw_scanlines_uv;
	d->raw_size = sz.raw_size;
	const bool surfaces = (d->flags & HAKIOS_IRIS_DEC_SURFACES) != 0;
	if (surfaces && !dec_offers_layout(d)) {
		return false;
	}

	/* Output port properties */
	if (!hfi_u32_command(d->core, d->hfi, HFI_PROP_COLOR, 0, HFI_PORT_RAW,
	    HFI_PAYLOAD_U32, ten ? HFI_COLOR_P010 : HFI_COLOR_NV12, 0) ||
	    !hfi_u32_command(d->core, d->hfi, HFI_PROP_STRIDE, 0, HFI_PORT_RAW,       /* (in samples) */
	    HFI_PAYLOAD_PACK64, (d->stride_y >> ten) << 16 | d->scanlines_y, (d->stride_uv >> ten) << 16 | d->scanlines_uv) ||
	    !hfi_u32_command(d->core, d->hfi, HFI_PROP_HOST_COUNT, 0, HFI_PORT_RAW,
	    HFI_PAYLOAD_U32, 64u, 0) ||
	    !hfi_u32_command(d->core, d->hfi, HFI_PROP_PRIORITY, 0, HFI_PORT_NONE,
	    HFI_PAYLOAD_U32, 1u, 0)) {
		return false;
	}
	if (!dec_subscribe_psc(d, HFI_PORT_RAW, false)) {
		return false;
	}

	/* Allocate DPB + linear NV12 output buffers in pixel SMMU */
	uint32_t pix_limit = DEC_PIXEL_IOVA + DEC_PIXEL_WINDOW;
	d->dpb_count = dpb_n;
	for (uint32_t i = 0; i < d->dpb_count; ++i) {
		if (!dec_alloc_buf(d->core->pixels, &d->next_pixel_iova, pix_limit, sz.dpb, &d->dpb[i])) {
			return false;
		}
	}
	/* (into the caller's surfaces: only as many as must be copied, made when one comes) */
	d->raw_count = surfaces ? DEC_OFFERS : MIN(DEC_MAX_RAW, MAX(4u, d->fw_min_out));
	for (uint32_t i = 0; !surfaces && i < d->raw_count; ++i) {
		if (!dec_alloc_buf(d->core->pixels, &d->next_pixel_iova, pix_limit, d->raw_size, &d->raw[i])) {
			return false;
		}
	}

	/* START output port, then queue DPB and RAW buffers */
	if (!hfi_u32_command(d->core, d->hfi, HFI_CMD_START, HFI_HOST_REPLY, HFI_PORT_RAW,
	    HFI_PAYLOAD_NONE, 0, 0) ||
	    !dec_wait_cmd(d, HFI_CMD_START, 1000)) {
		return false;
	}
	d->raw_started = true;
	for (uint32_t i = 0; i < d->dpb_count; ++i) {
		if (!dec_queue_buffer(d, HFI_BUF_DPB, i, HFI_PORT_RAW, d->dpb[i].iova, sz.dpb, 0)) {
			return false;
		}
	}
	for (uint32_t i = 0; !surfaces && i < d->raw_count; ++i) {
		if (!dec_queue_buffer(d, HFI_BUF_RAW, i, HFI_PORT_RAW, d->raw[i].iova, d->raw_size, 0)) {
			return false;
		}
	}
	iris_log("iris_dec: output started %ux%u (crop %u,%u %ux%u) stride %u/%u dpb %u %s\n",
	    d->width, d->height, d->crop_left, d->crop_top, d->crop_width, d->crop_height,
	    d->stride_y, d->scanlines_y, d->dpb_count, surfaces ? "into surfaces" : "copied out");
	return !surfaces || dec_offers_queue(d);
}

static bool
dec_handle_ipsc(struct iris_dec_session *d)
{
	d->ipsc_pending = false;
	iris_log("iris_dec: IPSC %ux%u crop %ux%u bit_depth %u fw_min_out %u color %#x\n",
	    d->width, d->height, d->crop_width, d->crop_height, d->bit_depth, d->fw_min_out, d->color_info);

	/* Check if input internal buffers need to grow (initial hint was smaller than stream) */
	struct iris_dec_sizes sz;
	dec_calc_sizes(d->codec, d->width, d->height, d->fw_min_out ? d->fw_min_out : 4u, d->bit_depth == 10u, &sz);
	uint32_t media_limit = HFI_IOVA + DEC_MEDIA_WINDOW;
	struct { struct iris_dma_buf *b; uint32_t type; uint32_t need; } ints[] = {
		{ &d->bin, HFI_BUF_BIN, sz.bin },
		{ &d->comv, HFI_BUF_COMV, sz.comv },
		{ &d->non_comv, HFI_BUF_NON_COMV, sz.non_comv },
		{ &d->line, HFI_BUF_LINE, sz.line },
	};
	for (unsigned i = 0; i < 4; ++i) {
		if (ints[i].b->size < ints[i].need) {
			unsigned slot = 0;
			while (slot < DEC_MAX_RETIRED && d->retired[slot].kva) {
				++slot;
			}
			if (slot == DEC_MAX_RETIRED) {
				iris_log("iris_dec: no room to replace buffer type %u\n", ints[i].type);
				return false;
			}
			iris_log("iris_dec: buffer type %u grows from %u to %u bytes\n",
			    ints[i].type, ints[i].b->asked, ints[i].need);
			/* (the size it was queued with: the firmware refuses a release of any other, "signature mismatch") */
			struct hfi_buffer rel = {
				.type = ints[i].type, .index = 0, .address = ints[i].b->iova,
				.buffer_size = ints[i].b->asked, .flags = HFI_BUF_FLAG_RELEASE,
			};
			if (!hfi_command(d->core, d->hfi, HFI_CMD_BUFFER, 1, HFI_PORT_BITSTREAM,
			    HFI_PAYLOAD_STRUCT, &rel, sizeof(rel))) {
				return false;
			}
			struct iris_dma_buf fresh = { 0 };
			if (!dec_alloc_buf(d->core->smmu, &d->next_media_iova, media_limit, ints[i].need, &fresh) ||
			    !dec_queue_buffer(d, ints[i].type, 0, HFI_PORT_BITSTREAM, fresh.iova, ints[i].need, 0)) {
				dec_unmap_buf(d->core->smmu, &fresh);
				dec_free_buf(&fresh);
				return false;
			}
			d->retired[slot] = *ints[i].b;
			*ints[i].b = fresh;
		}
	}

	if (!hfi_u32_command(d->core, d->hfi, HFI_PROP_STAGE, 0, HFI_PORT_NONE, HFI_PAYLOAD_U32, 2u, 0) ||
	    !hfi_u32_command(d->core, d->hfi, HFI_PROP_PIPE, 0, HFI_PORT_NONE, HFI_PAYLOAD_U32, 4u, 0) ||
	    !hfi_u32_command(d->core, d->hfi, HFI_CMD_RESUME, HFI_HOST_REPLY, HFI_PORT_BITSTREAM,
	    HFI_PAYLOAD_NONE, 0, 0) ||
	    !dec_wait_cmd(d, HFI_CMD_RESUME, 1000)) {
		return false;
	}
	if (!d->raw_started) {
		return dec_start_output_port(d);
	}
	return true;
}

/* D's buffers out of the codec's address spaces */
static void
dec_unmap_all(struct iris_dec_session *d)
{
	for (uint32_t i = 0; i < d->dpb_count; ++i) {
		dec_unmap_buf(dec_core.pixels, &d->dpb[i]);
	}
	for (uint32_t i = 0; i < d->raw_count; ++i) {
		dec_unmap_buf(dec_core.pixels, &d->raw[i]);
	}
	for (uint32_t i = 0; i < MOVIE_MAPS; ++i) {
		if (d->maps[i].surface) {
			(void)hakios_smmu_unmap(dec_core.pixels, d->maps[i].iova, d->maps[i].bytes);
		}
	}
	if (d->map_iova) {
		dec_give(dec_core.pixels, d->map_iova);
	}
	for (uint32_t i = 0; i < BS_ROOM; ++i) {
		dec_unmap_buf(dec_core.smmu, &d->bs[i]);
	}
	dec_unmap_buf(dec_core.smmu, &d->persist);
	dec_unmap_buf(dec_core.smmu, &d->bin);
	dec_unmap_buf(dec_core.smmu, &d->comv);
	dec_unmap_buf(dec_core.smmu, &d->non_comv);
	dec_unmap_buf(dec_core.smmu, &d->line);
	for (uint32_t i = 0; i < DEC_MAX_RETIRED; ++i) {
		dec_unmap_buf(dec_core.smmu, &d->retired[i]);
	}
}

/* ... and given back */
static void
dec_free_all(struct iris_dec_session *d)
{
	for (uint32_t i = 0; i < MOVIE_MAPS; ++i) {
		if (d->maps[i].surface) {
			hakios_surface_drop(d->maps[i].surface);
		}
		if (d->maps[i].chroma) {
			kmem_free(kernel_map, d->maps[i].chroma, d->maps[i].chroma_bytes);
		}
	}
	for (uint32_t i = 0; i < DEC_OFFERS; ++i) {
		if (d->offers[i].surface && !d->offers[i].map) {
			hakios_surface_drop(d->offers[i].surface);
		}
	}
	dec_free_buf(&d->blank);
	for (uint32_t i = 0; i < d->dpb_count; ++i) {
		dec_free_buf(&d->dpb[i]);
	}
	for (uint32_t i = 0; i < d->raw_count; ++i) {
		dec_free_buf(&d->raw[i]);
	}
	for (uint32_t i = 0; i < BS_ROOM; ++i) {
		dec_free_buf(&d->bs[i]);
	}
	dec_free_buf(&d->persist);
	dec_free_buf(&d->bin);
	dec_free_buf(&d->comv);
	dec_free_buf(&d->non_comv);
	dec_free_buf(&d->line);
	for (uint32_t i = 0; i < DEC_MAX_RETIRED; ++i) {
		dec_free_buf(&d->retired[i]);
	}
}

/*
 * The codec stopped, every session's buffers out of its address spaces, its power given back. The sessions there still are
 * fail from here on, and keep their memory until they close. False: something did not stop, and iris_result says so.
 */
static bool
dec_stop_core(void)
{
	bool ok = true;

	dec_core_up = false;
	dec_all_failed();
	/* Shut down PAS and quiesce codec BEFORE unmapping SMMU buffers */
	if (dec_core.pas_initialized) {
		bool shutdown = scm("PAS SHUTDOWN", PAS_SHUTDOWN, 1, PAS_ID, 0, 0, 0);
		dec_core.pas_initialized = false;
		ok = shutdown && quiesce_codec(&dec_core);
		if (!shutdown && dec_core.auth_attempted) {
			iris_log("iris_dec: PAS shutdown failed; quarantining codec\n");
			iris_result = -2;
			for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
				dec_sess[i].active = false;     /* (their memory may be written still: never freed) */
			}
			return false;
		}
	}
	for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
		if (dec_sess[i].active) {
			dec_unmap_all(&dec_sess[i]);
		}
	}
	/* Release SMMU contexts, ARP, queues, and power */
	ok = cleanup(&dec_core) && ok;
	memset(&dec_core, 0, sizeof(dec_core));
	memset(dec_taken, 0, sizeof(dec_taken));
	if (!ok) {
		iris_result = -2;
	}
	return ok;
}

static void
dec_close_locked(struct iris_dec_session *d)
{
	if (!d->active) {
		return;
	}
	bool done = false;      /* the firmware let go of all it had */

	/* (a stream it could not decode ends its own session only, as long as there are others) */
	if (dec_core_up && !dec_core_ill && d->session_open && (!d->error || dec_active(d))) {
		d->error = false;
		done = true;
		if (d->raw_started) {
			d->raw_started = false;
			done = hfi_u32_command(d->core, d->hfi, HFI_CMD_STOP,
			    HFI_HOST_REPLY | HFI_HOST_KEEP, HFI_PORT_RAW, HFI_PAYLOAD_NONE, 0, 0) &&
			    dec_wait_cmd(d, HFI_CMD_STOP, 500);
		}
		if (d->bs_started) {
			d->bs_started = false;
			done = hfi_u32_command(d->core, d->hfi, HFI_CMD_STOP,
			    HFI_HOST_REPLY | HFI_HOST_KEEP, HFI_PORT_BITSTREAM, HFI_PAYLOAD_NONE, 0, 0) &&
			    dec_wait_cmd(d, HFI_CMD_STOP, 500) && done;
		}
		done = hfi_u32_command(d->core, d->hfi, HFI_CMD_CLOSE,
		    HFI_HOST_REPLY | HFI_HOST_KEEP, HFI_PORT_NONE, HFI_PAYLOAD_NONE, 0, 0) &&
		    dec_wait_cmd(d, HFI_CMD_CLOSE, 500) && done;
		d->session_open = false;
	}

	const char *codec = "stopped";
	if (dec_core_up) {
		if (done && dec_active(d)) {
			dec_unmap_all(d);
			codec = "goes on";
		} else {
			if (dec_active(d)) {
				iris_log("iris_dec: session %u did not close: the codec stops, and the others with it\n", d->id);
			}
			codec = dec_stop_core() ? "stopped" : "FAILED to stop";
			if (!d->active) {
				return;
			}
		}
	}
	dec_free_all(d);
	iris_log("iris_dec: session %u closed (the codec %s%s", d->id, codec, d->given ? "" : ")\n");
	if (d->given) {
		iris_log("; %u frames into surfaces, %u of them copied)\n", d->given, d->copied);
	}
	memset(d, 0, sizeof(*d));
}

static void
dec_close_all(void)
{
	for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
		dec_close_locked(&dec_sess[i]);
	}
}

/* The sessions whose process ended without closing them. */
static void
dec_reap(void)
{
	for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
		struct proc *owner = dec_sess[i].active ? proc_find(dec_sess[i].owner_pid) : NULL;

		if (owner != NULL) {
			proc_rele(owner);
		} else if (dec_sess[i].active) {
			iris_log("iris_dec: reaping stale session %u (pid %d gone)\n", dec_sess[i].id, dec_sess[i].owner_pid);
			dec_close_locked(&dec_sess[i]);
		}
	}
}

/* A place for a session, zeroed; NULL when all are taken. */
static struct iris_dec_session *
dec_new(pid_t pid)
{
	for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
		struct iris_dec_session *d = &dec_sess[i];

		if (!d->active) {
			memset(d, 0, sizeof(*d));
			d->active = true;
			d->core = &dec_core;
			d->hfi = i + 1;
			d->owner_pid = pid;
			d->id = dec_next_id++;
			if (d->id == 0) {
				d->id = dec_next_id++;
			}
			return d;
		}
	}
	return NULL;
}

static bool
dec_boot_core(void)
{
	struct iris_probe *p = &dec_core;
	if (dec_core_up) {
		return true;
	}
	memset(p, 0, sizeof(*p));
	dec_core_ill = false;
	dec_core_up = true;     /* (from here: whatever there is of it dec_stop_core() takes down) */
	p->media_size = DEC_MEDIA_WINDOW - HFI_DMA_SIZE;
	const char *step = "RPMh power";
	bool ok = hakios_cam_power_vote(&p->power, HAKIOS_RPMH_IRIS, true);
	if (ok) {
		step = "map regs";
		p->gcc = ml_io_map_unmappable(trunc_page(GCC_VIDEO_PA), PAGE_SIZE, VM_WIMG_IO);
		if (p->gcc) {
			p->gcc += GCC_VIDEO_PA & PAGE_MASK;
		}
		p->cc = ml_io_map_unmappable(VIDEO_CC_PA, 0x10000, VM_WIMG_IO);
		p->regs = ml_io_map_unmappable(IRIS_PA, IRIS_REG_SIZE, VM_WIMG_IO);
		ok = p->gcc && p->cc && p->regs && power_up(p, 7, &step);
	}
	if (ok) {
		step = "HFI queues and SMMU";
		ok = setup_queues(p, true) && load_firmware(p, &step);
	}
	if (ok) {
		step = "pixel SMMU";
		p->pixels = hakios_smmu_claim(0x2187, 0x400, DEC_PIXEL_IOVA, DEC_PIXEL_WINDOW, "Iris2 dec pixels");
		ok = p->pixels != NULL;
	}
	if (ok) {
		step = "VIDEO_PROTECT + boot";
		ok = scm("VIDEO_PROTECT", SCM_VIDEO_PROTECT, 4, 0, HFI_IOVA, 0x01000000, 0x24800000) &&
		    boot_codec(p);
	}
	if (ok) {
		step = "HFI INIT";
		ok = hfi_send(p, hfi_init_message, sizeof(hfi_init_message)) &&
		    hfi_wait(p, 0, HFI_CMD_INIT, NULL);
	}
	if (ok) {
		step = "HFI IMAGE_VERSION";
		ok = hfi_send(p, hfi_version_message, sizeof(hfi_version_message)) &&
		    hfi_wait(p, 0, HFI_IMAGE_VERSION, NULL);
	}
	if (ok) {
		p->command_header = 2;
		p->command_packet = 9;
		ok = resume_idle_codec(p, &step);
	}
	if (ok) {
		step = "debug level + ARP";
		ok = hfi_u32_command(p, 0, HFI_DEBUG_LEVEL, 0, HFI_PORT_NONE, HFI_PAYLOAD_ENUM, 0x3f, 0) &&
		    setup_arp(p);
	}
	if (!ok) {
		iris_log("iris_dec: core boot failed at %s\n", step);
	}
	return ok;
}

static int
dec_open_locked(struct hakios_iris_dec_open *req, struct proc *proc)
{
	if ((req->codec != HAKIOS_IRIS_CODEC_AVC && req->codec != HAKIOS_IRIS_CODEC_HEVC) ||
	    req->width < 16 || req->width > HAKIOS_IRIS_DEC_MAX_DIM ||
	    req->height < 16 || req->height > HAKIOS_IRIS_DEC_MAX_DIM ||
	    req->extradata_size > HAKIOS_IRIS_DEC_MAX_EXTRA ||
	    (req->extradata_size && (!req->extradata || (req->flags & HAKIOS_IRIS_DEC_SURFACES))) || req->reserved) {
		return EINVAL;
	}
	if (iris_result == -2) {
		return EIO;
	}
	if (!parse_firmware()) {
		return ENOENT;
	}
	dec_reap();
	if (iris_result == -2) {
		return EIO;
	}
	unsigned decoders = 0;
	for (unsigned i = 0; i < DEC_SESSIONS; ++i) {
		decoders += dec_sess[i].active && dec_sess[i].codec != HFI_ENCODE_HEVC;
	}
	struct iris_dec_session *d = decoders < DEC_DECODERS ? dec_new(proc ? proc_pid(proc) : 0) : NULL;
	if (d == NULL) {
		return EBUSY;
	}
	d->codec = req->codec;
	d->flags = req->flags;
	d->width = req->width;
	d->height = req->height;
	d->crop_width = req->width;
	d->crop_height = req->height;
	d->bit_depth = 8;
	d->level = 0xffffffffu;
	d->coded_frames = 1;
	d->fw_min_out = (req->flags & HAKIOS_IRIS_DEC_DECODE_ORDER) ? 2u : 6u;
	d->next_media_iova = HFI_IOVA + HFI_DMA_SIZE;
	d->next_pixel_iova = DEC_PIXEL_IOVA;

	if (!dec_boot_core()) {
		dec_close_locked(d);
		return EIO;
	}

	/* Open HFI decode session */
	if (!hfi_u32_command(d->core, 0, HFI_CMD_OPEN, HFI_HOST_REPLY, HFI_PORT_NONE,
	    HFI_PAYLOAD_U32, d->hfi, 0) ||
	    !dec_wait_cmd(d, HFI_CMD_OPEN, 1000)) {
		dec_close_locked(d);
		return EIO;
	}
	d->session_open = true;

	/* Session & input port properties */
	uint32_t dec_order = (d->flags & HAKIOS_IRIS_DEC_DECODE_ORDER) ? 1u : 0u;
	bool ok = hfi_u32_command(d->core, d->hfi, HFI_PROP_CODEC, 0, HFI_PORT_NONE,
	    HFI_PAYLOAD_ENUM, d->codec, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_SECURE, 0, HFI_PORT_NONE,
	    HFI_PAYLOAD_U32, 0, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_STAGE, 0, HFI_PORT_NONE,
	    HFI_PAYLOAD_U32, 2u, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_PIPE, 0, HFI_PORT_NONE,
	    HFI_PAYLOAD_U32, 4u, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_DEC_ORDER, 0, HFI_PORT_BITSTREAM,
	    HFI_PAYLOAD_U32, dec_order, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_DEC_RAP, 0, HFI_PORT_BITSTREAM,
	    HFI_PAYLOAD_U32, 1u, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_CONCEAL_8, 0, HFI_PORT_BITSTREAM,
	    HFI_PAYLOAD_U32, 0x8020010u, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_CONCEAL_10, 0, HFI_PORT_BITSTREAM,
	    HFI_PAYLOAD_U32, 0x20080040u, 0) &&
	    hfi_u32_command(d->core, d->hfi, HFI_PROP_HOST_COUNT, 0, HFI_PORT_BITSTREAM,
	    HFI_PAYLOAD_U32, 64u, 0);

	/* Queue ARP + PERSIST + input internal buffers (pre-size for 64-aligned CTU dims & 12 refs to avoid IPSC realloc) */
	struct iris_dec_sizes sz;
	dec_calc_sizes(d->codec, iris_align(d->width, 64u), iris_align(d->height, 64u), 12u, false, &sz);
	uint32_t media_limit = HFI_IOVA + DEC_MEDIA_WINDOW;
	uint32_t bs_size = MAX(512u * 1024u, MIN(HAKIOS_IRIS_DEC_MAX_INPUT, d->width * d->height));

	ok = ok &&
	    dec_queue_buffer(d, HFI_BUF_ARP, 0, HFI_PORT_NONE, IRIS_ARP_IOVA, IRIS_ARP_SIZE, 0) &&
	    dec_alloc_buf(d->core->smmu, &d->next_media_iova, media_limit, sz.persist, &d->persist) &&
	    dec_queue_buffer(d, HFI_BUF_PERSIST, 0, HFI_PORT_NONE, d->persist.iova, sz.persist, 0) &&
	    dec_alloc_buf(d->core->smmu, &d->next_media_iova, media_limit, sz.bin, &d->bin) &&
	    dec_queue_buffer(d, HFI_BUF_BIN, 0, HFI_PORT_BITSTREAM, d->bin.iova, sz.bin, 0) &&
	    dec_alloc_buf(d->core->smmu, &d->next_media_iova, media_limit, sz.comv, &d->comv) &&
	    dec_queue_buffer(d, HFI_BUF_COMV, 0, HFI_PORT_BITSTREAM, d->comv.iova, sz.comv, 0) &&
	    dec_alloc_buf(d->core->smmu, &d->next_media_iova, media_limit, sz.non_comv, &d->non_comv) &&
	    dec_queue_buffer(d, HFI_BUF_NON_COMV, 0, HFI_PORT_BITSTREAM, d->non_comv.iova, sz.non_comv, 0) &&
	    dec_alloc_buf(d->core->smmu, &d->next_media_iova, media_limit, sz.line, &d->line) &&
	    dec_queue_buffer(d, HFI_BUF_LINE, 0, HFI_PORT_BITSTREAM, d->line.iova, sz.line, 0);

	for (uint32_t i = 0; ok && i < DEC_BS_SLOTS; ++i) {
		ok = dec_alloc_buf(d->core->smmu, &d->next_media_iova, media_limit, bs_size, &d->bs[i]);
	}

	/* Subscribe to input PSC with invalid crop so firmware always reports true SPS geometry */
	ok = ok && dec_subscribe_psc(d, HFI_PORT_BITSTREAM, true);

	/* Start bitstream (input) port */
	ok = ok &&
	    hfi_u32_command(d->core, d->hfi, HFI_CMD_START, HFI_HOST_REPLY, HFI_PORT_BITSTREAM,
	    HFI_PAYLOAD_NONE, 0, 0) &&
	    dec_wait_cmd(d, HFI_CMD_START, 1000);
	if (!ok) {
		log_firmware_debug(d->core);
		dec_close_locked(d);
		return EIO;
	}
	d->bs_started = true;

	/* Optional extradata (VPS/SPS/PPS): feed immediately to negotiate output port now */
	if (req->extradata_size > 0) {
		if (copyin(req->extradata, (void *)d->bs[0].kva, req->extradata_size) != 0) {
			dec_close_locked(d);
			return EFAULT;
		}
		hfi_sync((void *)d->bs[0].kva, req->extradata_size);
		d->bs_busy[0] = true;
		d->bs_released = false;
		if (!dec_queue_buffer(d, HFI_BUF_BITSTREAM, 0, HFI_PORT_BITSTREAM,
		    d->bs[0].iova, d->bs[0].size, req->extradata_size)) {
			dec_close_locked(d);
			return EIO;
		}
		/* Wait briefly for IPSC or bitstream release (some streams only emit IPSC on first slice) */
		for (unsigned t = 0; t < 200 && !d->ipsc_pending && !d->bs_released && !d->error; ++t) {
			(void)dec_poll_msg(d, 5, 0);
		}
		if (d->error) {
			log_firmware_debug(d->core);
			dec_close_locked(d);
			return EIO;
		}
		if (d->ipsc_pending && !dec_handle_ipsc(d)) {
			log_firmware_debug(d->core);
			dec_close_locked(d);
			return EIO;
		}
	}

	req->session_id = d->id;
	req->out_width = d->raw_started ? d->crop_width : 0;
	req->out_height = d->raw_started ? d->crop_height : 0;
	req->stride = d->stride_y;
	req->scanlines = d->scanlines_y;
	req->crop_left = d->crop_left;
	req->crop_top = d->crop_top;
	req->crop_width = d->crop_width;
	req->crop_height = d->crop_height;
	req->color_info = d->color_info;
	iris_log("iris_dec: session %u opened (codec %u %ux%u, out %s)\n",
	    d->id, d->codec, d->width, d->height, d->raw_started ? "ready" : "pending first frame");
	return 0;
}

static int
dec_copyout_frame(struct iris_dec_session *d, const struct hfi_buffer *b, struct hakios_iris_dec_frame *req)
{
	if (b->index >= d->raw_count) {
		return EIO;
	}
	const bool ten = d->bit_depth == 10u;
	uint32_t w = d->crop_width << ten;      /* (bytes) */
	uint32_t h = d->crop_height;
	uint32_t dst_sy = req->output_stride_y ? req->output_stride_y : w;
	uint32_t dst_suv = req->output_stride_uv ? req->output_stride_uv : dst_sy;
	if (!req->output_y || dst_sy < w || dst_suv < w ||
	    (req->output_max_height && req->output_max_height < h)) {
		return EINVAL;
	}
	user_addr_t dst_y = req->output_y;
	user_addr_t dst_uv = req->output_uv ? req->output_uv : (dst_y + (user_addr_t)dst_sy * h);

	const uint8_t *base = (const uint8_t *)d->raw[b->index].kva + b->data_offset;
	hfi_sync(base, d->raw_size);
	const uint8_t *src_y = base + (size_t)d->crop_top * d->stride_y + (d->crop_left << ten);
	const uint8_t *src_uv = base + (size_t)d->stride_y * d->scanlines_y +
	    (size_t)(d->crop_top / 2u) * d->stride_uv + ((d->crop_left & ~1u) << ten);

	if (dst_sy == d->stride_y && d->crop_left == 0 && d->crop_top == 0 && w == d->stride_y) {
		if (copyout(src_y, dst_y, (size_t)dst_sy * h) != 0) {
			return EFAULT;
		}
	} else {
		for (uint32_t y = 0; y < h; ++y) {
			if (copyout(src_y + (size_t)y * d->stride_y, dst_y + (user_addr_t)y * dst_sy, w) != 0) {
				return EFAULT;
			}
		}
	}
	uint32_t uv_h = h / 2u;
	if (dst_suv == d->stride_uv && d->crop_left == 0 && d->crop_top == 0 && w == d->stride_uv) {
		if (copyout(src_uv, dst_uv, (size_t)dst_suv * uv_h) != 0) {
			return EFAULT;
		}
	} else {
		for (uint32_t y = 0; y < uv_h; ++y) {
			if (copyout(src_uv + (size_t)y * d->stride_uv, dst_uv + (user_addr_t)y * dst_suv, w) != 0) {
				return EFAULT;
			}
		}
	}

	req->out_width = d->crop_width;
	req->out_height = h;
	req->out_timestamp = b->timestamp;
	req->out_flags |= HAKIOS_IRIS_DEC_OUT_FRAME;
	return 0;
}

/* The lock let go for US, for the other sessions; false when D was closed meanwhile. */
static bool
dec_pause(struct iris_dec_session *d, uint32_t id, uint32_t us)
{
	lck_mtx_unlock(&iris_lock);
	iris_sleep_us(us);
	lck_mtx_lock(&iris_lock);
	return d->active && d->id == id && !d->error;
}

static int
dec_frame_locked(struct hakios_iris_dec_frame *req)
{
	struct iris_dec_session *d = dec_find(req->session_id);
	if (!d || d->codec == HFI_ENCODE_HEVC || d->error || (d->flags & HAKIOS_IRIS_DEC_SURFACES)) {
		return d && d->error ? EIO : EINVAL;
	}
	if (req->input_size > HAKIOS_IRIS_DEC_MAX_INPUT || (req->input_size && !req->input)) {
		return EINVAL;
	}
	req->out_flags = 0;
	req->out_width = 0;
	req->out_height = 0;
	req->out_timestamp = 0;
	req->elapsed_us = 0;

	uint64_t started = mach_absolute_time();

	/* Queue new bitstream input if provided */
	if (req->input_size > 0) {
		int slot = -1;
		for (unsigned wait = 0; wait < 200 && slot < 0 && !d->error; ++wait) {
			for (unsigned i = 0; i < DEC_BS_SLOTS; ++i) {
				if (!d->bs_busy[i]) {
					slot = (int)i;
					break;
				}
			}
			if (slot < 0) {
				if (dec_poll_msg(d, 0, 0) == 0 && !dec_pause(d, req->session_id, 5000)) {
					return EIO;
				}
				if (d->ipsc_pending && !dec_handle_ipsc(d)) {
					return EIO;
				}
			}
		}
		if (slot < 0 || req->input_size > d->bs[slot].size) {
			return slot < 0 ? ETIMEDOUT : EMSGSIZE;
		}
		if (copyin(req->input, (void *)d->bs[slot].kva, req->input_size) != 0) {
			return EFAULT;
		}
		hfi_sync((void *)d->bs[slot].kva, req->input_size);
		d->bs_busy[slot] = true;
		d->bs_released = false;
		const struct hfi_buffer buf = {
			.type = HFI_BUF_BITSTREAM, .index = (uint32_t)slot,
			.address = d->bs[slot].iova, .buffer_size = d->bs[slot].size,
			.data_size = req->input_size, .timestamp = req->timestamp,
		};
		if (!hfi_command(d->core, d->hfi, HFI_CMD_BUFFER, 1, HFI_PORT_BITSTREAM,
		    HFI_PAYLOAD_STRUCT, &buf, sizeof(buf))) {
			return EIO;
		}
	}

	/* Trigger HFI_CMD_DRAIN once if requested */
	if ((req->flags & HAKIOS_IRIS_DEC_FLAG_DRAIN) && !d->draining) {
		d->draining = true;
		if (!hfi_u32_command(d->core, d->hfi, HFI_CMD_DRAIN, HFI_HOST_REPLY,
		    HFI_PORT_BITSTREAM, HFI_PAYLOAD_NONE, 0, 0)) {
			return EIO;
		}
	}

	/* Pump HFI messages until we have a decoded frame, EOS, or (for normal feed) input consumed */
	bool decode_order = (d->flags & HAKIOS_IRIS_DEC_DECODE_ORDER) != 0;
	unsigned max_wait_ms = (d->draining || decode_order) ? 1000u : 250u;
	uint64_t waiting = mach_absolute_time(), waited_ms = 0;
	while (d->ready_head == d->ready_tail && !d->eos_seen && !d->error) {
		int rc = dec_poll_msg(d, 0, 0);
		if (rc < 0) {
			log_firmware_debug(d->core);
			return EIO;
		}
		if (d->ipsc_pending) {
			if (!dec_handle_ipsc(d)) {
				log_firmware_debug(d->core);
				return EIO;
			}
			continue;
		}
		if (d->opsc_pending) {
			d->opsc_pending = false;
			(void)hfi_u32_command(d->core, d->hfi, HFI_CMD_RESUME, HFI_HOST_REPLY,
			    HFI_PORT_RAW, HFI_PAYLOAD_NONE, 0, 0);
			continue;
		}
		if (d->ready_head != d->ready_tail || d->eos_seen) {
			break;
		}
		/* For video streams with reordering, once input is released and no frame arrived within 2 ms,
		 * return immediately so caller can feed the next frame into the reorder pipeline. */
		if (!d->draining && !decode_order && req->input_size > 0 && d->bs_released && waited_ms >= 2u) {
			break;
		}
		if (!d->draining && req->input_size == 0) {
			break;
		}
		if (rc == 0) {
			if (waited_ms >= max_wait_ms) {
				break;
			}
			if (!dec_pause(d, req->session_id, 250)) {
				return EIO;
			}
			absolutetime_to_nanoseconds(mach_absolute_time() - waiting, &waited_ms);
			waited_ms /= NSEC_PER_MSEC;
		}
	}
	if (d->error) {
		return EIO;
	}

	int err = 0;
	if (d->ready_head != d->ready_tail) {
		struct hfi_buffer frame = d->ready[d->ready_head];
		d->ready_head = (d->ready_head + 1u) % DEC_READY_RING;
		err = dec_copyout_frame(d, &frame, req);
		/* Return RAW buffer slot to firmware unless drain already completed */
		if (d->raw_started && !d->eos_seen && frame.index < d->raw_count) {
			(void)dec_queue_buffer(d, HFI_BUF_RAW, frame.index, HFI_PORT_RAW,
			    d->raw[frame.index].iova, d->raw_size, 0);
		}
		if (d->ready_head != d->ready_tail) {
			req->out_flags |= HAKIOS_IRIS_DEC_OUT_MORE;
		}
	}
	if (d->eos_seen && d->ready_head == d->ready_tail) {
		req->out_flags |= HAKIOS_IRIS_DEC_OUT_EOS;
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
	req->elapsed_us = ns / 1000;
	return err;
}

/* A movie coded: a session like the decoders', beside them.
 * Linear NV12, or P010 for a movie in HDR ('x420', coded as Main 10), its rows 128-byte aligned (P010's 256) as the hardware reads them whatever stride it is told (a width of 1440 without
 * it read past the buffer), coded sizes of whole 32s, no B frames. */

/* Whether the encoder can read V's luma where it lies, in rows of ROW bytes. (CoreVideo's recordings begin 512 bytes into
 * a page.) */
static bool
movie_direct(const struct hakios_surface_view *v, uint32_t row)
{
	return v->plane[0].stride == row && !((uintptr_t)v->plane[0].at & 255u);
}

/* The input's layout for the session, from its first frame: rows as that surface has them if the encoder can read them.
 * The encoder takes the chroma from the picture's rows made up to a multiple of 32 and refuses any other place (told 1112,
 * 1120 or 1152 for 1080 rows it read from 1088: green at the top of a square movie). */
static void
movie_layout(struct iris_dec_session *d, const struct hakios_surface_view *v, uint32_t width, uint32_t height)
{
	const uint32_t stride = v->plane[0].stride;
	if (d->bit_depth == 10) {
		/* (two bytes a sample; rows of whole 256s) */
		d->row = !(stride & 255u) && stride <= HAKIOS_IRIS_MAX_STRIDE && movie_direct(v, stride) ? stride : iris_align(width * 2u, 256u);
		d->lines = iris_align(height, 32u);
		return;
	}
	d->row = !(stride & 127u) && stride <= HAKIOS_IRIS_MAX_STRIDE && movie_direct(v, stride) ? stride : iris_align(width, 128u);
	d->lines = iris_align(height, 32u);
}

static bool
movie_start(struct iris_dec_session *d, unsigned port)
{
	return hfi_u32_command(d->core, d->hfi, HFI_CMD_START, HFI_HOST_REPLY, port, HFI_PAYLOAD_NONE, 0, 0) &&
	    dec_wait_cmd(d, HFI_CMD_START, 1000);
}

static bool
movie_init(struct iris_dec_session *d, const struct hakios_surface_view *v, uint32_t width, uint32_t height, uint32_t fps,
    uint32_t bitrate, uint32_t color_info)
{
	struct iris_probe *p = d->core;
	uint32_t coded_w = iris_align(width, 32u);
	uint32_t coded_h = iris_align(height, 32u);     /* (padded by 32 rows or more it codes nothing: 1440 as 1472, 720 as 768) */
	bool is_4k = (uint64_t)coded_w * coded_h > 1920ull * 1088ull;
	if (!fps) {
		fps = 30u;
	}
	if (!bitrate) {
		/* (a whole frame a second and the changes between: half of what whole frames alone took, and half as much again
		 * for twice the frames, which differ less) */
		bitrate = is_4k ? 32000000u : 14000000u;
		for (uint32_t rate = 30u; rate < fps; rate *= 2u) {
			bitrate += bitrate / 2u;
		}
		bitrate += v->format == 'x420' ? bitrate / 4u : 0;
	}
	d->codec = HFI_ENCODE_HEVC;
	d->fps = fps;
	d->width = coded_w;
	d->height = coded_h;
	d->crop_width = width;
	d->crop_height = height;
	d->bit_depth = v->format == 'x420' ? 10 : 8;
	const bool ten = d->bit_depth == 10;
	movie_layout(d, v, width, height);
	d->raw_size = d->row * d->lines + d->row * (coded_h / 2u);
	d->next_media_iova = HFI_IOVA + HFI_DMA_SIZE;
	d->next_pixel_iova = DEC_PIXEL_IOVA;
	if (!dec_boot_core() ||
	    !hfi_u32_command(p, 0, HFI_CMD_OPEN, HFI_HOST_REPLY, HFI_PORT_NONE,
	    HFI_PAYLOAD_U32, d->hfi, 0) || !dec_wait_cmd(d, HFI_CMD_OPEN, 1000)) {
		return false;
	}
	d->session_open = true;
	const unsigned size = coded_w << 16 | coded_h;
	const unsigned stride = (ten ? d->row / 2u : d->row) << 16;    /* (in samples) */
	const struct { unsigned key, port, type, value, extra; } controls[] = {
		{ HFI_PROP_CODEC, HFI_PORT_NONE, HFI_PAYLOAD_ENUM, HFI_ENCODE_HEVC, 0 },
		{ HFI_PROP_SECURE, HFI_PORT_NONE, HFI_PAYLOAD_U32, 0, 0 },
		{ HFI_PROP_COLOR, HFI_PORT_RAW, HFI_PAYLOAD_ENUM, ten ? HFI_COLOR_P010 : HFI_COLOR_NV12, 0 },
		/* The picture's own size: told the coded one, it squeezed the padding rows into the picture too (1088 to 1080). */
		{ HFI_PROP_RAW, HFI_PORT_RAW, HFI_PAYLOAD_PACK32, width << 16 | height, 0 },
		{ HFI_PROP_STRIDE, HFI_PORT_RAW, HFI_PAYLOAD_U64, stride | d->lines, stride | (d->lines / 2) },
		/* HFI rejects a coded height not aligned to 16 (e.g. 1080) and retains its 720p default.
		 * Code full macroblocks and crop any padding rows in the SPS. */
		{ HFI_PROP_BITSTREAM, HFI_PORT_BITSTREAM, HFI_PAYLOAD_PACK32, size, 0 },
		{ HFI_PROP_CROP, HFI_PORT_BITSTREAM, HFI_PAYLOAD_PACK64, 0, (coded_w - width) << 16 | (coded_h - height) },
		{ HFI_PROP_STAGE, HFI_PORT_NONE, HFI_PAYLOAD_U32, 2, 0 },
		{ HFI_PROP_PIPE, HFI_PORT_NONE, HFI_PAYLOAD_U32, 4, 0 },
		{ HFI_PROP_PROFILE, HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, ten ? 2 : 0, 0 },    /* (Main 10, Main) */
		{ HFI_PROP_FRAME_RATE, HFI_PORT_BITSTREAM, HFI_PAYLOAD_Q16, fps << 16, 0 },
		{ HFI_PROP_GOP, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, fps - 1u, 0 },     /* (a whole frame, then so many of changes) */
		{ HFI_PROP_B_FRAMES, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 0, 0 },
		{ HFI_PROP_LAYER_TYPE, HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 1, 0 },
		{ HFI_PROP_LAYER_COUNT, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, 1, 0 },
		{ HFI_PROP_RC, HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 0, 0 },
		{ HFI_PROP_BITRATE, HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, bitrate, 0 },
		{ HFI_PROP_BLUR, HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 0, 0 },
		{ HFI_PROP_SEQ_HEADER, HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 2, 0 },
	};
	for (unsigned i = 0; i < sizeof(controls) / sizeof(*controls); i++) {
		if (!hfi_u32_command(p, d->hfi, controls[i].key, 0, controls[i].port,
		    controls[i].type, controls[i].value, controls[i].extra)) {
			return false;
		}
	}
	if (color_info && !hfi_u32_command(p, d->hfi, HFI_PROP_SIGNAL_COLOR, 0,
	    HFI_PORT_RAW, HFI_PAYLOAD_PACK32, color_info, 0)) {
		return false;
	}
	d->raw_count = 1 + HAKIOS_IRIS_MOVIE_DEPTH;     /* (the rest for frames that must be copied, made when one comes) */
	d->dpb_count = 2;
	const unsigned stream = MIN(round_page(coded_w * coded_h * 3u / 2u), HAKIOS_IRIS_MOVIE_MAX);
	/* (the pictures it keeps for itself are a third larger of ten bits, and what goes between its halves by a quarter) */
	const unsigned kept = ten ? (is_4k ? 25165824u : 6291456u) : is_4k ? 16777216u : 4194304u;
	const unsigned bins = is_4k ? 92274688u : 21612032u;
	const struct { struct iris_dma_buf *buf; unsigned type, index, bytes; bool pixel; } buffers[] = {
		{ &d->bs[0], 0, 0, stream, false },
		{ &d->bs[1], 0, 0, stream, false },
		{ &d->bs[2], 0, 0, stream, false },
		{ &d->bs[3], 0, 0, stream, false },
		{ &d->bs[4], 0, 0, stream, false },
		{ &d->raw[0], HFI_BUF_VPSS, 0, kept, true },
		/* SM8450 firmware reports 21612032 bytes for 1920x1088 Main; scale 4x for UHD. */
		{ &d->bin, HFI_BUF_BIN, 0, ten ? (bins / 4u * 5u + 4095u) & ~4095u : bins, false },
		{ &d->comv, HFI_BUF_COMV, 0, is_4k ? 4194304u : 1048576u, false },
		{ &d->non_comv, HFI_BUF_NON_COMV, 0, is_4k ? 4194304u : 1048576u, false },
		{ &d->line, HFI_BUF_LINE, 0, is_4k ? 8388608u : 2097152u, false },
		{ &d->dpb[0], HFI_BUF_DPB, 0, kept, true },
		{ &d->dpb[1], HFI_BUF_DPB, 1, kept, true },
	};
	if (!dec_queue_buffer(d, HFI_BUF_ARP, 0, HFI_PORT_NONE, IRIS_ARP_IOVA, IRIS_ARP_SIZE, 0)) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(buffers) / sizeof(*buffers); i++) {
		bool pixel = buffers[i].pixel;
		struct iris_dma_buf *buf = buffers[i].buf;
		if (!dec_alloc_buf(pixel ? p->pixels : p->smmu, pixel ? &d->next_pixel_iova : &d->next_media_iova,
		    pixel ? DEC_PIXEL_IOVA + DEC_PIXEL_WINDOW : HFI_IOVA + DEC_MEDIA_WINDOW, buffers[i].bytes, buf)) {
			return false;
		}
		if (buffers[i].type && !dec_queue_buffer(d, buffers[i].type, buffers[i].index,
		    buffers[i].type == HFI_BUF_VPSS ? HFI_PORT_RAW : HFI_PORT_BITSTREAM, buf->iova, buf->size, 0)) {
			return false;
		}
		if (buffers[i].type == HFI_BUF_VPSS) {
			d->raw_started = movie_start(d, HFI_PORT_RAW);
			if (!d->raw_started) {
				return false;
			}
		}
	}
	d->bs_started = hfi_u32_command(p, d->hfi, HFI_PROP_QUALITY, 0,
	    HFI_PORT_BITSTREAM, HFI_PAYLOAD_ENUM, 1, 0) && movie_start(d, HFI_PORT_BITSTREAM);
	for (unsigned b = 0; d->bs_started && b < MOVIE_STREAMS; b++) {
		if (!dec_queue_buffer(d, HFI_BUF_BITSTREAM, b, HFI_PORT_BITSTREAM, d->bs[b].iova, d->bs[b].asked, 0)) {
			return false;
		}
		d->bs_busy[b] = true;
	}
	/* (the surfaces' places in the encoder's address space, the session's own from here on) */
	unsigned unused;
	d->map_window = (uint32_t)round_page(d->raw_size) + PAGE_SIZE;
	d->map_iova = dec_take(p->pixels, DEC_PIXEL_IOVA, DEC_PIXEL_IOVA + DEC_PIXEL_WINDOW, MOVIE_MAPS * d->map_window, &unused);
	if (!d->map_iova) {
		iris_log("iris_movie: no room for the surfaces\n");
		return false;
	}
	if (d->bs_started) {
		iris_log("iris_movie: session %u opened (%ux%u coded %ux%u @ %u fps, %u Mbps, %u bits; surface rows %u/%u, chroma %#lx after "
		    "the luma at %#lx: read as rows of %u, chroma after %u)\n",
		    d->id, width, height, coded_w, coded_h, fps, bitrate / 1000000u, d->bit_depth, v->plane[0].stride, v->plane[1].stride,
		    (unsigned long)(v->plane[1].at - v->plane[0].at), (unsigned long)((uintptr_t)v->plane[0].at & PAGE_MASK),
		    d->row, d->lines);
	}
	return d->bs_started;
}

/* The encoder's address space from *AT to END: the blank memory, over and over. */
static bool
movie_map_blank(struct iris_dec_session *d, uint32_t *at, uint32_t end)
{
	while (*at < end) {
		uint32_t part = MIN(end - *at, d->blank.size);
		if (hakios_smmu_map_kva(d->core->pixels, *at, d->blank.kva, part, HAKIOS_SMMU_READ)) {
			return false;
		}
		*at += part;
	}
	return true;
}

/* A surface out of the encoder's address space, and let go. */
static bool
movie_unmap(struct iris_dec_session *d, struct movie_map *m)
{
	if (hakios_smmu_unmap(d->core->pixels, m->iova, m->bytes)) {
		return false;
	}
	hakios_surface_drop(m->surface);
	if (m->chroma) {
		kmem_free(kernel_map, m->chroma, m->chroma_bytes);
	}
	memset(m, 0, sizeof(*m));
	return true;
}

/* The surfaces kept mapped that nobody else has any more: their pool made them for a while only, and a dozen of them held
 * here for the session were 180 MB. */
static void
movie_let_go(struct iris_dec_session *d)
{
	for (unsigned i = 0; i < MOVIE_MAPS; i++) {
		struct movie_map *m = &d->maps[i];
		if (m->surface && !m->coding && hakios_surface_alone(m->surface)) {
			(void)movie_unmap(d, m);
		}
	}
}

/* SURFACE's memory in the encoder's address space, laid out as the session's input: the luma's pages, blank ones to where
 * the chroma's begin, those, and blank ones to the end of what the encoder may read. A chroma that begins elsewhere in its
 * page than the encoder will look (1080 rows of 1920) gets memory of its own there, filled for every frame. Takes over the
 * hold on SURFACE when it gives a place; NULL when it cannot be read where it lies: the planes are entered each by itself,
 * and where fewer rows lie between them than take up a page (1920 of 1080, none) they would share one. */
static struct movie_map *
movie_map_surface(struct iris_dec_session *d, void *surface, uint32_t sid, const struct hakios_surface_view *v)
{
	struct movie_map *m = NULL;
	if (!movie_direct(v, d->row) || d->row * (d->lines - d->crop_height) < 4096u) {
		return NULL;
	}
	for (unsigned i = 0; i < MOVIE_MAPS; i++) {
		struct movie_map *at = &d->maps[i];
		if (at->surface == surface) {
			hakios_surface_drop(surface);           /* (held once already) */
			return at;
		}
		if (!at->coding && (!m || (m->surface && (!at->surface || at->used < m->used)))) {
			m = at;
		}
	}
	if (!m) {
		return NULL;
	}
	if (!d->blank.kva) {
		vm_offset_t kva = 0;
		if (kmem_alloc(kernel_map, &kva, 65536, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return NULL;
		}
		memset((void *)kva, 0x80, 65536);
		hfi_sync((void *)kva, 65536);
		d->blank.kva = kva;
		d->blank.size = 65536;
	}
	if (m->surface && !movie_unmap(d, m)) {
		return NULL;
	}
	const uint32_t iova = d->map_iova + (uint32_t)(m - d->maps) * d->map_window;
	const vm_offset_t y = (vm_offset_t)v->plane[0].at;
	const uint32_t start = (uint32_t)(y & 4095u), uv_start = (start + d->row * d->lines) & 4095u;
	vm_offset_t uv = (vm_offset_t)v->plane[1].at;
	if (v->plane[1].stride != d->row || (uv & 4095u) != uv_start) {
		const uint32_t bytes = (uint32_t)round_page(uv_start + d->row * (d->crop_height / 2u));
		if (kmem_alloc(kernel_map, &m->chroma, bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
		    KERN_SUCCESS) {
			m->chroma = 0;
			return NULL;
		}
		m->chroma_bytes = bytes;
		uv = m->chroma + uv_start;
	}
	const vm_offset_t uv_page = uv & ~(vm_offset_t)4095u;
	const uint32_t luma = (start + d->row * d->crop_height + 4095u) & ~4095u;
	const uint32_t chroma = (uint32_t)((uv + d->row * (d->crop_height / 2u) - uv_page + 4095u) & ~(vm_offset_t)4095u);
	const uint32_t uv_iova = iova + ((start + d->row * d->lines) & ~4095u);
	uint32_t at = iova;
	bool ok = !hakios_smmu_map_kva(d->core->pixels, at, y - start, luma, HAKIOS_SMMU_READ);
	if (ok) {
		at += luma;
		ok = movie_map_blank(d, &at, uv_iova) &&
		    !hakios_smmu_map_kva(d->core->pixels, at, uv_page, chroma, HAKIOS_SMMU_READ);
	}
	if (ok) {
		at += chroma;
		ok = movie_map_blank(d, &at, iova + d->map_window);
	}
	if (!ok) {
		if (at > iova) {
			(void)hakios_smmu_unmap(d->core->pixels, iova, at - iova);
		}
		if (m->chroma) {
			kmem_free(kernel_map, m->chroma, m->chroma_bytes);
			m->chroma = 0;
		}
		iris_log("iris_movie: surface %u could not be mapped for the encoder\n", sid);
		return NULL;
	}
	m->surface = surface;
	m->y = v->plane[0].at;
	m->uv = v->plane[1].at;
	m->sid = sid;
	m->iova = iova;
	m->start = start;
	m->bytes = d->map_window;
	return m;
}

/* What the processors wrote of BYTES at FROM, out to memory; the lines stay. */
static void
movie_clean(const uint8_t *from, uint32_t bytes)
{
	for (uintptr_t line = (uintptr_t)from & ~(uintptr_t)63; line < (uintptr_t)from + bytes; line += 64) {
		__asm__ volatile ("dc cvac, %0" :: "r" (line) : "memory");
	}
}

/* V's picture into the copy buffer of PLACE, the rows to code past its last repeated. */
static bool
movie_copy(struct iris_dec_session *d, const struct hakios_surface_view *v, struct iris_dma_buf *to)
{
	if (!to->kva && !dec_alloc_buf(d->core->pixels, &d->next_pixel_iova, DEC_PIXEL_IOVA + DEC_PIXEL_WINDOW,
	    d->raw_size, to)) {
		return false;
	}
	for (unsigned plane = 0; plane < 2; plane++) {
		uint8_t *dst = (uint8_t *)to->kva + (plane ? d->row * d->lines : 0);
		const unsigned rows = d->crop_height >> plane;
		for (unsigned y = 0; y < (d->height >> plane); y++) {
			memcpy(dst + (size_t)y * d->row, v->plane[plane].at + (size_t)MIN(y, rows - 1) * v->plane[plane].stride,
			    d->crop_width * (d->bit_depth == 10 ? 2u : 1u));
		}
	}
	hfi_sync((void *)to->kva, d->raw_size);
	return true;
}

/* of the last frames, up to a hundred (iris_lock's) */
static struct {
	uint64_t in_abs, coded_abs, longest_abs;
	unsigned frames, copied, chroma, together;
} movie_cost;

static int
movie_failed(struct iris_dec_session *d, const char *what)
{
	iris_log("iris_movie: session %u failed: %s (%u frames in, %u out)\n", d->id, what, d->in, d->out);
	if (dec_core_up && d->core->queues && d->session_open) {
		log_firmware_debug(d->core);
	}
	d->error = true;
	dec_close_locked(d);
	return EIO;
}

/* PID's movie session ID. */
static struct iris_dec_session *
movie_find(uint32_t id, pid_t pid)
{
	struct iris_dec_session *d = dec_find(id);

	return d && d->codec == HFI_ENCODE_HEVC && d->owner_pid == pid ? d : NULL;
}

static int
movie_in_locked(struct hakios_iris_movie_in *r, void **surface, const struct hakios_surface_view *v, pid_t pid)
{
	struct iris_dec_session *d;
	const uint32_t w = r->width, h = r->height, bytes = v->format == 'x420' ? 2u : 1u;
	if (w < 320u || w > 4096u || (w & 1u) || h < 240u || h > 2160u || (h & 1u) || r->fps > 240u ||
	    (uint64_t)w * h * r->fps > 3840ull * 2160ull * 60ull || (r->color_info >> 30) ||
	    (v->format != '420v' && v->format != '420f' && v->format != 'x420') || v->planes != 2 ||
	    v->plane[0].stride < w * bytes || v->plane[1].stride < w * bytes || v->plane[0].rows < h || v->plane[1].rows < h / 2) {
		return EINVAL;
	}
	if (!r->session_id) {
		dec_reap();
		if (iris_result == -2 || !parse_firmware()) {
			return EIO;
		}
		d = dec_new(pid);
		if (!d) {
			return EBUSY;
		}
		if (!movie_init(d, v, w, h, r->fps, r->bitrate, r->color_info)) {
			return movie_failed(d, "not opened");
		}
		r->session_id = d->id;
		memset(&movie_cost, 0, sizeof(movie_cost));
	} else if (!(d = movie_find(r->session_id, pid)) || w != d->crop_width || h != d->crop_height ||
	    d->bit_depth != (bytes == 2 ? 10u : 8u)) {
		return EINVAL;
	}
	if (d->error) {
		return movie_failed(d, "the firmware's answer");
	}
	if (d->in - d->out >= HAKIOS_IRIS_MOVIE_DEPTH) {
		return EAGAIN;
	}
	if (r->key && d->in != 0 && !hfi_u32_command(d->core, d->hfi, HFI_PROP_KEY_FRAME, 0, HFI_PORT_BITSTREAM,
	    HFI_PAYLOAD_ENUM, 1, 0)) {
		return movie_failed(d, "a whole frame not asked for");
	}
	const uint64_t began = mach_absolute_time();
	const unsigned place = d->in % HAKIOS_IRIS_MOVIE_DEPTH;
	struct movie_frame *f = &d->frames[place];
	struct movie_map *m = movie_map_surface(d, *surface, r->surface, v);
	uint32_t iova;
	if (m) {
		*surface = NULL;
		movie_clean(m->y, d->row * h);
		if (m->chroma) {
			uint8_t *to = (uint8_t *)m->chroma + ((m->start + d->row * d->lines) & 4095u);
			for (unsigned y = 0; y < h / 2u; y++) {
				memcpy(to + (size_t)y * d->row, m->uv + (size_t)y * v->plane[1].stride, w * bytes);
			}
			movie_clean(to, d->row * (h / 2u));
		} else {
			movie_clean(m->uv, d->row * (h / 2u));
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		m->used = began;
		m->coding++;
		iova = m->iova + m->start;
	} else {
		if (!movie_copy(d, v, &d->raw[1 + place])) {
			return movie_failed(d, "no memory for a copy");
		}
		iova = d->raw[1 + place].iova;
	}
	r->copied = !m ? HAKIOS_IRIS_MOVIE_COPIED : m->chroma ? HAKIOS_IRIS_MOVIE_COPIED_CHROMA : 0;
	f->map = m;
	f->tag = r->tag;
	f->coded = false;
	f->since = mach_absolute_time();
	d->in++;
	movie_cost.in_abs += f->since - began;
	movie_cost.copied += !m;
	movie_cost.chroma += m && m->chroma;
	movie_cost.together += d->in - d->out;
	f->timestamp = (uint64_t)d->in * 1000000000ull / d->fps;
	const struct hfi_buffer picture = {
		.type = HFI_BUF_RAW, .index = place, .address = iova, .buffer_size = d->raw_size, .data_size = d->raw_size,
		.timestamp = f->timestamp,
	};
	if (!hfi_command(d->core, d->hfi, HFI_CMD_BUFFER, 1, HFI_PORT_RAW, HFI_PAYLOAD_STRUCT, &picture, sizeof(picture))) {
		return movie_failed(d, "a frame not queued");
	}
	return 0;
}

/* Whether STREAM has units and none of a picture. */
static bool
movie_only_headers(const uint8_t *stream, uint32_t bytes)
{
	bool any = false;

	for (uint32_t i = 0; i + 3 < bytes; i++) {
		if (stream[i] == 0 && stream[i + 1] == 0 && stream[i + 2] == 1) {
			if ((stream[i + 3] >> 1 & 63u) < 32u) {
				return false;
			}
			any = true;
			i += 3;
		}
	}
	return any;
}

/* A stream the firmware gives back, to the frame it is of, by its time. */
static const char *
movie_answer(struct iris_dec_session *d, const struct hfi_buffer *out)
{
	const struct iris_dma_buf *bs = &d->bs[MIN(out->index, MOVIE_STREAMS - 1)];
	struct movie_frame *f = NULL;

	for (uint32_t i = d->out; i != d->in; i++) {
		struct movie_frame *g = &d->frames[i % HAKIOS_IRIS_MOVIE_DEPTH];
		if (!g->coded && g->timestamp == out->timestamp) {
			f = g;
			if (i != d->out && !d->frames[d->out % HAKIOS_IRIS_MOVIE_DEPTH].coded) {
				iris_log("iris_movie: frame %u's stream is here before frame %u's\n", i, d->out);
			}
			break;
		}
	}
	if (!f || out->index >= MOVIE_STREAMS || !d->bs_busy[out->index] || out->type != HFI_BUF_BITSTREAM ||
	    out->address != bs->iova || out->address_offset || out->data_offset > bs->size ||
	    out->data_size > bs->size - out->data_offset || out->data_size < 5) {
		iris_log("iris_movie: stream buffer %u type %u of %llu ns, address %#llx offset %u size %u flags %#x\n",
		    out->index, out->type, out->timestamp, out->address, out->data_offset, out->data_size, out->flags);
		return "an unexpected stream buffer";
	}
	/*
	 * The parameter sets are asked for in one buffer with the first picture (HFI_PROP_SEQ_HEADER 2), and now and
	 * then the firmware gives them one of their own, of the picture's time. Taken for the picture, they left the movie
	 * to the software encoder, and a Live Photo's took so long that CMCapture's watchdog ended the camera.
	 */
	if (out->data_size <= sizeof(d->headers)) {
		const uint8_t *bytes = (const uint8_t *)(bs->kva + out->data_offset);
		hfi_sync(bytes, out->data_size);
		if (movie_only_headers(bytes, out->data_size)) {
			memcpy(d->headers, bytes, out->data_size);
			d->header_bytes = out->data_size;
			iris_log("iris_movie: session %u: the headers came by themselves, %u bytes\n", d->id, out->data_size);
			return dec_queue_buffer(d, HFI_BUF_BITSTREAM, out->index, HFI_PORT_BITSTREAM, bs->iova, bs->asked, 0) ? NULL :
			    "the headers' buffer not given back";
		}
	}
	d->bs_busy[out->index] = false;
	f->stream = out->index;
	f->offset = out->data_offset;
	f->bytes = out->data_size;
	f->took = mach_absolute_time() - f->since;
	f->coded = true;
	return NULL;
}

/* The oldest frame's stream, once it is there; -1 while it is not. */
static int
movie_out_locked(struct hakios_iris_movie_out *r, pid_t pid)
{
	struct iris_dec_session *d = movie_find(r->session_id, pid);
	if (!r->output || !r->capacity || r->output > UINT64_MAX - r->capacity || !d) {
		return EINVAL;
	}
	if (d->in == d->out) {
		return ENOENT;
	}
	const unsigned place = d->out % HAKIOS_IRIS_MOVIE_DEPTH;
	struct movie_frame *f = &d->frames[place];
	while (!f->coded) {
		int result = d->error ? -1 : dec_poll_msg(d, 0, 0);
		if (result < 0) {
			return movie_failed(d, "the firmware's answer");
		}
		if (result == 0) {
			uint64_t ns;
			absolutetime_to_nanoseconds(mach_absolute_time() - f->since, &ns);
			return ns > 3 * NSEC_PER_SEC ? movie_failed(d, "a frame not coded in 3 s") : -1;
		}
	}
	const uint32_t headers = d->header_bytes;
	if (f->bytes > r->capacity || headers > r->capacity - f->bytes) {
		return movie_failed(d, "a stream larger than its reader's room");
	}
	const struct iris_dma_buf *bs = &d->bs[f->stream];
	const uint64_t took = f->took;
	uint64_t ns;
	absolutetime_to_nanoseconds(took, &ns);
	r->tag = f->tag;
	r->elapsed_us = (uint32_t)(ns / 1000);
	r->bytes = headers + f->bytes;
	if (f->map) {
		f->map->coding--;
		f->map = NULL;
	}
	movie_cost.coded_abs += took;
	movie_cost.longest_abs = MAX(movie_cost.longest_abs, took);
	if (++movie_cost.frames == 100) {
		uint64_t in_ns, coded_ns, longest_ns;
		absolutetime_to_nanoseconds(movie_cost.in_abs / 100, &in_ns);
		absolutetime_to_nanoseconds(movie_cost.coded_abs / 100, &coded_ns);
		absolutetime_to_nanoseconds(movie_cost.longest_abs, &longest_ns);
		iris_log("iris_movie: %ux%u, 100 frames: %llu us handing one over (%u copied, %u their chroma), coded %llu us later (longest %llu), "
		    "%u.%02u at a time\n", d->crop_width, d->crop_height, in_ns / 1000, movie_cost.copied, movie_cost.chroma,
		    coded_ns / 1000, longest_ns / 1000, movie_cost.together / 100, movie_cost.together % 100);
		memset(&movie_cost, 0, sizeof(movie_cost));
	}
	void *bytes = (void *)(bs->kva + f->offset);
	hfi_sync(bytes, f->bytes);
	int error = headers ? copyout(d->headers, r->output, headers) : 0;
	if (!error) {
		error = copyout(bytes, r->output + headers, f->bytes);
	}
	d->header_bytes = 0;
	d->out++;
	if (!dec_queue_buffer(d, HFI_BUF_BITSTREAM, f->stream, HFI_PORT_BITSTREAM, bs->iova, bs->asked, 0)) {
		return movie_failed(d, "a stream buffer not given back");
	}
	d->bs_busy[f->stream] = true;
	movie_let_go(d);
	return error;
}

/* ---- Decoding into the caller's surfaces, several frames at a time ---- */

/* PID's decoding session ID, one of those. */
static struct iris_dec_session *
dec_surfaces_find(uint32_t id, pid_t pid)
{
	struct iris_dec_session *d = dec_find(id);

	return d && d->codec != HFI_ENCODE_HEVC && (d->flags & HAKIOS_IRIS_DEC_SURFACES) && d->owner_pid == pid ? d : NULL;
}

/* Whether V's samples are the stream's. */
static bool
dec_same_samples(const struct iris_dec_session *d, const struct hakios_surface_view *v)
{
	return d->bit_depth == 10 ? v->format == 'x420' || v->format == 'xf20' : v->format == '420v' || v->format == '420f';
}

/* The rows between the planes of O's surface when they lie as the decoder writes a frame, 0 when they do not. */
static uint32_t
dec_direct_lines(const struct iris_dec_session *d, const struct dec_offer *o)
{
	const struct hakios_surface_view *v = &o->view;
	const uint32_t bytes = d->bit_depth == 10 ? 2u : 1u, stride = v->plane[0].stride;
	const uint64_t apart = (uint64_t)(v->plane[1].at - v->plane[0].at);

	if (d->crop_left || d->crop_top || v->plane[1].at <= v->plane[0].at || stride != v->plane[1].stride ||
	    (stride & (bytes * 128u - 1u)) || stride < d->width * bytes || stride > HAKIOS_IRIS_MAX_STRIDE ||
	    ((uintptr_t)v->plane[0].at & 255u) || apart % stride || apart / stride > 2u * HAKIOS_IRIS_DEC_MAX_DIM) {
		return 0;
	}
	const uint32_t lines = (uint32_t)(apart / stride);
	const uint64_t size = iris_align(stride * lines + stride * (lines / 2u), 4096u);
	return lines >= iris_align(d->height, 32u) && !(lines & 31u) && size <= hakios_surface_room(o->surface, v->plane[0].at) ?
	    lines : 0;
}

/* The output's layout is the first surface's where the decoder can write it, and there is room for the surfaces in the
 * decoder's address space. */
static bool
dec_offers_layout(struct iris_dec_session *d)
{
	for (unsigned i = 0; i < DEC_OFFERS; i++) {
		const struct dec_offer *o = &d->offers[i];
		const uint32_t lines = o->surface ? dec_direct_lines(d, o) : 0;
		if (lines) {
			d->stride_y = d->stride_uv = o->view.plane[0].stride;
			d->scanlines_y = lines;
			d->scanlines_uv = lines / 2u;
			d->raw_size = iris_align(d->stride_y * lines + d->stride_uv * d->scanlines_uv, 4096u);
			break;
		}
	}
	unsigned unused;
	d->map_window = (uint32_t)round_page(d->raw_size) + PAGE_SIZE;
	d->map_iova = dec_take(d->core->pixels, DEC_PIXEL_IOVA, DEC_PIXEL_IOVA + DEC_PIXEL_WINDOW, MOVIE_MAPS * d->map_window,
	    &unused);
	if (!d->map_iova) {
		iris_log("iris_dec: no room for the surfaces\n");
	}
	return d->map_iova != 0;
}

/* O's surface where the decoder writes it, entered once and kept for the next time it comes round. NULL: to be copied. */
static struct movie_map *
dec_map_surface(struct iris_dec_session *d, const struct dec_offer *o)
{
	struct movie_map *m = NULL;
	if (o->view.plane[0].stride != d->stride_y || dec_direct_lines(d, o) != d->scanlines_y) {
		return NULL;
	}
	for (unsigned i = 0; i < MOVIE_MAPS; i++) {
		struct movie_map *at = &d->maps[i];
		if (at->surface == o->surface) {
			if (at->coding) {
				return NULL;
			}
			hakios_surface_drop(o->surface);        /* (held once already) */
			return at;
		}
		if (!at->coding && (!m || (m->surface && (!at->surface || at->used < m->used)))) {
			m = at;
		}
	}
	if (!m || (m->surface && !movie_unmap(d, m))) {
		return NULL;
	}
	const vm_offset_t y = (vm_offset_t)o->view.plane[0].at;
	const uint32_t start = (uint32_t)(y & 4095u), iova = d->map_iova + (uint32_t)(m - d->maps) * d->map_window;
	const uint32_t bytes = (start + d->raw_size + 4095u) & ~4095u;
	if (hakios_smmu_map_kva(d->core->pixels, iova, y - start, bytes, HAKIOS_SMMU_READ | HAKIOS_SMMU_WRITE)) {
		iris_log("iris_dec: surface %u could not be mapped for the decoder\n", o->sid);
		return NULL;
	}
	m->surface = o->surface;
	m->sid = o->sid;
	m->iova = iova;
	m->start = start;
	m->bytes = bytes;
	return m;
}

/* The surfaces that wait, to the firmware. */
static bool
dec_offers_queue(struct iris_dec_session *d)
{
	for (unsigned i = 0; i < DEC_OFFERS; i++) {
		struct dec_offer *o = &d->offers[i];
		uint32_t iova;
		if (!o->surface || o->queued) {
			continue;
		}
		if (!dec_same_samples(d, &o->view)) {
			iris_log("iris_dec: session %u: a surface of format %#x for %u bits\n", d->id, o->view.format, d->bit_depth);
			return false;
		}
		o->map = dec_map_surface(d, o);
		if (o->map) {
			hakios_surface_device_takes(o->surface);
			o->map->coding = 1;
			o->map->used = mach_absolute_time();
			o->number = (uint32_t)(o->map - d->maps);
			iova = o->map->iova + o->map->start;
		} else {
			struct iris_dma_buf *to = &d->raw[i];
			if (!to->kva && !dec_alloc_buf(d->core->pixels, &d->next_pixel_iova, DEC_PIXEL_IOVA + DEC_PIXEL_WINDOW,
			    d->raw_size, to)) {
				return false;
			}
			o->number = MOVIE_MAPS + i;
			iova = to->iova;
		}
		o->queued = true;
		if (!dec_queue_buffer(d, HFI_BUF_RAW, o->number, HFI_PORT_RAW, iova, d->raw_size, 0)) {
			return false;
		}
	}
	return true;
}

static struct dec_offer *
dec_offer_of(struct iris_dec_session *d, uint32_t number)
{
	for (unsigned i = 0; i < DEC_OFFERS; i++) {
		if (d->offers[i].surface && d->offers[i].queued && d->offers[i].number == number) {
			return &d->offers[i];
		}
	}
	return NULL;
}

/* A surface that came back with nothing in it, for the next frame. */
static bool
dec_offer_again(struct iris_dec_session *d, uint32_t number)
{
	const struct dec_offer *o = dec_offer_of(d, number);

	return o && dec_queue_buffer(d, HFI_BUF_RAW, number, HFI_PORT_RAW, o->map ? o->map->iova + o->map->start :
	    d->raw[number - MOVIE_MAPS].iova, d->raw_size, 0);
}

/* The frame at FROM, in the output's layout, into V's planes by the processors. */
static void
dec_copy(const struct iris_dec_session *d, const uint8_t *from, const struct hakios_surface_view *v)
{
	const unsigned ten = d->bit_depth == 10;

	hfi_sync(from, d->raw_size);
	for (unsigned plane = 0; plane < 2; plane++) {
		const uint32_t stride = plane ? d->stride_uv : d->stride_y;
		const uint8_t *src = from + (plane ? (size_t)d->stride_y * d->scanlines_y : 0) +
		    (size_t)(d->crop_top >> plane) * stride + ((d->crop_left & (plane ? ~1u : ~0u)) << ten);
		uint8_t *to = (uint8_t *)(uintptr_t)v->plane[plane].at;
		const uint32_t bytes = MIN(d->crop_width << ten, MIN(v->plane[plane].stride, stride));
		const uint32_t rows = MIN((d->crop_height + plane) >> plane, v->plane[plane].rows);
		for (uint32_t y = 0; y < rows; y++) {
			memcpy(to + (size_t)y * v->plane[plane].stride, src + (size_t)y * stride, bytes);
		}
		hfi_sync(to, v->plane[plane].stride * rows);
	}
}

/* An access unit and a surface, those there are. *SURFACE is NULL once it is the session's. */
static int
dec_in_locked(const struct hakios_iris_dec_in *r, void **surface, const struct hakios_surface_view *v, pid_t pid)
{
	struct iris_dec_session *d = dec_surfaces_find(r->session_id, pid);
	if (!d || r->reserved || r->input_size > HAKIOS_IRIS_DEC_MAX_INPUT || (r->input_size && !r->input)) {
		return EINVAL;
	}
	if (d->error) {
		return EIO;
	}
	if (*surface) {
		struct dec_offer *o = NULL;
		if (v->planes != 2) {
			return EINVAL;
		}
		for (unsigned i = 0; i < DEC_OFFERS && !o; i++) {
			o = d->offers[i].surface ? NULL : &d->offers[i];
		}
		if (!o) {
			return EAGAIN;
		}
		memset(o, 0, sizeof(*o));
		o->surface = *surface;
		o->view = *v;
		o->sid = r->surface;
		*surface = NULL;
		if (d->raw_started && !dec_offers_queue(d)) {
			d->error = true;
			return EIO;
		}
	}
	if (!r->input_size) {
		return 0;
	}
	int slot = -1;
	for (unsigned wait = 0; wait < 4000; wait++) {
		for (unsigned i = 0; i < DEC_BS_SLOTS && slot < 0; i++) {
			slot = d->bs_busy[i] ? -1 : (int)i;
		}
		if (slot >= 0) {
			break;
		}
		/* (OUT's thread reads the answers as well, and what the firmware asks for is seen to there or here) */
		const int got = dec_poll_msg(d, 0, 0);
		if (got < 0 || (d->ipsc_pending && !dec_handle_ipsc(d)) ||
		    (got == 0 && !dec_pause(d, r->session_id, 250))) {
			return EIO;
		}
	}
	if (slot < 0 || r->input_size > d->bs[slot].size) {
		return slot < 0 ? ETIMEDOUT : EMSGSIZE;
	}
	if (copyin(r->input, (void *)d->bs[slot].kva, r->input_size) != 0) {
		return EFAULT;
	}
	hfi_sync((void *)d->bs[slot].kva, r->input_size);
	d->bs_busy[slot] = true;
	const struct hfi_buffer unit = {
		.type = HFI_BUF_BITSTREAM, .index = (uint32_t)slot, .address = d->bs[slot].iova, .buffer_size = d->bs[slot].size,
		.data_size = r->input_size, .timestamp = r->timestamp,
	};
	return hfi_command(d->core, d->hfi, HFI_CMD_BUFFER, 1, HFI_PORT_BITSTREAM, HFI_PAYLOAD_STRUCT, &unit, sizeof(unit)) ? 0 : EIO;
}

/* The next frame, once it is there; -1 while it is not. */
static int
dec_out_locked(struct hakios_iris_dec_out *r, pid_t pid)
{
	struct iris_dec_session *d = dec_surfaces_find(r->session_id, pid);
	if (!d) {
		return EINVAL;
	}
	while (d->ready_head == d->ready_tail) {
		const int got = d->error ? -1 : dec_poll_msg(d, 0, 0);
		if (got < 0 || (d->ipsc_pending && !dec_handle_ipsc(d))) {
			log_firmware_debug(d->core);
			d->error = true;
			return EIO;
		}
		if (d->opsc_pending) {
			d->opsc_pending = false;
			(void)hfi_u32_command(d->core, d->hfi, HFI_CMD_RESUME, HFI_HOST_REPLY, HFI_PORT_RAW, HFI_PAYLOAD_NONE, 0, 0);
		}
		if (got == 0 && d->ready_head == d->ready_tail) {
			return -1;
		}
	}
	const struct hfi_buffer frame = d->ready[d->ready_head];
	d->ready_head = (d->ready_head + 1u) % DEC_READY_RING;
	struct dec_offer *o = dec_offer_of(d, frame.index);
	if (!o) {
		iris_log("iris_dec: session %u: a frame in buffer %u, which it was not given\n", d->id, frame.index);
		d->error = true;
		return EIO;
	}
	r->copied = !o->map;
	if (o->map) {
		o->map->coding = 0;
	} else {
		dec_copy(d, (const uint8_t *)d->raw[frame.index - MOVIE_MAPS].kva, &o->view);
	}
	hakios_surface_device_wrote(o->surface);
	if (!o->map) {
		hakios_surface_drop(o->surface);
	}
	r->timestamp = frame.timestamp;
	r->surface = o->sid;
	r->width = d->crop_width;
	r->height = d->crop_height;
	d->given++;
	d->copied += r->copied;
	memset(o, 0, sizeof(*o));
	movie_let_go(d);
	return 0;
}

static int
dec_surfaces_ioctl(u_long cmd, void *data, pid_t pid)
{
	int error;
	if (cmd == HAKIOS_IRIS_DEC_IN) {
		const struct hakios_iris_dec_in *r = data;
		struct hakios_surface_view view;
		void *surface = r->surface ? hakios_surface_hold(r->surface, &view) : NULL;
		if (r->surface && !surface) {
			return EINVAL;
		}
		lck_mtx_lock(&iris_lock);
		error = dec_in_locked(r, &surface, &view, pid);
		lck_mtx_unlock(&iris_lock);
		if (surface) {
			hakios_surface_drop(surface);
		}
		return error;
	}
	/* (the lock is let go between looks, for the next access units to go in meanwhile) */
	struct hakios_iris_dec_out *r = data;
	const uint64_t since = mach_absolute_time();
	uint64_t limit;
	nanoseconds_to_absolutetime((uint64_t)MIN(r->wait_ms, 5000u) * NSEC_PER_MSEC, &limit);
	for (;;) {
		lck_mtx_lock(&iris_lock);
		error = dec_out_locked(r, pid);
		lck_mtx_unlock(&iris_lock);
		if (error != -1) {
			return error;
		}
		if (mach_absolute_time() - since >= limit) {
			return ETIMEDOUT;
		}
		iris_sleep_us(250);
	}
}

static int
movie_ioctl(u_long cmd, void *data, pid_t pid)
{
	int error;
	if (cmd == HAKIOS_IRIS_MOVIE_IN) {
		struct hakios_iris_movie_in *r = data;
		struct hakios_surface_view view;
		void *surface = hakios_surface_hold(r->surface, &view);
		if (!surface) {
			return EINVAL;
		}
		lck_mtx_lock(&iris_lock);
		error = movie_in_locked(r, &surface, &view, pid);
		lck_mtx_unlock(&iris_lock);
		if (surface) {
			hakios_surface_drop(surface);
		}
		return error;
	}
	/* (the lock is let go between looks, for the next frame to go in meanwhile) */
	for (;;) {
		lck_mtx_lock(&iris_lock);
		error = movie_out_locked(data, pid);
		lck_mtx_unlock(&iris_lock);
		if (error != -1) {
			return error;
		}
		iris_sleep_us(250);
	}
}

static int
iris_ioctl(__unused dev_t device, u_long cmd, caddr_t data, __unused int flags, struct proc *proc)
{
	if (cmd == HAKIOS_IRIS_MOVIE_IN || cmd == HAKIOS_IRIS_MOVIE_OUT) {
		return movie_ioctl(cmd, data, proc_pid(proc));
	}
	if (cmd == HAKIOS_IRIS_DEC_IN || cmd == HAKIOS_IRIS_DEC_OUT) {
		return dec_surfaces_ioctl(cmd, data, proc_pid(proc));
	}
	if (cmd == HAKIOS_IRIS_MOVIE_CLOSE) {
		int error = EINVAL;
		lck_mtx_lock(&iris_lock);
		struct iris_dec_session *d = movie_find(*(uint32_t *)data, proc_pid(proc));
		if (d) {
			dec_close_locked(d);
			error = 0;
		}
		lck_mtx_unlock(&iris_lock);
		return error;
	}
	if (cmd == HAKIOS_IRIS_DEC_OPEN) {
		lck_mtx_lock(&iris_lock);
		int error = dec_open_locked((struct hakios_iris_dec_open *)data, proc);
		lck_mtx_unlock(&iris_lock);
		return error;
	}
	if (cmd == HAKIOS_IRIS_DEC_FRAME) {
		lck_mtx_lock(&iris_lock);
		int error = dec_frame_locked((struct hakios_iris_dec_frame *)data);
		lck_mtx_unlock(&iris_lock);
		return error;
	}
	if (cmd == HAKIOS_IRIS_DEC_CLOSE) {
		struct hakios_iris_dec_close *req = (void *)data;
		lck_mtx_lock(&iris_lock);
		int error = 0;
		struct iris_dec_session *d = dec_find(req->session_id);
		if (d && d->codec != HFI_ENCODE_HEVC) {
			dec_close_locked(d);
		} else {
			error = EINVAL;
		}
		lck_mtx_unlock(&iris_lock);
		return error;
	}
	if (cmd != HAKIOS_IRIS_ENCODE_STILL) {
		return ENOTTY;
	}
	struct hakios_iris_still *still = (void *)data;
	const uint32_t width = still_width(still), height = still_height(still);
	if ((width & 1) || (height & 1) || width > IRIS_GRID_STRIDE || height > IRIS_GRID_LINES ||
	    width <= IRIS_GRID_STRIDE - IRIS_GRID_TILE || height <= IRIS_GRID_LINES - IRIS_GRID_TILE) {
		return EINVAL;
	}
	if (!still->stride) {
		still->stride = width;
	}
	if (!still->stride_uv) {
		still->stride_uv = width;
	}
	if (!still->input_uv && still->input <= UINT64_MAX - (uint64_t)still->stride * height) {
		still->input_uv = still->input + (uint64_t)still->stride * height;
	}
	const uint64_t luma = (uint64_t)still->stride * (height - 1) + width;
	const uint64_t chroma = (uint64_t)still->stride_uv * (height / 2 - 1) + width;
	if (!still->input || still->input > UINT64_MAX - luma ||
	    !still->input_uv || still->input_uv > UINT64_MAX - chroma ||
	    still->stride < width || still->stride > HAKIOS_IRIS_MAX_STRIDE ||
	    still->stride_uv < width || still->stride_uv > HAKIOS_IRIS_MAX_STRIDE ||
	    (still->color_info >> 30) ||
	    !still->capacity || still->capacity > HAKIOS_IRIS_OUTPUT_MAX ||
	    !still->output || still->output > UINT64_MAX - still->capacity) {
		return EINVAL;
	}
	if (!lck_mtx_try_lock(&iris_lock)) {
		return EBUSY;
	}
	if (dec_active(NULL)) {
		lck_mtx_unlock(&iris_lock);
		return EBUSY;
	}
	/* After a teardown that kept memory or power, leave the codec alone. */
	int error = EIO;
	if (!parse_firmware()) {
		error = ENOENT;
	} else if (iris_result != -2) {
		still->bytes = 0;
		still->elapsed_us = 0;
		memset(still->packet_bytes, 0, sizeof(still->packet_bytes));
		uint64_t started = mach_absolute_time(), ns;
		iris_result = run_probe(7, still);
		error = iris_result == 1 ? 0 : EIO;
		absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
		iris_log("iris_probe: request %s in %llu us: %llu us encoding, the rest power, firmware, copy and teardown\n",
		    error ? "failed" : "done", ns / 1000, (unsigned long long)still->elapsed_us);
	}
	lck_mtx_unlock(&iris_lock);
	return error;
}

/* open does nothing; last close cleans up any orphaned sessions. */
static int
iris_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
iris_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&iris_lock);
	if (dec_active(NULL)) {
		iris_log("iris_dec: cleaning up the sessions left on device close\n");
		dec_close_all();
	}
	lck_mtx_unlock(&iris_lock);
	return 0;
}

static const struct cdevsw iris_cdevsw = {
	.d_open = iris_open, .d_close = iris_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = iris_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0,
};

void
hakios_iris_probe_init(uint32_t level)
{
	if (!hakios_cam_rails_ready() || level > 7) {
		iris_result = -1;
		iris_log("iris_probe: unavailable level %u\n", level);
		return;
	}
	if (level == 7) {
		/* the contiguous memory every photograph reuses, taken now (see contig_backing) */
		vm_offset_t unused;
		keep_backings = true;
		if (!contig_backing(&unused, &kept_hfi_backing, HFI_DMA_SIZE, "HFI queues") ||
		    !contig_backing(&unused, &kept_arp_backing, round_page(IRIS_ARP_SIZE), "secure ARP")) {
			iris_log("iris_probe: level 7 takes its contiguous memory per request instead\n");
		}
		int major = cdevsw_add(-1, &iris_cdevsw);
		if (major >= 0 && devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-iris")) {
			iris_log("iris_probe: level 7 serving /dev/hakios-iris\n");
			return;
		}
		if (major >= 0) {
			cdevsw_remove(major, &iris_cdevsw);
		}
		iris_result = -1;
		iris_log("iris_probe: could not create /dev/hakios-iris\n");
		return;
	}
	thread_t thread;
	if (kernel_thread_start(probe_thread, (void *)(uintptr_t)level, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		iris_result = -1;
		iris_log("iris_probe: could not start diagnostic thread\n");
	}
}
