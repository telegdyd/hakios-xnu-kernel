/*
 * The rear camera of an SM8450 phone (camera-sm8450): its IMX789 through CSIPHY, CSID 680 and IFE 0, for
 * /dev/hakios-camera. Where the camera blocks and the sensor's clocks are is the SoC file's camera { }; how
 * the sensor is wired (CCI, pins, supplies, CSIPHY, lens motor) the board's camera { } sensor@N. The sensor's
 * tables are read at run time from fw/camera-imx789.tab (components/camera/tools/camsensor.py out of the
 * stock CamX module) and the IFE's init stream from fw/camera-imx789-ife.bin (camife.py); first written
 * for the OnePlus 10 Pro (NE2213), whose module and live device tree the settings come from.
 * SM8450 CAMCC, GDSC and CCI transactions follow iOSPlus10 patches 0310
 * and 0311. The CCI runs at 100 kHz from a 19.2 MHz TCXO source.
 *
 * cam_probe=N  Rear IMX789 chip ID at 1, then IFE test-pattern capture at 2, then
 * IMX789 mode 1 (4000 x 3008 RAW10, three-trio C-PHY on CSIPHY1) at 3, then /dev/hakios-camera
 * (sys/hakios.camera.h) streaming that mode at 4; at 5, before serving, IFE0's pixel path (CSID0 IPP, the stock
 * CamX init packet, 640 x 480 NV12 FD output) in three sessions. Level 6 tests native-size FULL NV12.
 * The SM8450 capture
 * sequence follows iOSPlus10 patches 0312, 0313 and 0315; the CSIPHY 2.1.0 tables, CamCC PLLs
 * and CSID 680 RX fields were checked against the OnePlus SM8450 kernel and camera-kernel
 * sources, and the sensor tables come from the NE2213's own CamX module (camsensor.py).
 *
 * cam_ife_preview=1  Serve IFE FULL NV12 alongside RAW10 on ordinary camera boots.
 * cam_ife_preview=2  Serve native-size FULL NV12 for still capture as well as preview.
 * iris_probe=N  Iris2 diagnostic levels 1-6 with cam=0 (board/iris.c); 7 is the iris=1 service.
 * iris=1  Serve Iris2 still encoding on /dev/hakios-iris with cam=5 (board/iris.c level 7).
 * icp_probe=N  Camera ICP diagnostic with cam=0 (board/camera_icp.c): 1 power, 2 firmware, SYS_INIT and ping, 3 start and stop, 4 timed windows.
 * cam=5  The back camera for Darwin, /dev/hakios-camera (the board's darwin-sensor), with icp=1 and iris=1 for stills.
 *
 * Copyright (c) 2026 iOSPlus10 contributors (MIT, see THIRD_PARTY_LICENSES.md).
 */
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/board/camera.h>
#include <sys/board/input.h>
#include <sys/board/smmu_ctx.h>
#include <sys/board/surface_view.h>
#include <arm/caches_internal.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "kernel.h"
#include "board.h"
#include "camera_gain.h"
#include "kconfig.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t address);
extern void loader_log_line(const char *line);

static void cam_log(const char *format, ...) __printflike(1, 2);

static void
cam_log(const char *format, ...)
{
	char line[256];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	loader_log_line(line);
}

/* the SoC file's camera { } and clocks { }, and the active sensor of the board's camera { } */
static unsigned active_sensor;
#define CAMERA          (hakios_board()->camera)
#define SENSOR          (&hakios_board()->cameras.sensors[active_sensor])
#define GCC_PA          ((vm_offset_t)hakios_board()->clocks.gcc + (CAMERA.gcc_ahb_branch & ~0xfffu))
#define CAMCC_PA        ((vm_offset_t)CAMERA.camcc)
#define CAMCC_SIZE      0x20000UL
/*
 * The sensor whose wires the code below drives: its power, clock, pins, CCI master, CSIPHY and focus motor. It is the active one
 * but for the moments the camera's thread, which alone does this, looks after another that runs beside it (lens_beside()).
 */
static unsigned wired_sensor;
#define WIRED           (&hakios_board()->cameras.sensors[wired_sensor])
#define CCI_PA(n)       ((vm_offset_t)CAMERA.cci + (vm_offset_t)(n) * 0x1000UL)
/* the sensor's pins, one 4 KiB page each from the lowest of them on (cam_wiring()) */
static unsigned tlmm_first;
static vm_size_t tlmm_size;
#define TLMM_PA         ((vm_offset_t)hakios_board()->pins.tlmm + tlmm_first * 0x1000UL)
#define TLMM_SIZE       tlmm_size
#define GDSC_CLK        0x1320c
#define TITAN_GDSCR     CAMERA.top_gdsc
#define MCLK_RCG        CAMERA.mclk_rcg[WIRED->mclk]
#define MCLK_BRANCH     CAMERA.mclk_branch[WIRED->mclk]

#define CLK_ENABLE      (1u << 0)
#define CLK_HWCG        (1u << 1)
#define CLK_OFF         (1u << 31)
#define RCG_UPDATE      (1u << 0)
#define RCG_ROOT_ENABLE (1u << 1)
#define RCG_RATE_MASK   (0x1fu | (7u << 8) | (3u << 12))
#define GDSC_COLLAPSE   (1u << 0)
#define GDSC_HW_CONTROL (1u << 1)
#define GDSC_RETAIN     (1u << 11)
#define GDSC_POWERED    (1u << 31)

#define CCI_RESET          0x004
#define CCI_START          0x008
#define CCI_HALT           0x034
#define CCI_M              ((unsigned)WIRED->cci_master)
#define CCI_M_SCL_CTL      (0x100u + CCI_M * 0x100u)
#define CCI_M_READ_DATA    (0x118u + CCI_M * 0x100u)
#define CCI_M_READ_LEVEL   (0x11cu + CCI_M * 0x100u)
#define CCI_M_RD_THRESH    (0x120u + CCI_M * 0x100u)
#define CCI_M_Q1_EXEC      (0x400u + CCI_M * 0x200u)
#define CCI_M_Q1_COUNT     (0x404u + CCI_M * 0x200u)
#define CCI_M_Q1_LOAD      (0x410u + CCI_M * 0x200u)
#define CCI_M_Q1_START     (1u << (CCI_M * 2u + 1u))
#define CCI_M_HALT_REQ     (1u << CCI_M)
#define CCI_M_HALT_ACK     (CCI_M ? 0x04000000u : 0x02000000u)
#define CCI_M_RESET_RMSK   (CCI_M ? 0x3f001u : 0x3f1u)
#define CCI_M_READ_DONE    (CCI_M ? 0x1000u : 0x1u)
#define CCI_M_Q1_REPORT    (CCI_M ? 0x100000u : 0x100u)
#define CCI_M_ERROR        (CCI_M ? 0x60ee6000u : 0x18000ee6u)
#define CCI_IRQ_CLEAR      0xc00
#define CCI_IRQ_MASK_0     0xc04
#define CCI_IRQ_CLEAR_0    0xc08
#define CCI_IRQ_STATUS_0   0xc0c
#define CCI_IRQ_MASK_1     0xc10
#define CCI_IRQ_CLEAR_1    0xc14
#define CCI_MASK_0         0x7fff7ff7u
#define CCI_MASK_1         0x00110000u
#define CCI_RESET_DONE     (1u << 24)
#define CCI_TIMEOUT_US     100000u

#define GPIO_CFG_MASK      0x3ffu
#define GPIO_OUT           (1u << 9)
#define GPIO_EGPIO_PRESENT (1u << 11)
#define GPIO_EGPIO_ENABLE  (1u << 12)
#define GPIO_IO_OUT        (1u << 1)

/*
 * NE2213 msm_cam_smmu_ife: its eight iommus tuples describe the same
 * group once ignored bits are removed. The 32-bit IOVA starts inside
 * the IFE DT pool [0x00100000, 0xfff00000). Allow a second RAW10 frame
 * of headroom while halting the write master.
 */
#define IFE_SID            0x800u
#define IFE_SID_MASK       0x460u
#define IFE_IOVA           0x10c00000ull
#define TPG_WIDTH          640u
#define TPG_HEIGHT         480u
#define TPG_STRIDE         (TPG_WIDTH * 10u / 8u)
#define TPG_FRAME_BYTES    (TPG_STRIDE * TPG_HEIGHT)
#define TPG_FILL           0xa5

/* SM8450 CPAS 680.110, CSID 680, IFE bus v3 and TPG v1.3. Physical
 * bases and spans match the NE2213 live device tree. */
#define CPAS_PA            ((vm_offset_t)CAMERA.cpas)
#define CAMNOC_PA          ((vm_offset_t)CAMERA.camnoc)
#define CAMNOC_SIZE        0x9000UL
#define CSID_TOP_PA        ((vm_offset_t)CAMERA.csid_top)
#define CSID_PA            ((vm_offset_t)CAMERA.csid)
#define IFE_PA             ((vm_offset_t)CAMERA.ife)
#define IFE_SIZE           0xf000UL
#define TPG_PA             ((vm_offset_t)CAMERA.tpg)
#define IFE_GDSCR          CAMERA.ife_gdsc

#define CSID_RESET_CFG     0x00c
#define CSID_RESET_CMD     0x010
#define CSID_IRQ_CMD       0x014
#define CSID_RUP_AUP       0x018
#define CSID_TOP_STATUS    0x07c
#define CSID_TOP_MASK      0x080
#define CSID_TOP_CLEAR     0x084
#define CSID_BUF_STATUS    0x08c
#define CSID_BUF_MASK      0x090
#define CSID_BUF_CLEAR     0x094
#define CSID_RX_STATUS     0x09c
#define CSID_RX_MASK       0x0a0
#define CSID_RX_CLEAR      0x0a4
#define CSID_RDI_STATUS    0x0ec
#define CSID_RDI_MASK      0x0f0
#define CSID_RDI_CLEAR     0x0f4
#define CSID_RX_CFG0       0x200
#define CSID_RX_CFG1       0x204
#define CSID_RX_CAPTURE    0x208
#define CSID_RDI_CFG0      0x500
#define CSID_RDI_CTRL      0x504
#define CSID_RDI_CFG1      0x510
#define RDI0_BUF_DONE      (1u << 14)
#define RDI_ENABLE         (1u << 31)

#define IFE_WM_RDI0        0x2600
#define WM_CFG             0x00
#define WM_ADDRESS         0x04
#define WM_FRAME_INCR      0x08
#define WM_IMAGE_CFG0      0x0c
#define WM_IMAGE_CFG2      0x14
#define WM_PACKER_CFG      0x18
#define WM_ENABLE          1u

#define TPG_CTRL           0x064
#define TPG_STATUS         0x004
#define TPG_IRQ_STATUS     0x1e0
#define TPG_IRQ_MASK       0x1e4
#define TPG_IRQ_CLEAR      0x1e8
#define TPG_IRQ_CMD        0x1f0
#define TPG_RESET          0x1f4
#define TPG_ENABLE         1u
#define DT_RAW10           0x2bu

/* VANA, VDIG, VIO, the lens motor's and the module's further one, as the board's sensor@N gives them (cam_wiring()) */
static struct {
	const char *name;
	uint32_t mv;
	int mode;
} rails[5];
static const unsigned rail_shutdown[] = { 3, 4, 2, 1, 0 };

/* the camera's AHB, XO, HF AXI and SF AXI branches in GCC, from the page GCC_PA maps (cam_wiring()) */
static uint32_t gcc_gates[4];
/* SM8450 CCI clocks: CPAS AHB, CAMNOC AXI and both CCIs' (a sensor and the one beside it may be on one each). */
static const uint32_t cam_gates[] = { 0x13164, 0x131ac, 0x13144, 0x13160 };
static const uint32_t cam_sources[] = { 0x10034, 0x13194, 0x1312c, 0x13148 };
static unsigned pins[4];   /* the board's: MCLK, SDA, SCL, RESET (cam_wiring()) */
enum { MCLK_PIN, SDA_PIN, SCL_PIN, RESET_PIN };

struct clock_source {
	uint32_t rate;
	bool changed;
};

struct cam_probe {
	vm_offset_t gcc, camcc, cci, tlmm, ccis[2];     /* cci: the wired sensor's; ccis: both, of the camera's own part */
	uint32_t gcc_owned, cam_owned;
	uint32_t gdsc_saved, irq0_saved[2], irq1_saved[2];
	bool gdsc_gate_owned, gdsc_changed, cci_started[2], mclk_owned, reset_high;
	struct clock_source sources[sizeof(cam_sources) / sizeof(cam_sources[0])], mclk_source;
	struct hakios_cam_rail rails[sizeof(rails) / sizeof(rails[0])];
	struct {
		uint32_t cfg, io;
		bool changed;
	} pins[sizeof(pins) / sizeof(pins[0])];
};

/*
 * A sensor as it is now, each its own: one gives the frames, and another may run beside it (lens_beside()), so that the picture
 * goes over to it between two frames. The camera's thread alone has to do with these.
 */
enum lens_stage { LENS_OFF, LENS_INIT, LENS_MODE, LENS_STABILIZER, LENS_FOCUS, LENS_EXPOSURE, LENS_READY };
struct cam_lens {
	enum lens_stage stage;          /* what is to be done next */
	unsigned at;                    /* ... and how far into its table */
	bool mapped, answers, running;  /* running: it streams into its CSIPHY, whether the CSID listens or not */
	unsigned mode;
	struct cam_probe cam;           /* its pins, supplies and clock (the rest of it is not used) */
	const char *rail_names[5];
	uint32_t phy_gates;
	struct clock_source timer;
	vm_offset_t phy, cci;
	uint32_t lines, gain, frame_lines, digital;     /* what it has; for one beside another, digital: what goes with that */
	uint32_t focus;                 /* its motor's code and place: HAKIOS_CAMERA_NO_FOCUS while it is not driven */
};
static struct cam_lens lenses[4];
#define af_code (lenses[wired_sensor].focus)

struct cam_reg {
	uint16_t addr;
	uint16_t data;
	uint8_t data_bytes;
	uint32_t delay_us;
};

enum cam_exp_kind {
	EXP_SONY = 0, /* 0x0340/0x0202/0x0204 8-bit writes, code = scale - scale*unity/gain */
	EXP_S5K,      /* 0x0340/0x0202/0x0204 16-bit writes, linear gain * 32 */
	EXP_OV16,     /* 0x380e/0x3501/0x3508 8-bit writes, linear gain * 256 */
};

#define CAM_MODES 6

struct cam_sensor_tab {
	bool loaded;
	const char *file;
	uint8_t slave7;
	uint16_t id_addr, chip_id;
	uint32_t lane_assign;
	uint32_t width, height, stride, frame_bytes;
	uint32_t bayer; /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR (3 - CamX colorFilterArrangement) */
	uint32_t lanes, cphy, settle, frame_length, fps_milli;
	uint32_t gain_scale;
	enum cam_exp_kind exp_kind;
	uint32_t mclk_delay_us;
	bool mclk_before_reset;
	const struct cam_reg *init_regs, *mode_regs, *on_regs, *off_regs, *holdon_regs, *holdoff_regs;
	unsigned init_count, mode_count, on_count, off_count, holdon_count, holdoff_count;
	/* The modes it may run in, the usual one first (cam_mode_specs); `mode' is the one the fields above are of. */
	struct cam_mode {
		const struct cam_reg *regs;
		unsigned count, index;          /* index: its number in the sensor's file */
		uint32_t width, height, stride, frame_bytes, settle, frame_length, fps_milli, pixel_clock;
		uint32_t fps;                   /* 30, 60, 120 or 240 */
		uint32_t pitch;                 /* its pixels' size, in the usual mode's */
		bool wide;                      /* 16:9 */
	} modes[CAM_MODES];
	unsigned modes_count, mode;
	/*
	 * The lens shading for the IFE (HAKIOS_CAMERA_IFE_SHADING): the gains of R, Gr, Gb and B, Q10, at 17 by 13 points over
	 * the whole sensor. The IFE's init stream is the back camera's and has its own; another sensor has the IFE with this.
	 */
	bool shaded;
	bool module_read;
	uint16_t shading[4][HAKIOS_CAMERA_SHADING_H][HAKIOS_CAMERA_SHADING_W];
};
static struct cam_sensor_tab sensor_tabs[4];
static struct cam_sensor_tab *cam_cur = &sensor_tabs[0], *wired = &sensor_tabs[0];   /* the active sensor's, the wired one's */

/*
 * The modes for video, by the numbers of the sensors' files; the usual one is not here. A `stretch' of 2 is a mode with its
 * frame made twice as long. The IMX789's 4352 x 2448 at 120 fps is more pixels a second than one IFE takes: 120 is 240's
 * 2176 x 1224, every pixel of it two by two of the others'. `rows' is another mode whose rows it reads, at its own clock: the
 * IMX615's 60 reads all of them with 0.3 ms from one frame to the next, too short to give the IFE its next buffer (one frame
 * in ten was lost); its 16:9 mode's rows leave 4.4 ms. `lines' is the frame's length where the file has it wrong: the
 * OV08A10's lines are 902 clocks of 160 MHz in both modes, so the file's 3048 of them came 58.2 times a second.
 */
static const struct cam_mode_spec {
	const char *chip;
	uint8_t index;
	uint16_t fps;
	bool wide;
	uint8_t pitch, stretch, rows;
	uint16_t lines;
} cam_mode_specs[] = {
	{ "IMX789", 2, 60, false, 1, 1, 0 },    /* 4000 x 3008 */
	{ "IMX789", 17, 30, true, 1, 1, 0 },    /* 4096 x 2304 */
	{ "IMX789", 18, 60, true, 1, 1, 0 },
	{ "IMX789", 10, 120, true, 2, 2, 0 },
	{ "IMX789", 10, 240, true, 2, 1, 0 },
	{ "IMX615", 2, 60, true, 1, 1, 3 },     /* 3280 x 1856 */
	{ "IMX615", 3, 30, true, 1, 1, 0 },     /* 3280 x 1856 */
	{ "IMX615", 7, 120, true, 1, 1, 0 },    /* 1920 x 1080, the middle */
	{ "S5KJN1SQ03", 7, 30, true, 1, 1, 0 }, /* 4080 x 2296 */
	{ "S5KJN1SQ03", 3, 60, true, 1, 1, 0 }, /* 3840 x 2160 */
	{ "OV08A10", 1, 60, true, 1, 1, 0, 2957 }, /* 2400 x 1352, the middle */
};

/* The frame's place on the sensor, in the usual mode's pixels: every mode is about its middle. */
static struct cam_area {
	int32_t x, y;
	uint32_t pitch;
} cam_mode_area(const struct cam_sensor_tab *t)
{
	const struct cam_mode *m = &t->modes[t->mode], *usual = &t->modes[0];
	const uint32_t pitch = m->pitch ? m->pitch : 1;

	return (struct cam_area){ ((int32_t)usual->width - (int32_t)(m->width * pitch)) / 2,
	    ((int32_t)usual->height - (int32_t)(m->height * pitch)) / 2, pitch };
}

/* The sensor's best mode for so many frames a second (30, 60, 120, 240) and shape: what it has not, slower. */
static unsigned
cam_mode_pick(const struct cam_sensor_tab *t, uint32_t fps, bool wide, bool any_size)
{
	for (; fps > 30u; fps /= 2) {
		for (unsigned pass = 0; pass < 2; pass++) {
			for (unsigned i = 0; i < t->modes_count; i++) {
				const struct cam_mode *m = &t->modes[i];

				/* (a photograph's picture is never made of a 16:9 frame) */
				if (m->fps == fps && m->wide == (wide != (pass != 0)) && (!m->wide || wide || fps > 60u) &&
				    (any_size || (m->width == t->modes[0].width && m->height == t->modes[0].height))) {
					return i;
				}
			}
		}
	}
	for (unsigned i = 1; wide && any_size && i < t->modes_count; i++) {
		if (t->modes[i].fps == 30u && t->modes[i].wide) {
			return i;
		}
	}
	return 0;
}

static void
cam_mode_use(struct cam_sensor_tab *t, unsigned i)
{
	const struct cam_mode *m = &t->modes[i];

	t->mode = i;
	t->mode_regs = m->regs;
	t->mode_count = m->count;
	t->width = m->width;
	t->height = m->height;
	t->stride = m->stride;
	t->frame_bytes = m->frame_bytes;
	t->settle = m->settle;
	t->frame_length = m->frame_length;
	t->fps_milli = m->fps_milli;
}

static uint32_t
read_reg(vm_offset_t reg)
{
	uint32_t value = *(volatile uint32_t *)reg;
	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

static void
write_reg(vm_offset_t reg, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)reg = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

/*
 * Short waits spin on the clock. delay() here costs milliseconds even for 1 us (level 4 boot 3:
 * 4.4 s to bring the sensor path up, nearly all of it in delay(1) polls and short delays).
 */
static void
spin_us(uint32_t us)
{
	uint64_t end;
	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &end);
	end += mach_absolute_time();
	while (mach_absolute_time() < end) {
	}
}

static bool
poll_reg(vm_offset_t reg, uint32_t mask, uint32_t expected, unsigned timeout)
{
	for (unsigned i = 0; i < timeout; i++) {
		if ((read_reg(reg) & mask) == expected) {
			return true;
		}
		spin_us(10); /* timeouts in tens of microseconds: margin over what delay(1) used to give */
	}
	return (read_reg(reg) & mask) == expected;
}

static bool
gate_set(vm_offset_t reg, bool on, bool wait)
{
	uint32_t initial = read_reg(reg);
	if (initial == UINT32_MAX) {
		return false;
	}
	write_reg(reg, on ? initial | CLK_ENABLE : initial & ~CLK_ENABLE);
	spin_us(10);
	uint32_t mask = CLK_ENABLE;
	if (on && wait && !(initial & CLK_HWCG)) {
		mask |= CLK_OFF;
	}
	bool ok = poll_reg(reg, mask, on ? CLK_ENABLE : 0, 500);
	if (!ok) {
		cam_log("cam_probe: gate readback %#x -> %#x (wanted enable=%u)\n",
		    initial, read_reg(reg), (unsigned)on);
	}
	return ok;
}

static bool
gate_acquire(vm_offset_t reg, bool wait, bool *owned)
{
	uint32_t initial = read_reg(reg);
	if (initial == UINT32_MAX) {
		return false;
	}
	if (initial & CLK_ENABLE) {
		return !wait || (initial & CLK_HWCG) || !(initial & CLK_OFF);
	}
	*owned = true;
	return gate_set(reg, true, wait);
}

static bool
gates_acquire(vm_offset_t base, const uint32_t *regs, unsigned count, unsigned skip_wait, uint32_t *owned)
{
	for (unsigned i = 0; i < count; i++) {
		bool acquired = false;
		bool ok = gate_acquire(base + regs[i], !(skip_wait & (1u << i)), &acquired);
		if (acquired) {
			*owned |= 1u << i;
		}
		if (!ok) {
			cam_log("cam_probe: clock gate %#x did not start\n", regs[i]);
			return false;
		}
	}
	return true;
}

static bool
gates_release(vm_offset_t base, const uint32_t *regs, unsigned count, uint32_t owned)
{
	bool ok = true;
	for (unsigned i = count; i-- > 0;) {
		if ((owned & (1u << i)) && !gate_set(base + regs[i], false, false)) {
			cam_log("cam_probe: clock gate %#x did not stop\n", regs[i]);
			ok = false;
		}
	}
	return ok;
}

static bool
source_set(vm_offset_t cmd, uint32_t rate)
{
	uint32_t initial = read_reg(cmd);
	write_reg(cmd + 4, (read_reg(cmd + 4) & ~RCG_RATE_MASK) | rate);
	write_reg(cmd, initial | RCG_ROOT_ENABLE);
	write_reg(cmd, initial | RCG_ROOT_ENABLE | RCG_UPDATE);
	bool updated = poll_reg(cmd, RCG_UPDATE, 0, 500);
	write_reg(cmd, (read_reg(cmd) & ~(RCG_ROOT_ENABLE | RCG_UPDATE)) | (initial & RCG_ROOT_ENABLE));
	return updated && (read_reg(cmd + 4) & RCG_RATE_MASK) == rate;
}

static bool
source_acquire(vm_offset_t cmd, struct clock_source *saved)
{
	saved->rate = read_reg(cmd + 4) & RCG_RATE_MASK;
	if (saved->rate == 0) {
		return true;
	}
	saved->changed = true;
	return source_set(cmd, 0); /* TCXO, divider and M/N disabled */
}

static bool
cam_clocks_up(struct cam_probe *cam)
{
	cam_log("cam_probe: enabling GCC camera clocks\n");
	if (!gates_acquire(cam->gcc, gcc_gates, 4, 0xc, &cam->gcc_owned)) {
		return false;
	}
	cam_log("cam_probe: enabling CAMCC GDSC clock\n");
	if (!gate_acquire(cam->camcc + GDSC_CLK, false, &cam->gdsc_gate_owned)) {
		return false;
	}
	vm_offset_t reg = cam->camcc + TITAN_GDSCR;
	cam->gdsc_saved = read_reg(reg);
	cam_log("cam_probe: Titan top GDSCR %#x\n", cam->gdsc_saved);
	if (cam->gdsc_saved == UINT32_MAX || (cam->gdsc_saved & GDSC_HW_CONTROL)) {
		return false;
	}
	if (!(cam->gdsc_saved & GDSC_POWERED)) {
		cam->gdsc_changed = true;
		write_reg(reg, cam->gdsc_saved & ~GDSC_COLLAPSE);
		if (!poll_reg(reg, GDSC_POWERED, GDSC_POWERED, 500)) {
			return false;
		}
	}
	if (!(read_reg(reg) & GDSC_RETAIN)) {
		cam->gdsc_changed = true;
		write_reg(reg, read_reg(reg) | GDSC_RETAIN);
	}
	/* CCI reset and a clock-source change require an idle camera path. */
	for (unsigned i = 0; i < sizeof(cam_gates) / sizeof(cam_gates[0]); i++) {
		if (read_reg(cam->camcc + cam_gates[i]) & CLK_ENABLE) {
			cam_log("cam_probe: camera gate %#x already enabled\n", cam_gates[i]);
			return false;
		}
	}
	for (unsigned i = 0; i < sizeof(cam_sources) / sizeof(cam_sources[0]); i++) {
		if (!source_acquire(cam->camcc + cam_sources[i], &cam->sources[i])) {
			cam_log("cam_probe: clock source %#x did not update\n", cam_sources[i]);
			return false;
		}
	}
	return gates_acquire(cam->camcc, cam_gates, sizeof(cam_gates) / sizeof(cam_gates[0]), 0, &cam->cam_owned);
}

static void
cci_clear(vm_offset_t cci, uint32_t bits)
{
	write_reg(cci + CCI_IRQ_CLEAR_0, bits);
	write_reg(cci + CCI_IRQ_CLEAR, 1);
}

static bool
cci_reset(vm_offset_t cci, bool all)
{
	cci_clear(cci, CCI_MASK_0);
	write_reg(cci + CCI_RESET, all ? 0x0f73f3f7u : CCI_M_RESET_RMSK);
	if (all) {
		write_reg(cci + CCI_RESET, 1);
	}
	bool ok = poll_reg(cci + CCI_IRQ_STATUS_0, CCI_RESET_DONE, CCI_RESET_DONE, CCI_TIMEOUT_US);
	cci_clear(cci, CCI_RESET_DONE);
	return ok;
}

static bool
cci_start(struct cam_probe *cam)
{
	const unsigned n = WIRED->cci;
	vm_offset_t cci = cam->ccis[n];

	if (!cam->cci_started[n]) {
		uint32_t version = read_reg(cci);
		cam_log("cam_probe: CCI%u version %#x\n", n, version);
		if (version == 0 || version == UINT32_MAX) {
			return false;
		}
		cam->irq0_saved[n] = read_reg(cci + CCI_IRQ_MASK_0);
		cam->irq1_saved[n] = read_reg(cci + CCI_IRQ_MASK_1);
		cam->cci_started[n] = true;
		write_reg(cci + CCI_IRQ_MASK_0, CCI_MASK_0);
		if (!cci_reset(cci, true)) {
			return false;
		}
		write_reg(cci + CCI_IRQ_MASK_0, CCI_MASK_0);
		write_reg(cci + CCI_IRQ_MASK_1, CCI_MASK_1);
	}
	write_reg(cci + CCI_M_RD_THRESH, 0x30); /* read threshold */
	return true;
}

/*
 * 400 kHz of the 19.2 MHz the CCI has (i2c-qcom-cci.c, I2C_MODE_FAST at that clock). At I2C's 100 kHz a sensor's tables took
 * 170 to 190 ms, all of it with no picture when a lens is changed.
 */
static void
cci_timing(vm_offset_t cci)
{
	write_reg(cci + CCI_M_SCL_CTL + 0x00, 20u << 16 | 28u);
	write_reg(cci + CCI_M_SCL_CTL + 0x04, 21u << 16 | 21u);
	write_reg(cci + CCI_M_SCL_CTL + 0x08, 13u << 16 | 18u);
	write_reg(cci + CCI_M_SCL_CTL + 0x0c, 32);
	write_reg(cci + CCI_M_SCL_CTL + 0x10, 6u << 4 | 3u);    /* SCL stretch, hold and spike widths */
}

static bool
cci_chip_id(vm_offset_t cci)
{
	uint8_t slave7 = wired->slave7 ? wired->slave7 : 0x1au;
	uint16_t id_addr = wired->id_addr;
	uint16_t want_id = wired->chip_id ? wired->chip_id : 0x0789u;
	const uint32_t commands[] = {
		1u | (uint32_t)slave7 << 4, /* SET_PARAM, 7-bit slave address */
		6,                          /* LOCK */
		0xbu | 2u << 4 | (uint32_t)(id_addr >> 8) << 8 | (uint32_t)(id_addr & 0xffu) << 16, /* WRITE_DISABLE_P, 16-bit reg */
		0x2a,                       /* READ two bytes */
		7,                          /* UNLOCK */
	};
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		if (read_reg(cci + CCI_M_Q1_COUNT)) {
			return false;
		}
		cci_clear(cci, CCI_MASK_0);
		for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
			write_reg(cci + CCI_M_Q1_LOAD, commands[i]);
		}
		write_reg(cci + CCI_M_Q1_EXEC, read_reg(cci + CCI_M_Q1_COUNT));
		write_reg(cci + CCI_START, CCI_M_Q1_START);
		uint32_t status = 0;
		for (unsigned i = 0; i < CCI_TIMEOUT_US; i++) {
			status = read_reg(cci + CCI_IRQ_STATUS_0);
			if (status & (CCI_M_READ_DONE | CCI_M_ERROR)) {
				break;
			}
			spin_us(1);
		}
		if ((status & (CCI_M_READ_DONE | CCI_M_ERROR)) == CCI_M_READ_DONE &&
		    read_reg(cci + CCI_M_READ_LEVEL) == 1) {
			uint32_t data = read_reg(cci + CCI_M_READ_DATA);
			cci_clear(cci, status);
			uint32_t id = ((data >> 8) & 0xffu) << 8 | ((data >> 16) & 0xffu);
			cam_log("cam_probe: %s chip ID 0x%04x (expected 0x%04x)\n", WIRED->chip, id, want_id);
			return id == want_id;
		}
		cam_log("cam_probe: CCI%u M%u read attempt %u, IRQ status %#x\n", (unsigned)WIRED->cci, CCI_M, attempt + 1, status);
		cci_clear(cci, status);
		write_reg(cci + CCI_HALT, CCI_M_HALT_REQ);
		(void)poll_reg(cci + CCI_IRQ_STATUS_0, CCI_M_HALT_ACK, CCI_M_HALT_ACK, CCI_TIMEOUT_US);
		if (!cci_reset(cci, false)) {
			return false;
		}
		cci_timing(cci);
	}
	return false;
}

static vm_offset_t
pin_reg(const struct cam_probe *cam, unsigned index)
{
	return cam->tlmm + (pins[index] - tlmm_first) * 0x1000u;
}

static void
pin_acquire(struct cam_probe *cam, unsigned index, uint32_t cfg)
{
	vm_offset_t reg = pin_reg(cam, index);
	cam->pins[index].cfg = read_reg(reg);
	cam->pins[index].io = read_reg(reg + 4);
	cam->pins[index].changed = true;
	if (cfg & GPIO_OUT) {
		write_reg(reg + 4, 0);
	}
	uint32_t saved = cam->pins[index].cfg;
	uint32_t egpio = saved & GPIO_EGPIO_PRESENT ? GPIO_EGPIO_ENABLE : 0;
	write_reg(reg, (saved & ~GPIO_CFG_MASK) | egpio | cfg);
}

static bool
pin_restore(struct cam_probe *cam, unsigned index)
{
	if (!cam->pins[index].changed) {
		return true;
	}
	vm_offset_t reg = pin_reg(cam, index);
	write_reg(reg + 4, cam->pins[index].io & GPIO_IO_OUT);
	write_reg(reg, cam->pins[index].cfg);
	const uint32_t mask = GPIO_CFG_MASK | GPIO_EGPIO_ENABLE;
	bool ok = (read_reg(reg) & mask) == (cam->pins[index].cfg & mask) &&
	    (read_reg(reg + 4) & GPIO_IO_OUT) == (cam->pins[index].io & GPIO_IO_OUT);
	if (!ok) {
		cam_log("cam_probe: GPIO%u restore failed\n", pins[index]);
	}
	return ok;
}

static bool
sensor_probe(struct cam_probe *cam)
{
	pin_acquire(cam, RESET_PIN, GPIO_OUT);
	pin_acquire(cam, MCLK_PIN, 1u << 2); /* cam_mclk, no pull, 2 mA */
	if (wired->mclk_before_reset) {
		spin_us(1000); /* IMX615 pwrup: RESET=0 + 1 ms before rails */
	}
	for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); i++) {
		if (rails[i].name == NULL || rails[i].name[0] == '\0') {
			continue;
		}
		uint64_t t0 = mach_absolute_time(), ns;
		int error = hakios_cam_rail_vote(rails[i].name, rails[i].mv, rails[i].mode, &cam->rails[i], true);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		cam_log("cam_probe: rail %s %u mV acquire %d in %llu ms\n", rails[i].name, rails[i].mv, error, ns / NSEC_PER_MSEC);
		if (error) {
			return false;
		}
	}
	if (wired->mclk_before_reset) {
		if (!source_acquire(cam->camcc + MCLK_RCG, &cam->mclk_source) ||
		    !gate_acquire(cam->camcc + MCLK_BRANCH, true, &cam->mclk_owned)) {
			return false;
		}
		spin_us(1000);
		write_reg(pin_reg(cam, RESET_PIN) + 4, GPIO_IO_OUT);
		cam->reset_high = true;
		spin_us(wired->mclk_delay_us ? wired->mclk_delay_us : 1000u);
	} else {
		write_reg(pin_reg(cam, RESET_PIN) + 4, GPIO_IO_OUT);
		cam->reset_high = true;
		spin_us(1000);
		if (!source_acquire(cam->camcc + MCLK_RCG, &cam->mclk_source) ||
		    !gate_acquire(cam->camcc + MCLK_BRANCH, true, &cam->mclk_owned)) {
			return false;
		}
		spin_us(wired->mclk_delay_us ? wired->mclk_delay_us : 1000u);
	}
	pin_acquire(cam, SDA_PIN, 1u << 2 | 3u); /* cci_i2c, pull-up, 2 mA */
	pin_acquire(cam, SCL_PIN, 1u << 2 | 3u);
	if (!cci_reset(cam->cci, false)) {
		return false;
	}
	cci_timing(cam->cci);
	return cci_chip_id(cam->cci);
}

/* The wired sensor's part: its pins, clock, reset and supplies. */
static bool
lens_restore(struct cam_probe *cam)
{
	bool ok = pin_restore(cam, SCL_PIN);
	ok = pin_restore(cam, SDA_PIN) && ok;
	if (cam->mclk_owned) {
		ok = gate_set(cam->camcc + MCLK_BRANCH, false, true) && ok;
		spin_us(1000);
	}
	if (cam->reset_high) {
		write_reg(pin_reg(cam, RESET_PIN) + 4, 0);
		spin_us(1000);
	}
	for (unsigned j = 0; j < sizeof(rail_shutdown) / sizeof(rail_shutdown[0]); j++) {
		unsigned i = rail_shutdown[j];
		if (rails[i].name != NULL && rails[i].name[0] != '\0' && cam->rails[i].changed) {
			int error = hakios_cam_rail_vote(rails[i].name, rails[i].mv, rails[i].mode, &cam->rails[i], false);
			cam_log("cam_probe: rail %s restore %d\n", rails[i].name, error);
			ok = error == 0 && ok;
		}
	}
	ok = pin_restore(cam, RESET_PIN) && ok;
	ok = pin_restore(cam, MCLK_PIN) && ok;
	if (cam->mclk_source.changed) {
		ok = source_set(cam->camcc + MCLK_RCG, cam->mclk_source.rate) && ok;
	}
	return ok;
}

static bool
cam_restore(struct cam_probe *cam)
{
	bool ok = lens_restore(cam);
	for (unsigned n = 0; n < 2; n++) {
		if (cam->cci_started[n]) {
			const vm_offset_t cci = cam->ccis[n];

			cci_clear(cci, CCI_MASK_0);
			write_reg(cci + CCI_IRQ_CLEAR_1, CCI_MASK_1);
			write_reg(cci + CCI_IRQ_CLEAR, 1);
			write_reg(cci + CCI_IRQ_MASK_0, cam->irq0_saved[n]);
			write_reg(cci + CCI_IRQ_MASK_1, cam->irq1_saved[n]);
		}
	}
	ok = gates_release(cam->camcc, cam_gates, sizeof(cam_gates) / sizeof(cam_gates[0]), cam->cam_owned) && ok;
	for (unsigned i = sizeof(cam_sources) / sizeof(cam_sources[0]); i-- > 0;) {
		if (cam->sources[i].changed) {
			ok = source_set(cam->camcc + cam_sources[i], cam->sources[i].rate) && ok;
		}
	}
	if (cam->gdsc_changed) {
		vm_offset_t reg = cam->camcc + TITAN_GDSCR;
		uint32_t mask = GDSC_COLLAPSE | GDSC_RETAIN;
		write_reg(reg, (read_reg(reg) & ~mask) | (cam->gdsc_saved & mask));
		mask |= GDSC_POWERED;
		ok = poll_reg(reg, mask, cam->gdsc_saved & mask, 500) && ok;
	}
	if (cam->gdsc_gate_owned) {
		ok = gate_set(cam->camcc + GDSC_CLK, false, false) && ok;
	}
	ok = gates_release(cam->gcc, gcc_gates, 4, cam->gcc_owned) && ok;
	return ok;
}

static vm_offset_t
map_registers(vm_offset_t physical, vm_size_t size)
{
	vm_offset_t page = trunc_page(physical);
	vm_offset_t offset = physical - page;
	vm_offset_t base = ml_io_map_unmappable(page, round_page(offset + size), VM_WIMG_IO);
	return base ? base + offset : 0;
}

static void
unmap_registers(vm_offset_t address, vm_size_t size)
{
	if (address) {
		vm_offset_t base = trunc_page(address);
		ml_io_unmap(base, round_page(address - base + size));
	}
}

static void
csid_clear_irqs(vm_offset_t csid)
{
	write_reg(csid + CSID_TOP_CLEAR, UINT32_MAX);
	write_reg(csid + CSID_BUF_CLEAR, UINT32_MAX);
	write_reg(csid + CSID_RX_CLEAR, UINT32_MAX);
	write_reg(csid + CSID_RDI_CLEAR, UINT32_MAX);
	write_reg(csid + CSID_IRQ_CMD, 1);
}

static bool
csid_reset(vm_offset_t csid)
{
	csid_clear_irqs(csid);
	write_reg(csid + CSID_TOP_MASK, 1);
	write_reg(csid + CSID_RESET_CFG, 1u | 1u << 4); /* immediate, complete */
	write_reg(csid + CSID_RESET_CMD, 3); /* hardware and software */
	bool ok = poll_reg(csid + CSID_TOP_STATUS, 1, 1, 100000);
	write_reg(csid + CSID_TOP_MASK, 0);
	csid_clear_irqs(csid);
	return ok;
}

/*
 * CSID0 RX link from TPG13 (a CPHY_TPG input in cam_ife_csid_hw_ver2.c).
 * The TPG throttle (0x1cc, CamX skip_pattern) gates output cycles: with 0
 * the lanes reported SOT and nothing more; all ones sends the frame. Lane
 * maps follow the RX cfg0 lane_cfg field.
 */
struct tpg_link {
	const char *name;
	uint32_t cphy, lanes, lane_cfg, throttle;
};
static const struct tpg_link tpg_link = { "D-PHY 4 lanes", 0, 4, 0x3210, UINT32_MAX };

/* RX cfg0 and capture for the TPG13 mux (lane count and map, PHY type, TPG mux enabled, TPG13 selected). */
static uint32_t
tpg_rx_cfg0(const struct tpg_link *link)
{
	return (link->lanes - 1u) | link->lane_cfg << 4 | link->cphy << 24 | 1u << 27 | 1u << 28;
}

/* VC0 long and short packets, plus C-PHY packet headers. */
static uint32_t
rx_capture(uint32_t cphy)
{
	return DT_RAW10 << 4 | 3u | (cphy ? 1u << 2 | DT_RAW10 << 20 : 0);
}

static void
cam_rdi_start(vm_offset_t csid, vm_offset_t wm, uint32_t stride, uint32_t frame_incr, uint32_t iova,
    uint32_t rx_cfg0, uint32_t capture)
{
	write_reg(wm + WM_IMAGE_CFG0, 0xffff);
	write_reg(wm + WM_PACKER_CFG, 0); /* plain 128, preserve packed CSI bytes */
	write_reg(wm + WM_IMAGE_CFG2, stride);
	write_reg(wm + WM_FRAME_INCR, frame_incr);
	write_reg(wm + WM_ADDRESS, iova);
	write_reg(wm + 0x30, 0); /* IRQ subsample period */
	write_reg(wm + 0x34, 1); /* IRQ subsample pattern */
	write_reg(wm + 0x38, 0); /* frame drop period */
	write_reg(wm + 0x3c, 1); /* frame drop pattern */
	write_reg(wm + 0x60, 0); /* do not prefetch beyond the DMA window */
	write_reg(wm + WM_CFG, 1u << 16 | WM_ENABLE); /* frame based */

	write_reg(csid + CSID_BUF_MASK, RDI0_BUF_DONE);
	write_reg(csid + CSID_RDI_MASK, 0x7fff);
	write_reg(csid + CSID_RX_MASK, 0x0fffffff);
	write_reg(csid + CSID_TOP_MASK, UINT32_MAX);
	/* VC0, RAW10, payload only, with the MIPI packer enabled. */
	write_reg(csid + CSID_RDI_CFG0, 0xfu << 12 | DT_RAW10 << 16);
	write_reg(csid + CSID_RDI_CFG1, 1u << 15 | 1u << 4 | 1u << 2 | 1u);
	write_reg(csid + 0x514, 9); /* RDI0 overflow recovery, mode 8 */
	write_reg(csid + 0x544, 0); /* frame drop period */
	write_reg(csid + 0x548, 1); /* IRQ subsample pattern */
	write_reg(csid + 0x54c, 0); /* IRQ subsample period */
	write_reg(csid + CSID_RDI_CTRL, 0);
	write_reg(csid + CSID_RDI_CFG0, RDI_ENABLE | 0xfu << 12 | DT_RAW10 << 16);
	write_reg(csid + CSID_RUP_AUP, 1u << 4 | 1u << 20);
	write_reg(csid + CSID_RX_CFG0, rx_cfg0);
	write_reg(csid + CSID_RX_CFG1, 1u | 1u << 6); /* ECC correction, MISR */
	write_reg(csid + CSID_RX_CAPTURE, capture);
	write_reg(csid + CSID_RDI_CTRL, 1); /* resume at frame boundary */
}

static void
cam_tpg_start(vm_offset_t tpg, const struct tpg_link *link, uint32_t width, uint32_t height)
{
	write_reg(tpg + TPG_IRQ_MASK, 0);
	write_reg(tpg + TPG_IRQ_CLEAR, 1);
	write_reg(tpg + TPG_IRQ_CMD, 1);
	write_reg(tpg + TPG_RESET, 1);
	write_reg(tpg + 0x068, 0); /* VC0, one data type */
	write_reg(tpg + 0x06c, 0x12345678); /* LFSR seed */
	/* HBI as in camss-tpg-gen1: W * 10 bits * 545% / (8 * lanes). */
	write_reg(tpg + 0x070, (width * 10u * 545u + 800u * link->lanes - 1u) / (800u * link->lanes));
	write_reg(tpg + 0x074, height / 10u); /* VBI */
	write_reg(tpg + 0x078, 0xau << 8); /* color bars */
	write_reg(tpg + 0x07c, width << 16 | height);
	write_reg(tpg + 0x080, DT_RAW10);
	write_reg(tpg + 0x084, 2u << 20 | 8u); /* RAW10 color bar payload */
	write_reg(tpg + 0x1cc, link->throttle); /* throttle, CamX skip_pattern */
	write_reg(tpg + TPG_IRQ_MASK, 1);
	/* One VC, frame interleave, lane count and PHY type, enable. */
	write_reg(tpg + TPG_CTRL, (link->lanes - 1u) << 4 | link->cphy << 3 | TPG_ENABLE);
}

static bool
cam_capture_pattern(vm_offset_t csid, vm_offset_t ife, vm_offset_t tpg,
    const struct tpg_link *link, bool *stopped)
{
	vm_offset_t wm = ife + IFE_WM_RDI0;
	cam_rdi_start(csid, wm, TPG_STRIDE, TPG_FRAME_BYTES, (uint32_t)IFE_IOVA, tpg_rx_cfg0(link), rx_capture(link->cphy));
	cam_tpg_start(tpg, link, TPG_WIDTH, TPG_HEIGHT);
	uint32_t tpg_started = read_reg(tpg + TPG_CTRL);
	uint32_t wm_started = read_reg(wm + WM_CFG);
	cam_log("cam_probe: %s: TPG ctrl %#x status %#x, CSID RX %#x RDI %#x, WM cfg %#x IOVA %#x\n",
	    link->name, tpg_started, read_reg(tpg + TPG_STATUS), read_reg(csid + CSID_RX_CFG0),
	    read_reg(csid + CSID_RDI_CFG0), wm_started, read_reg(wm + WM_ADDRESS));
	bool done = false;
	if (tpg_started != UINT32_MAX && (tpg_started & TPG_ENABLE) &&
	    wm_started != UINT32_MAX && (wm_started & WM_ENABLE)) {
		uint64_t deadline;
		clock_interval_to_deadline(500, NSEC_PER_MSEC, &deadline);
		do {
			uint32_t status = read_reg(csid + CSID_BUF_STATUS);
			done = status != UINT32_MAX && (status & RDI0_BUF_DONE);
			if (done || status == UINT32_MAX) {
				break;
			}
			spin_us(10);
		} while (mach_absolute_time() < deadline);
	}
	uint32_t packets = read_reg(csid + 0x240);
	uint32_t tpg_status = read_reg(tpg + TPG_STATUS);
	uint32_t rx_status = read_reg(csid + CSID_RX_STATUS);
	uint32_t misr[4];
	for (unsigned i = 0; i < 4; i++) {
		misr[i] = read_reg(csid + 0x230 + 4 * i);
	}
	/* Stop feeding the receiver immediately, then allow outstanding writes to drain. */
	write_reg(tpg + TPG_CTRL, 0);
	write_reg(csid + CSID_RDI_CTRL, 0);
	delay(40000);
	write_reg(wm + WM_CFG, 0);
	*stopped = poll_reg(tpg + TPG_CTRL, TPG_ENABLE, 0, 500) &&
	    poll_reg(wm + WM_CFG, WM_ENABLE, 0, 500);

	uint32_t violation = read_reg(ife + 0xc64);
	uint32_t overflow = read_reg(ife + 0xc68);
	uint32_t image_error = read_reg(ife + 0xc70);
	uint32_t crc_errors = read_reg(csid + 0x248);
	cam_log("cam_probe: %s, CSID buf %#x RDI %#x RX %#x top %#x CRC %u, TPG IRQ %#x\n",
	    done ? "FRAME DONE" : "NO FRAME", read_reg(csid + CSID_BUF_STATUS),
	    read_reg(csid + CSID_RDI_STATUS), read_reg(csid + CSID_RX_STATUS),
	    read_reg(csid + CSID_TOP_STATUS), crc_errors, read_reg(tpg + TPG_IRQ_STATUS));
	cam_log("cam_probe: IFE bus IRQ %#x/%#x violation %#x overflow %#x image %#x, WM address %#x\n",
	    read_reg(ife + 0xc28), read_reg(ife + 0xc2c), violation, overflow,
	    image_error, read_reg(wm + 0x70));
	/* CSID 680 RX capture registers (cam_ife_csid680.h). */
	cam_log("cam_probe: %s: CSID packets %u RX %#x, long %#x/%#x short %#x/%#x unmapped %#x C-PHY %#x ECC %#x, TPG status %#x\n",
	    link->name, packets, rx_status, read_reg(csid + 0x220), read_reg(csid + 0x224),
	    read_reg(csid + 0x218), read_reg(csid + 0x21c), read_reg(csid + 0x210),
	    read_reg(csid + 0x22c), read_reg(csid + 0x244), tpg_status);
	cam_log("cam_probe: %s: lane MISR %#x %#x %#x %#x\n", link->name, misr[0], misr[1], misr[2], misr[3]);

	write_reg(tpg + TPG_IRQ_MASK, 0);
	write_reg(tpg + TPG_IRQ_CLEAR, 1);
	write_reg(tpg + TPG_IRQ_CMD, 1);
	write_reg(tpg + TPG_RESET, 1);
	write_reg(csid + CSID_RDI_CFG0, 0);
	write_reg(csid + CSID_RX_CFG0, 0);
	write_reg(csid + CSID_RX_CFG1, 0);
	write_reg(csid + CSID_RX_CAPTURE, 0);
	write_reg(csid + CSID_RDI_MASK, 0);
	write_reg(csid + CSID_BUF_MASK, 0);
	write_reg(csid + CSID_RX_MASK, 0);
	return csid_reset(csid) && done && !violation && !overflow && !image_error && !crc_errors;
}

/* CPAS fast AHB first, then the TPG, CSID and IFE clock sources. */
static const uint32_t capture_sources[] = { 0x10018, 0x1104c, 0x13174, 0x11018 };

/* CPAS fast AHB, CSID core/RX, IFE fast AHB/core/CPAS. The separate
 * CPAS core AHB enable at 0x131f0 did not latch on the NE2213. */
static const uint32_t capture_gates[] = { 0x1316c, 0x1318c, 0x15100, 0x11048, 0x11030, 0x11038 };
/*
 * The IFE's ports of the camera's network, as the vendor's driver has them (cpastop_v680_110.h): the priority a port asks
 * for goes up as its buffer fills. A port left out keeps the reset's, the same however full it is: with the raw one alone
 * here, the pictures' (their full output is on IFE_UBWC, the smaller ones on IFE_LINEAR_STATS) waited behind the
 * processors, the GPU and the encoder, now and then for longer than their buffer lasts at 240 frames a second. The IFE's
 * overflow of write master 0 stopped the pixel path for good, and slow motion lost 1.8 s, some 425 frames, until the next session.
 * (The vendor's 0 for each port's MAXWR, no limit of its writes, is the reset's, and the register counts by itself.)
 */
static const struct {
	uint32_t reg, value;
} ife_qos[] = {
	{ 0x5230, 0x66665433 }, { 0x5234, 0x66666666 }, { 0x5238, 0x00001e30 }, { 0x5240, 0xffffff00 }, { 0x5248, 0x0000000f }, /* IFE_RDI_WR */
	{ 0x5830, 0x66665433 }, { 0x5834, 0x66666666 }, { 0x5838, 0x00001e30 }, { 0x5840, 0xffffff00 }, { 0x5848, 0x0000000f }, /* IFE_UBWC */
	{ 0x4030, 0x66665433 }, { 0x4034, 0x66666666 }, { 0x4038, 0x00001b30 }, { 0x4040, 0xffffff00 }, { 0x4048, 0x0000000f }, /* IFE_LINEAR_STATS */
	{ 0x4c30, 0x66665433 }, { 0x4c34, 0x66666666 }, { 0x4c38, 0x00001b30 }, { 0x4c40, 0xffffff00 }, { 0x4c48, 0x0000000f }, /* IFE_PDAF */
};

static bool
cam_pattern_run(bool *stopped)
{
	struct cam_probe cam = { 0 };
	struct hakios_cam_power power = { 0 };
	struct clock_source sources[sizeof(capture_sources) / sizeof(capture_sources[0])] = { 0 };
	uint32_t gates = 0, gdsc = 0;
	bool gdsc_changed = false;
	bool captured = false;
	const char *step = "MMIO mappings";
	cam.gcc = map_registers(GCC_PA, 0x1000);
	cam.camcc = map_registers(CAMCC_PA, CAMCC_SIZE);
	vm_offset_t cpas = map_registers(CPAS_PA, 0x1000);
	vm_offset_t camnoc = map_registers(CAMNOC_PA, CAMNOC_SIZE);
	vm_offset_t csid = map_registers(CSID_PA, 0x1000);
	vm_offset_t top = map_registers(CSID_TOP_PA, 0x1000);
	vm_offset_t ife = map_registers(IFE_PA, IFE_SIZE);
	vm_offset_t tpg = map_registers(TPG_PA, 0x1000);
	if (!cam.gcc || !cam.camcc || !cpas || !camnoc || !csid || !top || !ife || !tpg) {
		goto out;
	}
	step = "MMCX and camera NoC votes";
	cam_log("cam_probe: requesting %s\n", step);
	if (!hakios_cam_power_vote(&power, HAKIOS_RPMH_CAMERA, true)) {
		goto out;
	}
	step = "Titan camera clocks";
	if (!cam_clocks_up(&cam)) {
		goto out;
	}
	step = "capture clocks busy";
	for (unsigned i = 0; i < sizeof(capture_gates) / sizeof(capture_gates[0]); i++) {
		if (read_reg(cam.camcc + capture_gates[i]) & CLK_ENABLE) {
			goto out;
		}
	}
	step = "capture clock sources";
	cam_log("cam_probe: setting CSID, TPG and IFE sources to TCXO\n");
	for (unsigned i = 0; i < sizeof(capture_sources) / sizeof(capture_sources[0]); i++) {
		if (!source_acquire(cam.camcc + capture_sources[i], &sources[i])) {
			goto out;
		}
	}
	step = "IFE0 power domain";
	cam_log("cam_probe: starting %s\n", step);
	gdsc = read_reg(cam.camcc + IFE_GDSCR);
	if (gdsc == UINT32_MAX || (gdsc & GDSC_HW_CONTROL)) {
		goto out;
	}
	gdsc_changed = true;
	write_reg(cam.camcc + IFE_GDSCR, (gdsc & ~GDSC_COLLAPSE) | GDSC_RETAIN);
	if (!poll_reg(cam.camcc + IFE_GDSCR, GDSC_POWERED, GDSC_POWERED, 500)) {
		goto out;
	}
	step = "capture clock gates";
	cam_log("cam_probe: starting %s\n", step);
	if (!gates_acquire(cam.camcc, capture_gates, sizeof(capture_gates) / sizeof(capture_gates[0]), 0, &gates)) {
		goto out;
	}
	uint32_t camera = read_reg(cpas);
	cam_log("cam_probe: CPAS camera version %#x\n", camera);
	uint32_t csid_version = read_reg(csid);
	cam_log("cam_probe: CSID0 version %#x\n", csid_version);
	uint32_t tpg_version = read_reg(tpg);
	cam_log("cam_probe: TPG13 version %#x\n", tpg_version);
	uint32_t ife_bus = read_reg(ife + 0xc00);
	cam_log("cam_probe: camera %#x CPAS %#x, CSID %#x IFE bus %#x TPG %#x\n",
	    camera, read_reg(cpas + 4), csid_version, ife_bus, tpg_version);
	step = "capture block versions or active DMA";
	if (camera != 0x00060800 || !csid_version || csid_version == UINT32_MAX ||
	    !tpg_version || tpg_version == UINT32_MAX || !ife_bus || ife_bus == UINT32_MAX ||
	    (read_reg(ife + IFE_WM_RDI0 + WM_CFG) & WM_ENABLE) ||
	    (read_reg(tpg + TPG_CTRL) & TPG_ENABLE) || (read_reg(csid + CSID_RDI_CFG0) & RDI_ENABLE)) {
		goto out;
	}
	step = "CSID reset";
	if (!csid_reset(csid)) {
		goto out;
	}
	uint32_t saved_route = read_reg(top);
	write_reg(top, 0x101); /* CSID0 to full IFE0 */
	uint32_t saved_qos[sizeof(ife_qos) / sizeof(ife_qos[0])];
	for (unsigned i = 0; i < sizeof(ife_qos) / sizeof(ife_qos[0]); i++) {
		saved_qos[i] = read_reg(camnoc + ife_qos[i].reg);
		write_reg(camnoc + ife_qos[i].reg, ife_qos[i].value);
	}
	step = "TPG through CSID0 and IFE0 RDI0";
	captured = cam_capture_pattern(csid, ife, tpg, &tpg_link, stopped);
	uint32_t noc_error = read_reg(camnoc + 0x2010);
	cam_log("cam_probe: CAMNOC fault %#x errvld %#x errlog %#x:%#x\n", read_reg(camnoc + 0x2248),
	    noc_error, read_reg(camnoc + 0x2024), read_reg(camnoc + 0x2020));
	captured = captured && !(noc_error & 1u);
	bool routing_restored = true;
	for (unsigned i = 0; i < sizeof(ife_qos) / sizeof(ife_qos[0]); i++) {
		write_reg(camnoc + ife_qos[i].reg, saved_qos[i]);
		routing_restored = (read_reg(camnoc + ife_qos[i].reg) == saved_qos[i]) && routing_restored;
	}
	write_reg(top, saved_route);
	captured = captured && routing_restored && read_reg(top) == saved_route;
out:
	if (!captured) {
		cam_log("cam_probe: capture failed at %s\n", step);
	}
	bool restored = gates_release(cam.camcc, capture_gates, sizeof(capture_gates) / sizeof(capture_gates[0]), gates);
	if (gdsc_changed) {
		uint32_t mask = GDSC_COLLAPSE | GDSC_RETAIN;
		write_reg(cam.camcc + IFE_GDSCR, (read_reg(cam.camcc + IFE_GDSCR) & ~mask) | (gdsc & mask));
		mask |= GDSC_POWERED;
		restored = poll_reg(cam.camcc + IFE_GDSCR, mask, gdsc & mask, 500) && restored;
	}
	for (unsigned i = sizeof(capture_sources) / sizeof(capture_sources[0]); i-- > 0;) {
		if (sources[i].changed) {
			restored = source_set(cam.camcc + capture_sources[i], sources[i].rate) && restored;
		}
	}
	restored = cam_restore(&cam) && restored;
	restored = hakios_cam_power_vote(&power, HAKIOS_RPMH_CAMERA, false) && restored;
	cam_log("cam_probe: TPG/WM stopped %u, clocks and power restore %s\n",
	    (unsigned)*stopped, restored ? "OK" : "FAILED");
	unmap_registers(tpg, 0x1000);
	unmap_registers(ife, IFE_SIZE);
	unmap_registers(top, 0x1000);
	unmap_registers(csid, 0x1000);
	unmap_registers(camnoc, CAMNOC_SIZE);
	unmap_registers(cpas, 0x1000);
	unmap_registers(cam.camcc, CAMCC_SIZE);
	unmap_registers(cam.gcc, 0x1000);
	return captured && restored && *stopped;
}

/* NCAMRAW1 is also understood by the reference RAW10 decoder. Source 1 is the TPG, 2 the sensor. */
struct ncam_header {
	char magic[8];
	uint32_t version, width, height, stride, bytes, data_type, bits, packing, source, valid;
	uint8_t padding[16];
};
_Static_assert(sizeof(struct ncam_header) == 64, "NCAMRAW1 header must be 64 bytes");

/*
 * Minor 0 is /dev/hakios-camera-tpg, minors 1-3 are /dev/hakios-camera-raw0-2, minors 4-6 are
 * level 5's /dev/hakios-camera-fd0-2, minors 7-9 its /dev/hakios-camera-full0-2 (both NV12), minors
 * 10-11 are unused (they were mode 0's). Each is published once, after the writer
 * has stopped and the DMA mapping is gone.
 */
#define CAM_FRAME_NODES 12
static struct {
	struct ncam_header header;
	vm_offset_t frame;
} cam_frames[CAM_FRAME_NODES];
static int cam_frames_major = -1;

static int
cam_frame_open(dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	unsigned n = (unsigned)minor(dev);
	return n < CAM_FRAME_NODES && __atomic_load_n(&cam_frames[n].frame, __ATOMIC_ACQUIRE) ? 0 : ENXIO;
}

static int
cam_frame_read(dev_t dev, struct uio *uio, __unused int flags)
{
	unsigned n = (unsigned)minor(dev);
	vm_offset_t frame = n < CAM_FRAME_NODES ? __atomic_load_n(&cam_frames[n].frame, __ATOMIC_ACQUIRE) : 0;
	off_t off = uio_offset(uio);
	if (!frame || off < 0) {
		return EINVAL;
	}
	const struct ncam_header *header = &cam_frames[n].header;
	if (off < (off_t)sizeof(*header)) {
		int bytes = (int)MIN(uio_resid(uio), (off_t)sizeof(*header) - off);
		int error = uiomove((caddr_t)header + off, bytes, uio);
		if (error || uio_resid(uio) == 0) {
			return error;
		}
		off = uio_offset(uio);
	}
	off -= (off_t)sizeof(*header);
	if (off >= header->bytes) {
		return 0;
	}
	return uiomove((caddr_t)(frame + off), (int)MIN(uio_resid(uio), (off_t)header->bytes - off), uio);
}

/* open and close with nothing to do (common's devices are typed: no nulldev) */
static int
cam_nothing(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw cam_frame_cdevsw = {
	.d_open = cam_frame_open,
	.d_close = cam_nothing,
	.d_read = cam_frame_read,
	.d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
};

static bool
cam_frame_publish(unsigned n, const char *name, vm_offset_t kva, uint32_t width, uint32_t height,
    uint32_t stride, uint32_t source)
{
	if (cam_frames_major < 0) {
		cam_frames_major = cdevsw_add(-1, &cam_frame_cdevsw);
		if (cam_frames_major < 0) {
			return false;
		}
	}
	cam_frames[n].header = (struct ncam_header){
		"NCAMRAW1", 1, width, height, stride, stride * height, DT_RAW10, 10, 1, source, 1, { 0 },
	};
	__atomic_store_n(&cam_frames[n].frame, kva, __ATOMIC_RELEASE);
	if (devfs_make_node(makedev(cam_frames_major, n), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0400, "%s", name)) {
		return true;
	}
	__atomic_store_n(&cam_frames[n].frame, 0, __ATOMIC_RELEASE);
	return false;
}

static bool
cam_frame_check(const uint8_t *data)
{
	unsigned changed = 0, distinct = 0;
	bool seen[256] = { 0 };
	for (unsigned i = 0; i < TPG_FRAME_BYTES; i++) {
		changed += data[i] != TPG_FILL;
		if (!seen[data[i]]) {
			seen[data[i]] = true;
			distinct++;
		}
	}
	/*
	 * Saturated RAW10 colour bars pack into only a few byte values, so check
	 * structure: vertical bars repeat every two rows (Bayer period), and a
	 * row holds more than one value.
	 */
	unsigned row_values = 0, mismatched_rows = 0;
	bool row_seen[256] = { 0 };
	for (unsigned i = 0; i < TPG_STRIDE; i++) {
		if (!row_seen[data[i]]) {
			row_seen[data[i]] = true;
			row_values++;
		}
	}
	for (unsigned row = 2; row < TPG_HEIGHT; row++) {
		mismatched_rows += memcmp(data + row * TPG_STRIDE, data + (row % 2) * TPG_STRIDE, TPG_STRIDE) != 0;
	}
	cam_log("cam_probe: TPG %ux%u packed RAW10 stride %u, %u/%u bytes changed, %u distinct, "
	    "%u in row 0, %u rows differ from rows 0/1\n",
	    TPG_WIDTH, TPG_HEIGHT, TPG_STRIDE, changed, TPG_FRAME_BYTES, distinct, row_values, mismatched_rows);
	return changed > TPG_FRAME_BYTES / 2 && row_values > 1 && mismatched_rows == 0;
}

static bool
cam_tpg_capture(void)
{
	vm_size_t size = round_page(2 * TPG_FRAME_BYTES);
	vm_offset_t kva;
	if (kmem_alloc_contig(kernel_map, &kva, size, 0, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		cam_log("cam_probe: level 2 FAIL (DMA buffer allocation)\n");
		return false;
	}

	uint64_t pa = kvtophys(kva);
	if (!pa) {
		cam_log("cam_probe: level 2 FAIL (DMA buffer physical address)\n");
		kmem_free(kernel_map, kva, size);
		return false;
	}

	struct hakios_smmu_context *ctx = hakios_smmu_claim(IFE_SID, IFE_SID_MASK,
	    IFE_IOVA, size, "camera IFE");
	if (!ctx) {
		cam_log("cam_probe: level 2 FAIL (IFE stream claim)\n");
		kmem_free(kernel_map, kva, size);
		return false;
	}

	int map_error = hakios_smmu_map(ctx, IFE_IOVA, pa, size,
	    HAKIOS_SMMU_READ | HAKIOS_SMMU_WRITE);
	bool stopped = true;
	bool captured = false;
	if (!map_error) {
		memset((void *)kva, TPG_FILL, size);
		flush_dcache64((addr64_t)pa, (unsigned)size, TRUE);
		captured = cam_pattern_run(&stopped);
		captured = hakios_smmu_faults(ctx) && captured;
	}
	int unmap_error = map_error ? 0 : hakios_smmu_unmap(ctx, IFE_IOVA, size);
	int release_error = hakios_smmu_release(ctx);
	cam_log("cam_probe: IFE SID %#x/%#x IOVA %#llx PA %#llx bytes %#lx: map %d, unmap %d, release %d\n",
	    IFE_SID, IFE_SID_MASK, IFE_IOVA, (unsigned long long)pa, (unsigned long)size,
	    map_error, unmap_error, release_error);

	if (captured && !unmap_error && !release_error) {
		flush_dcache64((addr64_t)pa, (unsigned)size, TRUE);
		if (cam_frame_check((const uint8_t *)kva)) {
			if (cam_frame_publish(0, "hakios-camera-tpg", kva, TPG_WIDTH, TPG_HEIGHT, TPG_STRIDE, 1)) {
				cam_log("cam_probe: level 2 PASS (TPG frame sanity and teardown, dump /dev/hakios-camera-tpg)\n");
				return true;
			}
			cam_log("cam_probe: could not publish TPG frame\n");
		}
	}
	/* Retain the backing if the writer or its translations could still be live. */
	if (stopped && (!release_error || (!map_error && !unmap_error))) {
		kmem_free(kernel_map, kva, size);
	} else {
		cam_log("cam_probe: retaining DMA buffer after uncertain SMMU teardown\n");
	}
	cam_log("cam_probe: level 2 FAIL (TPG frame or teardown)\n");
	return false;
}

/* ---- level 3: IMX789 mode 1 over three-trio C-PHY on CSIPHY1, CSID0, IFE0 RDI0 ---- */

/*
 * The sensor tables are the stock module's (vendor data, not in the repository), read at run time from
 * fw/camera-imx789.tab of the small image (components/camera/tools/camsensor.py, "RWCTAB02": cam_tables_load()).
 * Mode 1 is the one this driver streams: 4000 x 3008 RAW10 over three C-PHY trios.
 */
#define CAM_TABLES_MODE    1u
static struct cam_reg cam_regs_pool[4096];
static unsigned cam_regs_used;
#define cam_init_regs           (wired->init_regs)
#define cam_mode_regs           (wired->mode_regs)
#define cam_holdon_regs         (wired->holdon_regs)
#define cam_holdoff_regs        (wired->holdoff_regs)
#define cam_init_count          (wired->init_count)
#define cam_mode_count          (wired->mode_count)
#define cam_holdon_count        (wired->holdon_count)
#define cam_holdoff_count       (wired->holdoff_count)
#define CAM_TABLES_MODULE       (cam_cur->file ? cam_cur->file : "camera-imx789.tab")
#define CAM_TABLES_SETTLE       (wired->settle)
#define CAM_TABLES_FRAME_LENGTH (cam_cur->frame_length)
#define CAM_TABLES_FPS_MILLI    (cam_cur->fps_milli)
#define RAW_WIDTH               (cam_cur->width)
#define RAW_HEIGHT              (cam_cur->height)
#define RAW_STRIDE              (cam_cur->stride)
#define RAW_FRAME_BYTES         (cam_cur->frame_bytes)
#define RAW_SLOTS          3u /* two consecutive frames, then a short exposure (or a late third frame) */
#define RAW_BYTES          (RAW_SLOTS * RAW_FRAME_BYTES)
#define RAW_BLACK          64u /* 10-bit pedestal, typical for Sony sensors; used only for the exposure ratio */
#define IMX789_FRAME_COUNT 0x0005u
#define IMX789_MODE_SELECT 0x0100u

/* the sensor's CSIPHY (csiphy-v2.1.0), 0x2000 apart from the SoC file's first */
#define CSIPHY1_PA         ((vm_offset_t)CAMERA.csiphy + 0x2000UL * WIRED->csiphy)
#define CSIPHY_SIZE        0x2000UL
#define CPHY_LANE_ENABLE   0x2au /* CPHY_LANE_0 | CPHY_LANE_1 | CPHY_LANE_2 (cam_csiphy_dev.h) for lane assign 0x210 */
#define DPHY_LANE_ENABLE_4 0xd5u /* DPHY_LANE_0..3 | DPHY_CLK_LN (cam_csiphy_dev.h) for 4-lane D-PHY 0x3210 */
#define DPHY_LANE_ENABLE_2 0x85u /* DPHY_LANE_0..1 | DPHY_CLK_LN (bit 7 = 0xe00) for 2-lane D-PHY 0x10 */
/* CSID 680 RX cfg0: (lanes - 1), lane map, phy_num = CSIPHY index + 1, bit 24 = C-PHY. */
#define SENSOR_RX_CFG0     ((wired->lanes - 1u) | (wired->lane_assign << 4) | ((WIRED->csiphy + 1u) << 20) | (wired->cphy ? (1u << 24) : 0u))

/*
 * Lucid EVO PLLs (camcc-waipio.c cam_cc_pll0_config / cam_cc_pll3_config, clk-alpha-pll.c
 * clk_lucid_evo_pll_configure and alpha_pll_lucid_evo_enable). PLL0: 19.2 MHz x 62.5 = 1200 MHz,
 * main 1200, even /2 600, odd /3 400. PLL3: 19.2 MHz x 45 = 864 MHz, even /2 432.
 */
#define PLL_MODE           0x00
#define PLL_OPMODE         0x04
#define PLL_L_VAL          0x10
#define PLL_ALPHA_VAL      0x14
#define PLL_USER_CTL       0x18
#define PLL_USER_CTL_U     0x1c
#define PLL_CONFIG_CTL     0x20
#define PLL_CONFIG_CTL_U   0x24
#define PLL_CONFIG_CTL_U1  0x28
#define PLL_OUTCTRL        (1u << 0)
#define PLL_RESET_N        (1u << 2)
#define PLL_LOCK_DET       (1u << 31)
#define PLL_OUT_MASK       7u
#define PLL_VOTE_RUN       (1u << 25)
static const struct cam_pll {
	const char *name;
	uint32_t offset, l, cal_l, alpha, config, config_u, config_u1, user, user_u;
} cam_plls[] = {
	{ "PLL0", 0x0000, 0x3e, 0x44, 0x8000, 0x20485699, 0x00182261, 0x32aa299c, 0x00008400, 0x00000805 },
	{ "PLL3", 0x3000, 0x2d, 0x44, 0x0000, 0x20485699, 0x00182261, 0x32aa299c, 0x00000400, 0x00000805 },
};
/*
 * Level 5's pixel path: PLL3 at 1188 MHz (L 0x3d, alpha 0xe000), so IFE0 runs at 594 MHz from its
 * even output, camcc-waipio's next IFE rate above CamX's 586.5 MHz pixel vote for this mode.
 */
static const struct cam_pll pixel_plls[] = {
	{ "PLL0", 0x0000, 0x3e, 0x44, 0x8000, 0x20485699, 0x00182261, 0x32aa299c, 0x00008400, 0x00000805 },
	{ "PLL3", 0x3000, 0x3d, 0x44, 0xe000, 0x20485699, 0x00182261, 0x32aa299c, 0x00000400, 0x00000805 },
};
_Static_assert(sizeof(pixel_plls) == sizeof(cam_plls), "pixel_plls replaces cam_plls one for one");

/*
 * Sensor-path clock sources, RCG cfg = (2 * divider - 1) | source << 8 (camcc-waipio.c tables):
 * CPAS fast AHB at TCXO as in level 2; CPHY RX 400 MHz = PLL0 main / 3 and CSID 400 MHz = PLL0
 * main / 3 (the DT lowsvs rates); IFE0 432 MHz = PLL3 even; CSI1 PHY timer 400 MHz = PLL0 odd;
 * CAMNOC AXI 400 MHz = PLL0 odd for the 450 MB/s RAW10 stream (it was at TCXO for CCI).
 */
static struct {
	uint32_t cmd, rate;
} sensor_sources[] = {
	{ 0x10018, 0 }, { 0x1104c, 5u | 1u << 8 }, { 0x13174, 5u | 1u << 8 }, { 0x11018, 1u | 6u << 8 },
	{ 0x13194, 1u | 3u << 8 },
};
#define CSIPHY_TIMER_RATE  (1u | 3u << 8)
#define CAMNOC_AXI_SOURCE  4u /* index in sensor_sources: level 1 owns its saved rate */
/* Level 2's gates plus CSIPHY1 and its timer (live DT csiphy1 clocks). */
static const uint32_t sensor_gates[] = { 0x1316c, 0x1318c, 0x15100, 0x11048, 0x11030, 0x11038 };
static uint32_t lens_gates[2];          /* the wired sensor's CSIPHY and its timer (lens_wire()) */

/* csiphy_3ph_v2_1_0_reg trio 0 (cam_csiphy_2_1_0_hwreg.h); trios 1 and 2 are +0x400 and +0x800. */
#define PHY_SETTLE_LO      0x100u
#define PHY_SETTLE_HI      0x200u
static const struct {
	uint16_t addr;
	uint16_t data; /* or PHY_SETTLE_LO/HI */
	uint16_t delay_us;
} cphy_trio[] = {
	{ 0x268, 0xf1, 100 }, { 0x294, 0x08, 0 }, { 0x2f4, 0x00, 0 }, { 0x2f8, 0x00, 0 }, { 0x2fc, 0x00, 0 },
	{ 0x2f0, 0x00, 2 }, { 0x2f0, 0xef, 100 }, { 0x294, 0x09, 0 }, { 0x204, 0x00, 0 },
	{ 0x20c, PHY_SETTLE_LO, 0 }, { 0x208, PHY_SETTLE_HI, 0 }, { 0x210, 0x00, 0 }, { 0x2e4, 0x00, 0 },
	{ 0x2e8, 0x7f, 0 }, { 0x2ec, 0x7f, 0 }, { 0x218, 0x3e, 0 }, { 0x21c, 0x41, 0 }, { 0x220, 0x41, 0 },
	{ 0x224, 0x7f, 0 }, { 0x228, 0x00, 0 }, { 0x22c, 0x00, 0 }, { 0x264, 0x01, 0 }, { 0x244, 0xb2, 0 },
	{ 0x310, 0x35, 0 }, { 0x2bc, 0xd0, 0 }, { 0x270, 0x00, 0 }, { 0x230, 0x94, 0 }, { 0x234, 0x31, 0 },
	{ 0x238, 0x60, 0 }, { 0x23c, 0xa6, 0 }, { 0x258, 0x10, 0 }, { 0x254, 0x00, 0 }, { 0x25c, 0x04, 0 },
	{ 0x248, 0x00, 0 }, { 0x24c, 0x00, 0 }, { 0x240, 0x00, 0 }, { 0x260, 0xa8, 0 },
};
/*
 * data_rate_delta_table_2_1_0 (cam_csiphy_2_1_0_hwreg.h, the same in every OnePlus SM8450 branch):
 * the vendor driver takes the first entry whose bandwidth covers CamX's data rate, the output pixel
 * clock x 10 bits / 3 trios (the stock preview log: mode 2, "Datarate: 4432466666"). Mode 1 needs
 * 750.45 MHz -> 2.50 Gb/s, entry 0 (up to 2.736 Gb/s per trio, 1.2 GS/s); mode 0 needs 2106.51 MHz ->
 * 7.02 Gb/s, entry 7 (up to 7.524 Gb/s, 3.3 GS/s). Trio 2 also writes 0x108c; the DNP and auxiliary
 * entries are not written (data_rate_aux_mask starts at 0). The RX clock stays at 400 MHz for both
 * (get_clk_voting_dynamic: rate / 32 is under the lowsvs 400 MHz).
 */
struct cphy_rate {
	uint64_t bandwidth;
	uint8_t trio2_108c;
	struct {
		uint16_t addr;
		uint8_t data;
	} regs[7];
};
static const struct cphy_rate cphy_rate0 = { 2736000000ull, 0x0c, {
	{ 0x274, 0x07 }, { 0x278, 0x70 }, { 0x288, 0x00 }, { 0x28c, 0x11 }, { 0x26c, 0x10 }, { 0x290, 0x03 }, { 0x214, 0x10 },
} };
static const struct cphy_rate cphy_rate1 = { 3420000000ull, 0x03, {
	{ 0x274, 0x07 }, { 0x278, 0x4d }, { 0x288, 0x00 }, { 0x28c, 0x01 }, { 0x26c, 0x10 }, { 0x290, 0x03 }, { 0x214, 0x09 },
} };
static const struct cphy_rate cphy_rate4 = { 5358000000ull, 0x03, {
	{ 0x274, 0x07 }, { 0x278, 0x2e }, { 0x288, 0x00 }, { 0x28c, 0x01 }, { 0x26c, 0x10 }, { 0x290, 0x03 }, { 0x214, 0x01 },
} };
static const struct cphy_rate cphy_rate3 = { 4788000000ull, 0x03, {
	{ 0x274, 0x07 }, { 0x278, 0x32 }, { 0x288, 0x00 }, { 0x28c, 0x01 }, { 0x26c, 0x10 }, { 0x290, 0x03 }, { 0x214, 0x01 },
} };
static const struct cphy_rate __unused cphy_rate7 = { 7524000000ull, 0x03, {
	{ 0x274, 0x07 }, { 0x278, 0x1d }, { 0x288, 0x00 }, { 0x28c, 0x01 }, { 0x26c, 0x10 }, { 0x290, 0x02 }, { 0x214, 0x00 },
} };
static const uint8_t cphy_irq[] = { 0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff, 0xff, 0xef, 0xff, 0xff, 0xff };

static bool
pll_up(vm_offset_t camcc, const struct cam_pll *p, bool *ours)
{
	vm_offset_t b = camcc + p->offset;
	uint32_t mode = read_reg(b + PLL_MODE), user = read_reg(b + PLL_USER_CTL);
	cam_log("cam_probe: %s mode %#x opmode %#x user %#x L %#x\n", p->name, mode, read_reg(b + PLL_OPMODE),
	    user, read_reg(b + PLL_L_VAL));
	if (mode == UINT32_MAX || (user & PLL_VOTE_RUN)) {
		return false;
	}
	if ((mode & PLL_OUTCTRL) && (mode & PLL_LOCK_DET)) {
		/* Someone else runs it; check that it runs at our rate before using it. */
		return (read_reg(b + PLL_L_VAL) & 0xffffu) == p->l && read_reg(b + PLL_ALPHA_VAL) == p->alpha &&
		       (user & 0xff00u) == (p->user & 0xff00u);
	}
	*ours = true;
	write_reg(b + PLL_L_VAL, p->cal_l << 16 | p->l);
	write_reg(b + PLL_ALPHA_VAL, p->alpha);
	write_reg(b + PLL_CONFIG_CTL, p->config);
	write_reg(b + PLL_CONFIG_CTL_U, p->config_u);
	write_reg(b + PLL_CONFIG_CTL_U1, p->config_u1);
	write_reg(b + PLL_USER_CTL, p->user);
	write_reg(b + PLL_USER_CTL_U, p->user_u);
	write_reg(b + PLL_MODE, read_reg(b + PLL_MODE) & ~PLL_OUTCTRL);
	write_reg(b + PLL_OPMODE, 0); /* standby */
	write_reg(b + PLL_MODE, read_reg(b + PLL_MODE) | PLL_RESET_N);
	write_reg(b + PLL_OPMODE, 1); /* run */
	if (!poll_reg(b + PLL_MODE, PLL_LOCK_DET, PLL_LOCK_DET, 200)) {
		cam_log("cam_probe: %s did not lock, mode %#x\n", p->name, read_reg(b + PLL_MODE));
		return false;
	}
	write_reg(b + PLL_USER_CTL, read_reg(b + PLL_USER_CTL) | PLL_OUT_MASK);
	write_reg(b + PLL_MODE, read_reg(b + PLL_MODE) | PLL_OUTCTRL);
	cam_log("cam_probe: %s locked, mode %#x user %#x\n", p->name, read_reg(b + PLL_MODE), read_reg(b + PLL_USER_CTL));
	return true;
}

static void
pll_down(vm_offset_t camcc, const struct cam_pll *p)
{
	vm_offset_t b = camcc + p->offset;
	write_reg(b + PLL_MODE, read_reg(b + PLL_MODE) & ~PLL_OUTCTRL);
	write_reg(b + PLL_USER_CTL, read_reg(b + PLL_USER_CTL) & ~PLL_OUT_MASK);
	write_reg(b + PLL_OPMODE, 0);
}

/*
 * cam_csiphy_core.c CAM_START_DEV for one three-trio C-PHY device: reset enter, common data,
 * config_dev (common registers with the lane enable, data rate entry 0, the 37 three-phase
 * registers of each trio), IRQ configuration, release from reset (0x1000 = 0x0e, 3048 us).
 * The vendor writes the common DEFAULT_PARAMS into every CSIPHY (rgltr-enable-sync); only
 * CSIPHY1 is clocked here, so only CSIPHY1 is written. The settle value is the module's
 * count (the vendor driver divides CamX's settle time by 200000000 to get it back).
 */
static __unused void
csiphy_start_rate(vm_offset_t phy, unsigned settle, const struct cphy_rate *rate)
{
	write_reg(phy + 0x1014, 0);
	write_reg(phy + 0x1000, 1);
	spin_us(1);
	write_reg(phy + 0x1084, 0x00);
	write_reg(phy + 0x1018, 0x01);
	write_reg(phy + 0x101c, 0x7a);
	write_reg(phy + 0x1014, CPHY_LANE_ENABLE);
	write_reg(phy + 0x1084, 0x00);
	write_reg(phy + 0x1018, 0x01);
	write_reg(phy + 0x101c, 0x7a);
	for (uint32_t t = 0; t < 3; t++) {
		for (unsigned i = 0; i < sizeof(rate->regs) / sizeof(rate->regs[0]); i++) {
			write_reg(phy + 0x400 * t + rate->regs[i].addr, rate->regs[i].data);
		}
	}
	write_reg(phy + 0x108c, rate->trio2_108c);
	for (uint32_t t = 0; t < 3; t++) {
		for (unsigned i = 0; i < sizeof(cphy_trio) / sizeof(cphy_trio[0]); i++) {
			uint32_t v = cphy_trio[i].data;
			v = v == PHY_SETTLE_LO ? (settle & 0xffu) : v == PHY_SETTLE_HI ? ((settle >> 8) & 0xffu) : v;
			write_reg(phy + 0x400 * t + cphy_trio[i].addr, v);
			unsigned wait = cphy_trio[i].delay_us;
			if (t == 2 && i == sizeof(cphy_trio) / sizeof(cphy_trio[0]) - 1) {
				wait = 100; /* the third trio's last entry carries 0x64 us */
			}
			if (wait) {
				spin_us(wait);
			}
		}
	}
	for (unsigned i = 0; i < sizeof(cphy_irq); i++) {
		write_reg(phy + 0x102c + 4 * i, cphy_irq[i]);
	}
	spin_us(100);
	write_reg(phy + 0x1000, 0x0e);
	spin_us(3048);
	cam_log("cam_probe: CSIPHY1 settle %u, rate entry %llu Mb/s, lanes %#x, trio status %#x %#x %#x (0 or 8 is normal)\n",
	    settle, rate->bandwidth / 1000000, read_reg(phy + 0x1014), read_reg(phy + 0x358) & 0x1f, read_reg(phy + 0x758) & 0x1f,
	    read_reg(phy + 0xb58) & 0x1f);
}

/* csiphy_2ph_v2_1_0_reg data lane (+0x000/+0x400/+0x800/+0xC00) and clock lane (+0xE00), skipping DNP & skew-cal. */
static const struct {
	uint16_t addr;
	uint16_t data;
	uint16_t delay_us;
} dphy_data_lane[] = {
	{ 0x94, 0x00, 0 }, { 0xa0, 0x00, 0 }, { 0x90, 0x0f, 0 }, { 0x98, 0x08, 0 },
	{ 0x94, 0x07, 1 }, { 0x30, 0x00, 0 }, { 0x00, 0x8e, 0 }, { 0x38, 0xfe, 0 },
	{ 0x2c, 0x01, 0 }, { 0x34, 0x0f, 0 }, { 0x1c, 0x0a, 0 }, { 0x14, 0x60, 0 },
	{ 0x3c, 0xb8, 0 }, { 0x04, 0x0c, 0 }, { 0x20, 0x00, 0 }, { 0x08, PHY_SETTLE_LO, 0 },
	{ 0x10, 0x52, 0 },
}, dphy_clk_lane[] = {
	{ 0x94, 0x00, 0 }, { 0xa0, 0x00, 0 }, { 0x90, 0x0f, 0 }, { 0x98, 0x08, 0 },
	{ 0x94, 0x07, 1 }, { 0x30, 0x00, 0 }, { 0x28, 0x04, 0 }, { 0x00, 0x80, 0 },
	{ 0x0c, 0xff, 0 }, { 0x38, 0x1f, 0 }, { 0x2c, 0x01, 0 }, { 0x34, 0x0f, 0 },
	{ 0x1c, 0x0a, 0 }, { 0x14, 0x60, 0 }, { 0x3c, 0xb8, 0 }, { 0x04, 0x0c, 0 },
	{ 0x20, 0x00, 0 }, { 0x08, PHY_SETTLE_LO, 0 }, { 0x10, 0x52, 0 },
};

static void
csiphy_start_dphy(vm_offset_t phy, unsigned settle)
{
	uint32_t lanes = wired->lanes == 2 ? 2u : 4u;
	uint32_t lane_en = lanes == 2 ? DPHY_LANE_ENABLE_2 : DPHY_LANE_ENABLE_4;
	write_reg(phy + 0x1014, 0);
	write_reg(phy + 0x1000, 1);
	spin_us(1);
	write_reg(phy + 0x1084, 0x00);
	write_reg(phy + 0x1018, 0x01);
	write_reg(phy + 0x101c, 0x7a);
	write_reg(phy + 0x1014, lane_en);
	write_reg(phy + 0x1084, 0x00);
	write_reg(phy + 0x1018, 0x01);
	write_reg(phy + 0x101c, 0x7a);
	for (uint32_t lane = 0; lane < lanes; lane++) {
		for (unsigned i = 0; i < sizeof(dphy_data_lane) / sizeof(dphy_data_lane[0]); i++) {
			uint32_t v = dphy_data_lane[i].data == PHY_SETTLE_LO ? (settle & 0xffu) : dphy_data_lane[i].data;
			write_reg(phy + 0x400u * lane + dphy_data_lane[i].addr, v);
			if (dphy_data_lane[i].delay_us) {
				spin_us(dphy_data_lane[i].delay_us);
			}
		}
	}
	for (unsigned i = 0; i < sizeof(dphy_clk_lane) / sizeof(dphy_clk_lane[0]); i++) {
		uint32_t v = dphy_clk_lane[i].data == PHY_SETTLE_LO ? (settle & 0xffu) : dphy_clk_lane[i].data;
		write_reg(phy + 0xe00u + dphy_clk_lane[i].addr, v);
		if (dphy_clk_lane[i].delay_us) {
			spin_us(dphy_clk_lane[i].delay_us);
		}
	}
	for (unsigned i = 0; i < sizeof(cphy_irq); i++) {
		write_reg(phy + 0x102c + 4 * i, cphy_irq[i]);
	}
	spin_us(100);
	write_reg(phy + 0x1000, 0x02); /* CSIPHY_2PH_REGS reset exit */
	spin_us(100);
	cam_log("cam_probe: CSIPHY%u %u-lane D-PHY settle %u, lanes %#x\n", (unsigned)WIRED->csiphy, lanes, settle, read_reg(phy + 0x1014));
}

static __unused void
csiphy_start(vm_offset_t phy, unsigned settle)
{
	if (wired->cphy) {
		static const struct cphy_rate *const rates[] = { &cphy_rate0, &cphy_rate1, &cphy_rate3, &cphy_rate4 };
		const uint64_t link = (uint64_t)wired->modes[wired->mode].pixel_clock * 10u / 3u;
		unsigned r = 0;

		while (r + 1 < sizeof(rates) / sizeof(rates[0]) && rates[r]->bandwidth < link) {
			r++;
		}
		csiphy_start_rate(phy, settle, rates[r]);
	} else {
		csiphy_start_dphy(phy, settle);
	}
}

/* cam_csiphy_reset, prgm_cmn_data(reset) and cphy_irq_disable. */
static void
csiphy_stop(vm_offset_t phy)
{
	write_reg(phy + 0x1014, 0);
	write_reg(phy + 0x1000, 1);
	spin_us(1);
	write_reg(phy + 0x1084, 0);
	write_reg(phy + 0x1018, 0);
	write_reg(phy + 0x101c, 0);
	for (unsigned i = 0; i < sizeof(cphy_irq); i++) {
		write_reg(phy + 0x102c + 4 * i, 0);
	}
}

static __unused void
csiphy_status(vm_offset_t phy, const char *when)
{
	for (uint32_t t = 0; t < 3; t++) {
		vm_offset_t b = phy + 0x340 + 0x400 * t;
		cam_log("cam_probe: CSIPHY1 trio %u %s: %#x %#x %#x %#x %#x %#x %#x %#x\n", t, when, read_reg(b),
		    read_reg(b + 4), read_reg(b + 8), read_reg(b + 12), read_reg(b + 16), read_reg(b + 20),
		    read_reg(b + 24), read_reg(b + 28));
	}
	cam_log("cam_probe: CSIPHY1 IRQ status %#x %#x %#x %#x\n", read_reg(phy + 0x10b0), read_reg(phy + 0x10b4),
	    read_reg(phy + 0x10b8), read_reg(phy + 0x10bc));
}

/* One queue-1 transaction on the active sensor's CCI master; the status word, or 0 if the queue was busy. */
static uint32_t
cci_run(vm_offset_t cci, const uint32_t *commands, unsigned count, uint32_t done)
{
	if (read_reg(cci + CCI_M_Q1_COUNT)) {
		return 0;
	}
	cci_clear(cci, CCI_MASK_0);
	for (unsigned i = 0; i < count; i++) {
		write_reg(cci + CCI_M_Q1_LOAD, commands[i]);
	}
	write_reg(cci + CCI_M_Q1_EXEC, read_reg(cci + CCI_M_Q1_COUNT));
	write_reg(cci + CCI_START, CCI_M_Q1_START);
	/*
	 * Spin on the clock, not delay(1): each delay(1) took far longer than a microsecond, so a
	 * 0.4 ms write cost about 9 ms (level 4: 486 table writes in 4.6 s).
	 */
	uint32_t status = 0;
	uint64_t deadline;
	nanoseconds_to_absolutetime((uint64_t)CCI_TIMEOUT_US * NSEC_PER_USEC, &deadline);
	deadline += mach_absolute_time();
	do {
		status = read_reg(cci + CCI_IRQ_STATUS_0);
		if (status & (done | CCI_M_ERROR)) {
			break;
		}
	} while (mach_absolute_time() < deadline);
	return status;
}

static bool
cci_recover(vm_offset_t cci, uint32_t status)
{
	cci_clear(cci, status);
	write_reg(cci + CCI_HALT, CCI_M_HALT_REQ);
	(void)poll_reg(cci + CCI_IRQ_STATUS_0, CCI_M_HALT_ACK, CCI_M_HALT_ACK, CCI_TIMEOUT_US);
	if (!cci_reset(cci, false)) {
		return false;
	}
	cci_timing(cci);
	return true;
}

/* Word address, byte data, as i2c-qcom-cci.c cci_i2c_write: SET_PARAM, WRITE, REPORT. */
static bool
cci_write8(vm_offset_t cci, uint16_t reg, uint8_t value)
{
	uint8_t slave7 = wired->slave7 ? wired->slave7 : 0x1au;
	const uint32_t commands[] = {
		1u | (uint32_t)slave7 << 4,
		9u | 3u << 4 | (uint32_t)(reg >> 8) << 8 | (uint32_t)(reg & 0xffu) << 16 | (uint32_t)value << 24,
		8u | 1u << 8,
	};
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		uint32_t status = cci_run(cci, commands, 3, CCI_M_Q1_REPORT);
		if ((status & (CCI_M_Q1_REPORT | CCI_M_ERROR)) == CCI_M_Q1_REPORT) {
			cci_clear(cci, status);
			return true;
		}
		cam_log("cam_probe: CCI%u M%u write 0x%04x = 0x%02x attempt %u, IRQ status %#x\n",
		    (unsigned)WIRED->cci, CCI_M, reg, value, attempt + 1, status);
		if (!cci_recover(cci, status)) {
			return false;
		}
	}
	return false;
}

static __unused bool
cci_read8(vm_offset_t cci, uint16_t reg, uint8_t *value)
{
	uint8_t slave7 = wired->slave7 ? wired->slave7 : 0x1au;
	const uint32_t commands[] = {
		1u | (uint32_t)slave7 << 4, 6, 0xbu | 2u << 4 | (uint32_t)(reg >> 8) << 8 | (uint32_t)(reg & 0xffu) << 16, 0xau | 1u << 4, 7,
	};
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		uint32_t status = cci_run(cci, commands, 5, CCI_M_READ_DONE);
		uint32_t words = read_reg(cci + CCI_M_READ_LEVEL);
		if ((status & (CCI_M_READ_DONE | CCI_M_ERROR)) == CCI_M_READ_DONE && words >= 1) {
			uint32_t data = read_reg(cci + CCI_M_READ_DATA);
			for (uint32_t i = 1; i < words && i < 16; i++) {
				(void)read_reg(cci + CCI_M_READ_DATA);
			}
			cci_clear(cci, status);
			*value = (uint8_t)(data >> 8);
			return true;
		}
		if (!cci_recover(cci, status)) {
			return false;
		}
	}
	return false;
}

static bool cci_dev_write(vm_offset_t cci, uint8_t slave, const uint8_t *bytes, unsigned n);

static bool
cci_write16(vm_offset_t cci, uint16_t reg, uint16_t value)
{
	uint8_t slave7 = wired->slave7 ? wired->slave7 : 0x1au;
	const uint8_t bytes[4] = {
		(uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu),
		(uint8_t)(value >> 8), (uint8_t)(value & 0xffu),
	};
	if (cci_dev_write(cci, slave7, bytes, 4)) {
		return true;
	}
	cam_log("cam_probe: CCI%u M%u write16 0x%04x = 0x%04x failed\n",
	    (unsigned)WIRED->cci, CCI_M, reg, value);
	return false;
}

static __unused bool
cci_table(vm_offset_t cci, const struct cam_reg *regs, unsigned count, const char *name)
{
	for (unsigned i = 0; i < count; i++) {
		bool ok = regs[i].data_bytes == 2 ? cci_write16(cci, regs[i].addr, regs[i].data) :
		    cci_write8(cci, regs[i].addr, (uint8_t)regs[i].data);
		if (!ok) {
			cam_log("cam_probe: %s %s write %u/%u (0x%04x = 0x%04x, %ub) failed\n", WIRED->chip, name, i + 1, count,
			    regs[i].addr, regs[i].data, (unsigned)regs[i].data_bytes);
			return false;
		}
		if (regs[i].delay_us) {
			spin_us(regs[i].delay_us);
		}
	}
	return true;
}

/*
 * A sensor mounted upside down that turns its picture itself, by reading it from the other corner: SMIA's 0x0101, both ways
 * flipped, as stock's own tables have it for the IMX789 and the S5KJN1. The first colour is then the last one's.
 */
static bool
sensor_turns(unsigned idx)
{
	const struct hakios_camera_sensor *w = &hakios_board()->cameras.sensors[idx];

	return w->upside_down && strcmp(w->chip, "IMX615") == 0;
}

static __unused bool
sensor_turn(vm_offset_t cci)
{
	return !sensor_turns(wired_sensor) || cci_write8(cci, 0x0101, 3);
}

static bool
sensor_stream_set(vm_offset_t cci, bool on)
{
	const struct cam_reg *regs = on ? wired->on_regs : wired->off_regs;
	unsigned count = on ? wired->on_count : wired->off_count;
	if (regs && count > 0) {
		return cci_table(cci, regs, count, on ? "stream on" : "stream off");
	}
	return cci_write8(cci, IMX789_MODE_SELECT, on ? 1u : 0u);
}

/*
 * Other devices on the active CCI master (7-bit addresses): write up to 7 bytes (register address first);
 * read up to 8 bytes after a register address of 1 or 2 bytes. As i2c-qcom-cci.c: the read FIFO's
 * first byte is the slave's, then the data.
 */
static bool
cci_dev_write(vm_offset_t cci, uint8_t slave, const uint8_t *bytes, unsigned n)
{
	uint32_t commands[4] = { 1u | (uint32_t)slave << 4, 9u | n << 4 };
	unsigned count;
	if (n == 0 || n > 7) {
		return false;
	}
	for (unsigned i = 0; i < n; i++) {
		unsigned at = i + 1; /* byte position after the command byte */
		commands[1 + at / 4] |= (uint32_t)bytes[i] << (8 * (at % 4));
	}
	count = n > 3 ? 3 : 2;
	commands[count++] = 8u | 1u << 8; /* REPORT */
	for (unsigned attempt = 0; attempt < 2; attempt++) {
		uint32_t status = cci_run(cci, commands, count, CCI_M_Q1_REPORT);
		if ((status & (CCI_M_Q1_REPORT | CCI_M_ERROR)) == CCI_M_Q1_REPORT) {
			cci_clear(cci, status);
			return true;
		}
		if (!cci_recover(cci, status)) {
			return false;
		}
	}
	return false;
}

static bool
cci_dev_read(vm_offset_t cci, uint8_t slave, uint16_t reg, unsigned reg_bytes, uint8_t *out, unsigned n)
{
	uint32_t address = reg_bytes == 2 ? (uint32_t)(reg >> 8) << 8 | (uint32_t)(reg & 0xffu) << 16 : (uint32_t)(reg & 0xffu) << 8;
	const uint32_t commands[] = { 1u | (uint32_t)slave << 4, 6, 0xbu | reg_bytes << 4 | address, 0xau | n << 4, 7 };
	if (n == 0 || n > 8 || reg_bytes < 1 || reg_bytes > 2) {
		return false;
	}
	for (unsigned attempt = 0; attempt < 2; attempt++) {
		uint32_t status = cci_run(cci, commands, 5, CCI_M_READ_DONE);
		uint32_t words = read_reg(cci + CCI_M_READ_LEVEL);
		if ((status & (CCI_M_READ_DONE | CCI_M_ERROR)) == CCI_M_READ_DONE && words * 4 >= n + 1) {
			unsigned got = 0;
			for (uint32_t w = 0; w < words && w < 16; w++) {
				uint32_t data = read_reg(cci + CCI_M_READ_DATA);
				for (unsigned b = 0; b < 4; b++) {
					unsigned at = w * 4 + b;
					if (at >= 1 && got < n) {
						out[got++] = (uint8_t)(data >> (8 * b));
					}
				}
			}
			cci_clear(cci, status);
			return got == n;
		}
		if (!cci_recover(cci, status)) {
			return false;
		}
	}
	return false;
}

/*
 * The rear main camera's lens: the AK7377 voice-coil driver at 0x18 (7-bit 0x0c) on CCI0 master 0
 * next to the IMX789. The sequences are the stock module file's (com.qti.sensormodule.waipio.
 * semco_imx789_MP.bin, actuator imx789_ak7377): init writes 0x02 = 0x40, 1 ms, 0x02 = 0x00, 1 ms; a
 * move writes the ten-bit code shifted left by 6 as a big-endian word at register 0x00; its tuning
 * starts the lens at code 400. Its supplies (VIO, VAF) are on with the sensor's. Frames give the
 * code itself as the lens's place (0, the furthest, to 1023); focus is found by contrast
 * (camera_device.c), so no AF calibration is used: CamX takes the codes from the LC898128 OIS's data
 * (its calibration buffer is that chip's 0x1c00 and 0x2400 areas, then the EEPROM), and plain register
 * reads there give the same 8 bytes at every address. The lens is walked up to its start and, at the
 * end, down to 0 in steps (the module has no park table), then the chip is put in standby.
 *
 * The module's P24C128E EEPROM (0xa0, 7-bit 0x50) is read once: its first 256 bytes are in
 * kern.hakios.cam_eeprom (from 0x04, the PDAF gain map's 17 x 13), for the colour work to come.
 */
#define AF_SLAVE        ((uint8_t)(strcmp(WIRED->chip, "OV08A10") == 0 ? 0x0fu : 0x0cu))
#define AF_OIS_SLAVE    0x24
#define AF_START_CODE   400u
#define AF_STEP         48u

#define OIS_REG_SERVO_CTRL  0xF010u /* 0x03 = Servo ON (center), 0x00 = Servo OFF (park) */
#define OIS_REG_OIS_CTRL    0xF012u /* 0x01 = OIS ON, 0x00 = OIS OFF */
#define OIS_REG_MODE        0xF013u /* 0x01 = Still mode, 0x00 = Movie mode */
#define OIS_REG_GYRO_INIT   0xF015u /* gyro vendor/type select (0 on NE2213) */
#define OIS_REG_BOOT_DONE   0xF017u /* 0x01 = master OIS post-init (Download124Or128FW) */
#define OIS_REG_STATUS      0xF100u /* 0x00000000 = ready */
#define OIS_REG_FW_VER0     0x8000u
#define OIS_REG_FW_VER1     0x8004u
#define OIS_REG_GYRO_X      0x0220u
#define OIS_REG_GYRO_Y      0x0224u

static bool af_ois_eeprom_read;
static struct hakios_cam_rail ois_rail;
static bool ois_rail_held;
static bool ois_active, ois_still;      /* (still: servo on, no stabilization) */
static uint32_t cam_eeprom_at = UINT32_MAX;
static char cam_eeprom_hex[2 * 0x700 + 24] = "";
static char cam_module_light[200] = "";
static uint32_t cam_test_pattern;
static char af_ois_eeprom_hex[2 * 0x100 + 1] = "";
static char af_cal_str[128] = "";
static char ois_status_str[96] = "idle";
static uint32_t af_start_code = AF_START_CODE;
SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, cam_eeprom_at, CTLFLAG_RW | CTLFLAG_LOCKED, &cam_eeprom_at, 0,
    "the next session's camera: read 0x700 bytes of its module's EEPROM from here (~0: read, or none)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cam_eeprom, CTLFLAG_RD | CTLFLAG_LOCKED, cam_eeprom_hex, 0,
    "what cam_eeprom_at read: the camera's chip, the place, hex");
SYSCTL_UINT(_kern_hakios, OID_AUTO, cam_test_pattern, CTLFLAG_RW | CTLFLAG_LOCKED, &cam_test_pattern, 0,
    "from the next session on the sensor's own picture, not the room's: 1 one colour (R 400 G 500 B 200), 2 colour bars, 0 none");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cam_module_light, CTLFLAG_RD | CTLFLAG_LOCKED, cam_module_light, 0,
    "each module's red and blue over green against its reference module's, by daylight and by a bulb, in 1/4096: CHIP r b r b;");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cam_ois_eeprom, CTLFLAG_RD | CTLFLAG_LOCKED, af_ois_eeprom_hex, 0,
    "the rear LC898128 OIS flash 0x1c00 first 256 bytes, hex");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cam_af_cal, CTLFLAG_RD | CTLFLAG_LOCKED, af_cal_str, 0,
    "calibrated rear AF travel bounds and factory codes from LC898128 flash");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cam_ois, CTLFLAG_RD | CTLFLAG_LOCKED, ois_status_str, 0,
    "rear LC898128 OIS state");

static bool
af_write_code(vm_offset_t cci, uint32_t code)
{
	code = MIN(code, 1023u);
	uint8_t out[3] = { 0x00, (uint8_t)(code << 6 >> 8), (uint8_t)(code << 6) };
	if (!cci_dev_write(cci, AF_SLAVE, out, 3)) {
		return false;
	}
	af_code = code;
	return true;
}

/* Walk the lens to code, a step at a time (thrown across its travel a lens knocks against its stop). */
static bool
af_walk(vm_offset_t cci, uint32_t code, uint32_t pause_us)
{
	while (af_code != code) {
		uint32_t next = af_code < code ? MIN(af_code + AF_STEP, code) : (af_code - code > AF_STEP ? af_code - AF_STEP : code);
		if (!af_write_code(cci, next)) {
			return false;
		}
		if (next != code) {
			spin_us(pause_us);
		}
	}
	return true;
}

static bool
ois_ram_write32(vm_offset_t cci, uint16_t reg, uint32_t val)
{
	uint8_t out[6] = {
		(uint8_t)(reg >> 8), (uint8_t)reg,
		(uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)val,
	};
	return cci_dev_write(cci, AF_OIS_SLAVE, out, 6);
}

static bool
ois_ram_read32(vm_offset_t cci, uint16_t reg, uint32_t *val)
{
	uint8_t in[4];
	if (!cci_dev_read(cci, AF_OIS_SLAVE, reg, 2, in, 4)) {
		return false;
	}
	*val = ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) | ((uint32_t)in[2] << 8) | in[3];
	return true;
}

static bool
ois_io_write32(vm_offset_t cci, uint32_t io_addr, uint32_t io_data)
{
	return ois_ram_write32(cci, 0xC000, io_addr) && ois_ram_write32(cci, 0xD000, io_data);
}

static bool
ois_io_read32(vm_offset_t cci, uint32_t io_addr, uint32_t *io_data)
{
	return ois_ram_write32(cci, 0xC000, io_addr) && ois_ram_read32(cci, 0xD000, io_data);
}

static bool
ois_flash_multi_read(vm_offset_t cci, uint32_t word_addr, uint32_t *out, unsigned count)
{
	if (count == 0 || count > 32 || word_addr > 0x3FFF) {
		return false;
	}
	if (!ois_io_write32(cci, 0xE07008, count - 1) ||
	    !ois_io_write32(cci, 0xE0700C, word_addr & 0x3FFF) ||
	    !ois_io_write32(cci, 0xE0701C, 0x00000000) ||
	    !ois_io_write32(cci, 0xE07010, 0x00000001)) {
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		if (!ois_io_read32(cci, 0xE07000, &out[i])) {
			return false;
		}
	}
	(void)ois_io_write32(cci, 0xE0701C, 0x00000002);
	return true;
}

/*
 * Read the first 256 bytes (64 x 32-bit words from USER_MAT 0x1c00) of the LC898128 OIS flash
 * (OnePlus oplus_cam_eeprom_core.c: EEPROM_FlashMultiRead over 0xC000/0xD000 on 7-bit 0x24).
 * Caller must already hold ldoi6 (cam_v_custom2, 2.8 V) and have confirmed LC898128 answers.
 */
static void
af_read_ois_eeprom_powered(vm_offset_t cci, unsigned waited_ms)
{
	if (af_ois_eeprom_read) {
		return;
	}
	af_ois_eeprom_read = true;
	uint32_t words[64];
	if (!ois_flash_multi_read(cci, 0x1c00, words, 32) ||
	    !ois_flash_multi_read(cci, 0x1c20, words + 32, 32)) {
		cam_log("cam_probe: focus: LC898128 flash read failed after %u ms\n", waited_ms);
		return;
	}
	uint8_t buf[0x100];
	for (unsigned i = 0; i < 64; i++) {
		buf[4 * i + 0] = (uint8_t)(words[i] & 0xffu);
		buf[4 * i + 1] = (uint8_t)((words[i] >> 8) & 0xffu);
		buf[4 * i + 2] = (uint8_t)((words[i] >> 16) & 0xffu);
		buf[4 * i + 3] = (uint8_t)((words[i] >> 24) & 0xffu);
	}
	for (unsigned i = 0; i < sizeof(buf); i++) {
		snprintf(af_ois_eeprom_hex + 2 * i, 3, "%02x", buf[i]);
	}
	uint16_t macro_code = (uint16_t)(buf[0x92] | (buf[0x93] << 8));
	uint16_t inf1_code = (uint16_t)(buf[0x94] | (buf[0x95] << 8));
	uint16_t mid_code = (uint16_t)(buf[0x96] | (buf[0x97] << 8));
	uint16_t inf2_code = (uint16_t)(buf[0x98] | (buf[0x99] << 8));
	uint8_t valid = buf[0x9a], csum = buf[0x9b];
	uint32_t sum = 0;
	for (unsigned i = 0x92; i <= 0x99; i++) {
		sum += buf[i];
	}
	uint16_t inf_min = MIN(inf1_code, inf2_code);
	if (valid == 0x01 && (sum % 255u) == csum &&
	    inf_min > 0 && inf_min < mid_code && mid_code < macro_code && macro_code < 1024) {
		uint32_t min_code = inf_min > 32 ? inf_min - 32 : 0;
		uint32_t max_code = MIN((uint32_t)macro_code + 48u, 1023u);
		af_start_code = mid_code;
		snprintf(af_cal_str, sizeof(af_cal_str),
		    "min=%u max=%u start=%u inf=%u inf2=%u mid=%u macro=%u",
		    min_code, max_code, af_start_code, inf1_code, inf2_code, mid_code, macro_code);
		cam_log("cam_probe: focus: LC898128 AF cal OK in %u ms: %s\n", waited_ms, af_cal_str);
	} else {
		cam_log("cam_probe: focus: LC898128 flash read OK in %u ms but AF cal invalid (valid=%#x csum=%#x/%#x codes=%u/%u/%u/%u)\n",
		    waited_ms, valid, csum, sum % 255u, inf1_code, inf2_code, mid_code, macro_code);
	}
}

static bool
ois_wait_ready(vm_offset_t cci, uint32_t *last_status)
{
	uint32_t st = 0xffffffffu;
	for (unsigned i = 0; i < 20; i++) {
		if (ois_ram_read32(cci, OIS_REG_STATUS, &st) && st == 0) {
			if (last_status) {
				*last_status = 0;
			}
			return true;
		}
		delay_for_interval(5, NSEC_PER_MSEC);
	}
	if (last_status) {
		*last_status = st;
	}
	return false;
}

/*
 * Power up the rear IMX789 LC898128 OIS controller (ldoi6 = 2.8 V, 7-bit CCI0 M0 slave 0x24),
 * read the one-time AF calibration flash, then engage Servo ON (center) + Still mode + OIS ON
 * (matches semco_imx789_MP.bin OISDriver centeringOnSettings/stillModeSettings/oisEnableSettings).
 */
static void
ois_power(void)
{
	if (strcmp(WIRED->chip, "IMX789") != 0) {
		return;
	}
	bzero(&ois_rail, sizeof(ois_rail));
	ois_rail_held = false;
	ois_active = false;
	int err = hakios_cam_rail_vote("ldoi6", 2800, -1, &ois_rail, true);
	if (err) {
		cam_log("cam_probe: ois: ldoi6 acquire failed (%d); continuing without OIS\n", err);
		snprintf(ois_status_str, sizeof(ois_status_str), "rail-err=%d", err);
		return;
	}
	ois_rail_held = true;
}

/* (ois_power() a while before: the chip starts by itself meanwhile) */
static void
ois_up(vm_offset_t cci)
{
	if (strcmp(WIRED->chip, "IMX789") != 0 || !ois_rail_held) {
		return;
	}
	uint32_t fw0 = 0, fw1 = 0, st = 0;
	unsigned waited_ms = 0;
	bool ready = false;
	for (unsigned i = 0; i < 150; i++) {
		delay_for_interval(2, NSEC_PER_MSEC);
		waited_ms += 2;
		if (ois_ram_read32(cci, OIS_REG_FW_VER0, &fw0) && fw0 != 0 && fw0 != 0xffffffffu) {
			ready = true;
			break;
		}
	}
	if (!ready) {
		cam_log("cam_probe: ois: LC898128 (0x24) did not answer after %u ms\n", waited_ms);
		snprintf(ois_status_str, sizeof(ois_status_str), "no-ack");
		goto fail;
	}
	(void)ois_ram_read32(cci, OIS_REG_FW_VER1, &fw1);
	af_read_ois_eeprom_powered(cci, waited_ms);
	/* Stock Download124Or128FW post-boot init: gyro type 0 -> 10 ms -> master enable 0xF017=1 */
	if (!ois_ram_write32(cci, OIS_REG_GYRO_INIT, 0x00000000u)) {
		cam_log("cam_probe: ois: LC898128 gyro init write failed (fw=%#x/%#x)\n", fw0, fw1);
		snprintf(ois_status_str, sizeof(ois_status_str), "gyro-init-err");
		goto fail;
	}
	delay_for_interval(10, NSEC_PER_MSEC);
	(void)ois_ram_write32(cci, OIS_REG_BOOT_DONE, 0x00000001u);
	if (!ois_wait_ready(cci, &st)) {
		cam_log("cam_probe: ois: LC898128 not ready after boot (fw=%#x/%#x 0xF100=%#x)\n", fw0, fw1, st);
		snprintf(ois_status_str, sizeof(ois_status_str), "boot-busy=%#x", st);
		goto fail;
	}
	/* Centering / Servo ON (X+Y) */
	if (!ois_ram_write32(cci, OIS_REG_SERVO_CTRL, 0x00000003u)) {
		cam_log("cam_probe: ois: LC898128 servo-on write failed\n");
		snprintf(ois_status_str, sizeof(ois_status_str), "servo-write-err");
		goto fail;
	}
	delay_for_interval(5, NSEC_PER_MSEC);
	if (!ois_wait_ready(cci, &st)) {
		cam_log("cam_probe: ois: LC898128 servo-on timeout (0xF100=%#x)\n", st);
		snprintf(ois_status_str, sizeof(ois_status_str), "servo-busy=%#x", st);
		goto fail;
	}
	/* Still mode + OIS stabilization ON */
	if (!ois_ram_write32(cci, OIS_REG_MODE, 0x00000001u) || !ois_wait_ready(cci, &st) ||
	    !ois_ram_write32(cci, OIS_REG_OIS_CTRL, 0x00000001u) || !ois_wait_ready(cci, &st)) {
		cam_log("cam_probe: ois: LC898128 enable failed (0xF100=%#x)\n", st);
		(void)ois_ram_write32(cci, OIS_REG_SERVO_CTRL, 0x00000000u);
		(void)ois_wait_ready(cci, NULL);
		snprintf(ois_status_str, sizeof(ois_status_str), "enable-err=%#x", st);
		goto fail;
	}
	uint32_t servo_rd = 0, ois_rd = 0, gx = 0, gy = 0;
	(void)ois_ram_read32(cci, OIS_REG_SERVO_CTRL, &servo_rd);
	(void)ois_ram_read32(cci, OIS_REG_OIS_CTRL, &ois_rd);
	(void)ois_ram_read32(cci, OIS_REG_GYRO_X, &gx);
	(void)ois_ram_read32(cci, OIS_REG_GYRO_Y, &gy);
	ois_active = true;
	ois_still = false;
	snprintf(ois_status_str, sizeof(ois_status_str), "active fw=%#x/%#x servo=%#x ois=%#x",
	    fw0, fw1, servo_rd, ois_rd);
	cam_log("cam_probe: ois: LC898128 up in %u ms (fw=%#x/%#x servo=%#x ois=%#x gyro=%#x/%#x)\n",
	    waited_ms, fw0, fw1, servo_rd, ois_rd, gx, gy);
	return;
fail:
	int err = hakios_cam_rail_vote("ldoi6", 2800, -1, &ois_rail, false);
	ois_rail_held = false;
	cam_log("cam_probe: ois: ldoi6 restore after init failure %d\n", err);
}

static bool stream_lens_still;          /* HAKIOS_CAMERA_STILL_LENS, until the last close */
extern void hakios_ssc_camera(bool on) __attribute__((weak));   /* (board/ssc.c: the frames' motion) */

/* The lens held in its middle, or moving against the hand, as it is wanted now: between two frames, when that changed. */
static void
ois_follow(vm_offset_t cci)
{
	const bool still = __atomic_load_n(&stream_lens_still, __ATOMIC_ACQUIRE);

	if (!ois_active || still == ois_still || strcmp(WIRED->chip, "IMX789") != 0) {
		return;
	}
	ois_still = still;
	bool written = ois_ram_write32(cci, OIS_REG_OIS_CTRL, still ? 0u : 1u);
	cam_log("cam_probe: ois: the lens %s%s\n", still ? "held in its middle" : "moves again", written ? "" : ": write failed");
	snprintf(ois_status_str, sizeof(ois_status_str), "active, %s%s", still ? "still" : "moving", written ? "" : " (write failed)");
}

static void
ois_park(vm_offset_t cci)
{
	if (!ois_rail_held || strcmp(WIRED->chip, "IMX789") != 0) {
		return;
	}
	bool ois_off = true, servo_off = true;
	if (ois_active && cci) {
		ois_off = ois_ram_write32(cci, OIS_REG_OIS_CTRL, 0x00000000u) && ois_wait_ready(cci, NULL);
		servo_off = ois_ram_write32(cci, OIS_REG_SERVO_CTRL, 0x00000000u) && ois_wait_ready(cci, NULL);
	}
	int err = hakios_cam_rail_vote("ldoi6", 2800, -1, &ois_rail, false);
	ois_rail_held = false;
	ois_active = false;
	snprintf(ois_status_str, sizeof(ois_status_str), "%s",
	    (ois_off && servo_off && err == 0) ? "parked" : "park-err");
	cam_log("cam_probe: ois: LC898128 parked (ois_off=%u servo_off=%u ldoi6_restore=%d)\n",
	    (unsigned)ois_off, (unsigned)servo_off, err);
}

/*
 * The module's EEPROM, for looking at: with kern.hakios.cam_eeprom_at set to a place in it, the next session of any
 * camera reads 0x700 bytes from there into kern.hakios.cam_eeprom (some 0.1 s, once), after the camera's chip.
 */
static void
cam_read_eeprom(vm_offset_t cci)
{
	const uint8_t slave = strcmp(WIRED->chip, "IMX615") == 0 ? 0x54 : 0x50;
	const uint32_t from = cam_eeprom_at;
	uint8_t data[8];

	if (from == UINT32_MAX) {
		return;
	}
	cam_eeprom_at = UINT32_MAX;
	int n = snprintf(cam_eeprom_hex, sizeof(cam_eeprom_hex), "%s@%x:", WIRED->chip, from & 0xffffu);
	for (unsigned at = 0; at < 0x700; at += 8) {
		if (!cci_dev_read(cci, slave, (uint16_t)(from + at), 2, data, 8)) {
			cam_log("cam_probe: the %s's EEPROM does not answer at %#x\n", WIRED->chip, from + at);
			break;
		}
		for (unsigned i = 0; i < 8; i++) {
			n += snprintf(cam_eeprom_hex + n, sizeof(cam_eeprom_hex) - (size_t)n, "%02x", data[i]);
		}
	}
}

/*
 * What the module's maker measured of its colours: up to three records at 0x20 of its EEPROM, from daylight to a bulb, each
 * R, Gr, Gb, B of a grey seen by this module and by the reference one the tuning is for, then 1 and the sum modulo 255.
 * (The IMX789's EEPROM has something else there.) Once a boot for each camera: 54 bytes, some 10 ms.
 */
static void
cam_read_module_light(vm_offset_t cci)
{
	const uint8_t slave = strcmp(WIRED->chip, "IMX615") == 0 ? 0x54 : 0x50;
	uint8_t data[56];
	uint32_t ratio[2][2] = { { 0 } };
	unsigned good = 0;

	if (wired->module_read || strcmp(WIRED->chip, "IMX789") == 0) {
		return;
	}
	wired->module_read = true;
	for (unsigned at = 0; at < sizeof(data); at += 8) {
		if (!cci_dev_read(cci, slave, (uint16_t)(0x20 + at), 2, data + at, 8)) {
			cam_log("cam_probe: the %s's EEPROM does not answer: its colours are the reference module's\n", WIRED->chip);
			return;
		}
	}
	for (unsigned record = 0; record < 3; record++) {
		const uint8_t *d = data + 18 * record;
		uint32_t v[8], sum = 0;

		for (unsigned i = 0; i < 8; i++) {
			v[i] = d[2 * i] | (uint32_t)d[2 * i + 1] << 8;
			sum += d[2 * i] + d[2 * i + 1];
		}
		if (d[16] != 1 || d[17] != sum % 255 || v[0] == 0 || v[3] == 0 || v[4] == 0 || v[7] == 0 || v[1] + v[2] == 0) {
			continue;
		}
		const uint64_t greens = (uint64_t)(v[5] + v[6]) * 4096;
		uint32_t red = (uint32_t)(greens * v[0] / ((uint64_t)v[4] * (v[1] + v[2])));
		uint32_t blue = (uint32_t)(greens * v[3] / ((uint64_t)v[7] * (v[1] + v[2])));

		if (red < 3277 || red > 4915 || blue < 3277 || blue > 4915) {
			continue;                       /* (a fifth off: not two of a kind) */
		}
		ratio[1][0] = red;
		ratio[1][1] = blue;
		if (good++ == 0) {
			ratio[0][0] = red;
			ratio[0][1] = blue;
		}
	}
	if (good < 2) {
		cam_log("cam_probe: the %s's EEPROM has no colours of the module\n", WIRED->chip);
		return;
	}
	size_t n = strlen(cam_module_light);
	snprintf(cam_module_light + n, sizeof(cam_module_light) - n, "%s %u %u %u %u;", WIRED->chip, ratio[0][0], ratio[0][1],
	    ratio[1][0], ratio[1][1]);
	cam_log("cam_probe: the %s against its reference module: red %u blue %u by daylight, red %u blue %u by a bulb, of 4096\n",
	    WIRED->chip, ratio[0][0], ratio[0][1], ratio[1][0], ratio[1][1]);
}

/* With the sensor up: the AK7377 out of standby and the lens at its starting code. */
static __unused void
af_up(vm_offset_t cci)
{
	static const uint8_t standby[2] = { 0x02, 0x40 }, active[2] = { 0x02, 0x00 };
	af_code = HAKIOS_CAMERA_NO_FOCUS;
	if (WIRED->focus_motor != HAKIOS_FOCUS_AK7377) {
		return;
	}
	if (!cci_dev_write(cci, AF_SLAVE, standby, 2)) {
		cam_log("cam_probe: focus: the AK7377 does not answer: no focus in this session\n");
		return;
	}
	spin_us(1000);
	if (!cci_dev_write(cci, AF_SLAVE, active, 2)) {
		cam_log("cam_probe: focus: the AK7377 stopped answering in its init\n");
		return;
	}
	spin_us(1000);
	af_code = 0; /* (at rest) */
	if (!af_walk(cci, af_start_code, 2000)) {
		cam_log("cam_probe: focus: the AK7377 stopped answering on the way to code %u\n", af_start_code);
		af_code = HAKIOS_CAMERA_NO_FOCUS;
		return;
	}
	cam_log("cam_probe: focus: AK7377 up, the lens at code %u\n", af_code);
}

static void
af_move(vm_offset_t cci, uint32_t code)
{
	if (af_code != HAKIOS_CAMERA_NO_FOCUS && MIN(code, 1023u) != af_code) {
		(void)af_write_code(cci, code);
	}
}

static void
af_park(vm_offset_t cci)
{
	static const uint8_t standby[2] = { 0x02, 0x40 };
	if (af_code != HAKIOS_CAMERA_NO_FOCUS) {
		uint32_t from = af_code;
		bool walked = af_walk(cci, 0, 5000);
		bool standby_ok = cci_dev_write(cci, AF_SLAVE, standby, 2);
		cam_log("cam_probe: focus: lens parked from code %u to %u%s, standby %s\n", from, af_code, walked ? "" : " (stopped answering)",
		    standby_ok ? "OK" : "FAILED");
	}
	af_code = HAKIOS_CAMERA_NO_FOCUS;
}

/* Map a wired, page-backed buffer through the IFE context: one PTE clean and one TLB sync for all of it. */
static int
map_buffer(struct hakios_smmu_context *ctx, uint64_t iova, vm_offset_t kva, vm_size_t size, vm_size_t *mapped)
{
	int error = hakios_smmu_map_kva(ctx, iova, kva, size, HAKIOS_SMMU_READ | HAKIOS_SMMU_WRITE);
	*mapped = error ? 0 : size;
	return error;
}

struct raw_stats {
	uint32_t written_permille, lo, hi;
	uint32_t mean[4]; /* 10-bit means of the 2x2 phases: row 0 col 0, row 0 col 1, row 1 col 0, row 1 col 1 */
};

static __unused void
raw_stats_geom(const uint8_t *frame, uint32_t width, uint32_t height, uint32_t stride, struct raw_stats *s)
{
	uint64_t changed = 0, bytes = (uint64_t)stride * height;
	for (uint64_t i = 0; i < bytes; i++) {
		changed += frame[i] != TPG_FILL;
	}
	s->written_permille = (uint32_t)(changed * 1000 / bytes);
	uint64_t sum[4] = { 0 };
	uint32_t n[4] = { 0 };
	s->lo = 1023;
	s->hi = 0;
	/* Every 16th row pair and every 8th five-byte group: about 190,000 samples in mode 1. */
	for (uint32_t row = 0; row + 1 < height; row += 16) {
		for (uint32_t r = 0; r < 2; r++) {
			const uint8_t *line = frame + (row + r) * stride;
			for (uint32_t g = 0; g < width / 4; g += 8) {
				const uint8_t *b = line + 5 * g;
				for (uint32_t k = 0; k < 4; k++) {
					uint32_t v = (uint32_t)b[k] << 2 | ((b[4] >> (2 * k)) & 3u);
					sum[2 * r + (k & 1)] += v;
					n[2 * r + (k & 1)]++;
					s->lo = MIN(s->lo, v);
					s->hi = MAX(s->hi, v);
				}
			}
		}
	}
	for (unsigned p = 0; p < 4; p++) {
		s->mean[p] = n[p] ? (uint32_t)(sum[p] / n[p]) : 0;
	}
}

static __unused void
raw_stats(const uint8_t *frame, struct raw_stats *s)
{
	raw_stats_geom(frame, RAW_WIDTH, RAW_HEIGHT, RAW_STRIDE, s);
}

/* Mean of a 64 x 64 pixel block, in 1/16 counts (all four Bayer phases). */
static __unused uint32_t
block_mean16(const uint8_t *frame, uint32_t row, uint32_t col)
{
	uint64_t sum = 0;
	for (uint32_t r = row; r < row + 64; r++) {
		const uint8_t *line = frame + r * RAW_STRIDE;
		for (uint32_t c = col; c < col + 64; c++) {
			const uint8_t *b = line + 5 * (c / 4);
			uint32_t k = c % 4;
			sum += (uint32_t)b[k] << 2 | ((b[4] >> (2 * k)) & 3u);
		}
	}
	return (uint32_t)(sum * 16 / (64 * 64));
}

static uint32_t
raw_mean(const struct raw_stats *s)
{
	return (s->mean[0] + s->mean[1] + s->mean[2] + s->mean[3]) / 4;
}

struct sensor_hw {
	vm_offset_t csid, ife, phy, cci, camnoc;
	bool phy_stays;                 /* the sensor runs on when the CSID is taken from it */
};

/* After the write master has stopped: CSID0's RX and RDI0 off, CSIPHY1 in reset, CSID0 reset. */
static bool
rdi_teardown(const struct sensor_hw *hw)
{
	write_reg(hw->csid + CSID_RDI_CFG0, 0);
	write_reg(hw->csid + CSID_RX_CFG0, 0);
	write_reg(hw->csid + CSID_RX_CFG1, 0);
	write_reg(hw->csid + CSID_RX_CAPTURE, 0);
	write_reg(hw->csid + CSID_RDI_MASK, 0);
	write_reg(hw->csid + CSID_BUF_MASK, 0);
	write_reg(hw->csid + CSID_RX_MASK, 0);
	if (!hw->phy_stays) {
		csiphy_stop(hw->phy);
	}
	return csid_reset(hw->csid);
}

/*
 * Arm RDI0 for frames frames into slot onward (each next buffer frame_incr further on: a frame
 * steps through the slots, 0 overwrites the slot), turn the sensor stream on, wait for the
 * buffer-done IRQs, halt RDI0 at the next frame boundary and turn the stream off.
 */
static __unused bool
sensor_capture_geom(const struct sensor_hw *hw, uint32_t iova, uint32_t stride, const struct cphy_rate *rate, unsigned frames,
    uint32_t frame_incr, unsigned settle, uint64_t intervals_ns[2], uint8_t counts[2], unsigned *done_count, bool *streaming)
{
	vm_offset_t wm = hw->ife + IFE_WM_RDI0;
	*done_count = 0;
	if (!csid_reset(hw->csid)) {
		cam_log("cam_probe: CSID reset before capture failed\n");
		return false;
	}
	csiphy_start_rate(hw->phy, settle, rate);
	cam_rdi_start(hw->csid, wm, stride, 0, iova, SENSOR_RX_CFG0, rx_capture(1));
	cam_log("cam_probe: sensor RX %#x RDI %#x, WM cfg %#x IOVA %#x incr %#x\n", read_reg(hw->csid + CSID_RX_CFG0),
	    read_reg(hw->csid + CSID_RDI_CFG0), read_reg(wm + WM_CFG), read_reg(wm + WM_ADDRESS), read_reg(wm + WM_FRAME_INCR));
	*streaming = true;
	bool on = cci_write8(hw->cci, IMX789_MODE_SELECT, 1);
	if (!on) {
		cam_log("cam_probe: IMX789 stream on failed\n");
	}
	uint64_t start = mach_absolute_time(), last = start, deadline;
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	while (on && *done_count < frames && mach_absolute_time() < deadline) {
		uint32_t status = read_reg(hw->csid + CSID_BUF_STATUS);
		if (status == UINT32_MAX) {
			break;
		}
		if (status & RDI0_BUF_DONE) {
			uint64_t now = mach_absolute_time();
			if (*done_count + 1 == frames) {
				write_reg(hw->csid + CSID_RDI_CTRL, 0); /* halt at the next frame boundary */
			} else {
				/*
				 * The write master takes one buffer per address update: without the next one it
				 * drops the frame (the first boot got one frame of two). Give it in the vertical
				 * blanking that follows buffer done (136 lines, about 1.4 ms in mode 1; 178 lines,
				 * about 0.96 ms in mode 0).
				 */
				write_reg(wm + WM_ADDRESS, iova + (*done_count + 1) * frame_incr);
				write_reg(hw->csid + CSID_RUP_AUP, 1u << 4 | 1u << 20);
			}
			write_reg(hw->csid + CSID_BUF_CLEAR, RDI0_BUF_DONE);
			write_reg(hw->csid + CSID_IRQ_CMD, 1);
			if (*done_count < 2) {
				absolutetime_to_nanoseconds(now - last, &intervals_ns[*done_count]);
			}
			last = now;
			(*done_count)++;
			/* The sensor's frame counter, read while it streams: after the first and the last frame. */
			if (*done_count == 1 || *done_count == frames) {
				(void)cci_read8(hw->cci, IMX789_FRAME_COUNT, &counts[*done_count == 1 ? 0 : 1]);
			}
			continue;
		}
		spin_us(10);
	}
	uint32_t packets = read_reg(hw->csid + 0x240), rx = read_reg(hw->csid + CSID_RX_STATUS);
	csiphy_status(hw->phy, "streaming");
	write_reg(hw->csid + CSID_RDI_CTRL, 0);
	if (cci_write8(hw->cci, IMX789_MODE_SELECT, 0)) {
		*streaming = false;
	}
	delay(40000);
	write_reg(wm + WM_CFG, 0);
	bool stopped = poll_reg(wm + WM_CFG, WM_ENABLE, 0, 500);
	uint32_t violation = read_reg(hw->ife + 0xc64), overflow = read_reg(hw->ife + 0xc68);
	uint32_t image_error = read_reg(hw->ife + 0xc70), crc = read_reg(hw->csid + 0x248);
	cam_log("cam_probe: settle %u: %u/%u frames, CSID buf %#x RDI %#x RX %#x top %#x, packets %u CRC %u ECC %#x\n",
	    settle, *done_count, frames, read_reg(hw->csid + CSID_BUF_STATUS), read_reg(hw->csid + CSID_RDI_STATUS), rx,
	    read_reg(hw->csid + CSID_TOP_STATUS), packets, crc, read_reg(hw->csid + 0x244));
	cam_log("cam_probe: long %#x/%#x short %#x/%#x C-PHY %#x unmapped %#x, IFE violation %#x overflow %#x image %#x, WM %#x\n",
	    read_reg(hw->csid + 0x220), read_reg(hw->csid + 0x224), read_reg(hw->csid + 0x218), read_reg(hw->csid + 0x21c),
	    read_reg(hw->csid + 0x22c), read_reg(hw->csid + 0x210), violation, overflow, image_error, read_reg(wm + 0x70));
	cam_log("cam_probe: CAMNOC fault %#x errvld %#x errlog %#x:%#x\n", read_reg(hw->camnoc + 0x2248),
	    read_reg(hw->camnoc + 0x2010), read_reg(hw->camnoc + 0x2024), read_reg(hw->camnoc + 0x2020));
	bool reset = rdi_teardown(hw);
	return on && stopped && reset && !*streaming && *done_count == frames && !violation && !overflow && !image_error &&
	       !crc && !(read_reg(hw->camnoc + 0x2010) & 1u);
}

static __unused bool
sensor_capture(const struct sensor_hw *hw, uint32_t slot, unsigned frames, uint32_t frame_incr, unsigned settle,
    uint64_t intervals_ns[2], uint8_t counts[2], unsigned *done_count, bool *streaming)
{
	return sensor_capture_geom(hw, (uint32_t)IFE_IOVA + slot * RAW_FRAME_BYTES, RAW_STRIDE, &cphy_rate0, frames, frame_incr,
	    settle, intervals_ns, counts, done_count, streaming);
}

static bool
find_reg(const struct cam_reg *regs, unsigned count, uint16_t addr, uint8_t *value)
{
	for (unsigned i = count; i-- > 0;) {
		if (regs[i].addr == addr) {
			*value = (uint8_t)regs[i].data;
			return true;
		}
	}
	return false;
}

struct sensor_result {
	bool captured, short_captured, counted, exposure_judged, exposure_follows;
	unsigned settle;
	uint8_t count[2], short_count[2];
	uint64_t interval_ns;
	uint32_t coarse, short_coarse;
	struct raw_stats stats[RAW_SLOTS];
	uint32_t frames_differ;
	uint32_t block_row, block_col, long_block16, short_block16;
};

static bool
sensor_frames(const struct sensor_hw *hw, struct sensor_result *r, bool *streaming, vm_offset_t kva)
{
	cam_log("cam_probe: IMX789 tables from %s mode %u: init %u, mode %u writes\n", CAM_TABLES_MODULE, CAM_TABLES_MODE,
	    (unsigned)(cam_init_count), (unsigned)(cam_mode_count));
	if (!cci_table(hw->cci, cam_init_regs, cam_init_count, "init") ||
	    !cci_table(hw->cci, cam_mode_regs, cam_mode_count, "mode") || !sensor_turn(hw->cci)) {
		return false;
	}
	uint8_t hi = 0, lo = 0;
	if (!find_reg(cam_mode_regs, cam_mode_count, 0x0202, &hi) ||
	    !find_reg(cam_mode_regs, cam_mode_count, 0x0203, &lo)) {
		cam_log("cam_probe: mode table has no coarse integration time\n");
		return false;
	}
	r->coarse = (uint32_t)hi << 8 | lo;

	/* Two consecutive frames into slots 0 and 1. Retry the PHY with other settle counts on no frame. */
	const unsigned settles[] = { CAM_TABLES_SETTLE, 36, 28, 64 };
	uint64_t intervals[2] = { 0, 0 };
	unsigned done = 0;
	for (unsigned i = 0; i < sizeof(settles) / sizeof(settles[0]) && !r->captured; i++) {
		r->settle = settles[i];
		r->captured = sensor_capture(hw, 0, 2, RAW_FRAME_BYTES, settles[i], intervals, r->count, &done, streaming);
		if (*streaming || (!r->captured && done)) {
			break; /* stream off failed, or frames came with errors: a different settle is not the fix */
		}
	}
	r->interval_ns = intervals[1];
	r->counted = r->count[1] != r->count[0];
	if (!r->captured) {
		return false;
	}

	/*
	 * An eighth of the exposure under group hold, then two frames into slot 2 with frame
	 * increment 0: the second overwrites the first, in case the first still had the old exposure.
	 */
	r->short_coarse = MAX(r->coarse / 8, 8u);
	if (!cci_write8(hw->cci, 0x0104, 1) || !cci_write8(hw->cci, 0x0202, (uint8_t)(r->short_coarse >> 8)) ||
	    !cci_write8(hw->cci, 0x0203, (uint8_t)r->short_coarse) || !cci_write8(hw->cci, 0x0104, 0)) {
		return false;
	}
	uint64_t ignore[2];
	r->short_captured = sensor_capture(hw, 2, 2, 0, r->settle, ignore, r->short_count, &done, streaming);
	flush_dcache(kva, (unsigned)RAW_BYTES, FALSE);
	for (unsigned s = 0; s < RAW_SLOTS; s++) {
		raw_stats((const uint8_t *)kva + s * RAW_FRAME_BYTES, &r->stats[s]);
		cam_log("cam_probe: frame %u: %u/1000 written, 10-bit range %u-%u, 2x2 means %u %u / %u %u\n", s,
		    r->stats[s].written_permille, r->stats[s].lo, r->stats[s].hi, r->stats[s].mean[0], r->stats[s].mean[1],
		    r->stats[s].mean[2], r->stats[s].mean[3]);
	}
	const uint8_t *a = (const uint8_t *)kva, *b = a + RAW_FRAME_BYTES;
	for (uint32_t i = 0; i < RAW_FRAME_BYTES; i += 97) {
		r->frames_differ += a[i] != b[i];
	}
	/*
	 * Judge the exposure on the brightest 64 x 64 block of the long frame, the same block in the
	 * short one: a dim room leaves the whole-frame mean a few counts above black (the fourth boot:
	 * mean 67 -> 64, while the lamp's block went 12.5-24.5 -> 1.6-3.1 above black, the 8x asked).
	 */
	const uint8_t *frame0 = (const uint8_t *)kva, *frame2 = frame0 + 2 * RAW_FRAME_BYTES;
	uint32_t best = 0;
	for (uint32_t row = 32; row + 32 < RAW_HEIGHT; row += 64) {
		for (uint32_t col = 32; col + 32 < RAW_WIDTH; col += 64) {
			uint32_t level = block_mean16(frame0, row - 32, col - 32);
			if (level > best) {
				best = level;
				r->block_row = row - 32;
				r->block_col = col - 32;
			}
		}
	}
	r->long_block16 = best;
	r->short_block16 = block_mean16(frame2, r->block_row, r->block_col);
	r->exposure_judged = r->long_block16 >= 16 * (RAW_BLACK + 8) && r->long_block16 < 16 * 900;
	r->exposure_follows = r->short_block16 < 16 * RAW_BLACK + (r->long_block16 - 16 * RAW_BLACK) / 2;
	return r->short_captured;
}

/*
 * Everything between the sensor and memory, without the sensor's tables: the MMIO mappings, the
 * camera votes and clocks, CamCC PLL0 and PLL3, the capture clock sources, IFE0's power domain, the
 * capture and CSIPHY1 gates, CCI0, the sensor's power and chip ID, CSID0 routed to IFE0 and the RDI
 * QoS. sensor_path_down() undoes what sensor_path_up() did, however far it got.
 */
struct sensor_path {
	struct cam_probe cam;
	struct hakios_cam_power power;
	struct clock_source sources[sizeof(sensor_sources) / sizeof(sensor_sources[0])];
	bool pll_ours[sizeof(cam_plls) / sizeof(cam_plls[0])], pll_tried[sizeof(cam_plls) / sizeof(cam_plls[0])];
	uint32_t gates, gdsc, saved_route, saved_qos[sizeof(ife_qos) / sizeof(ife_qos[0])];
	bool gdsc_changed, routed, power_held, up;
	vm_offset_t cpas, top;
	struct sensor_hw hw;
	const struct cam_pll *plls; /* cam_plls unless set */
	const char *step;
	uint64_t step_abs;
};

/* The next step of sensor_path_up(); the one before is logged when it took 20 ms or more. */
static void
path_step(struct sensor_path *p, const char *next)
{
	uint64_t now = mach_absolute_time(), ns = 0;
	if (p->step && p->step_abs) {
		absolutetime_to_nanoseconds(now - p->step_abs, &ns);
		if (ns >= 20 * NSEC_PER_MSEC) {
			cam_log("cam_probe: path: %s took %llu ms\n", p->step, ns / NSEC_PER_MSEC);
		}
	}
	p->step = next;
	p->step_abs = now;
}

static bool
sensor_base_up(struct sensor_path *p)
{
	p->up = true;
	struct cam_probe *cam = &p->cam;
	path_step(p, "MMIO mappings");
	cam->gcc = map_registers(GCC_PA, 0x1000);
	cam->camcc = map_registers(CAMCC_PA, CAMCC_SIZE);
	cam->ccis[0] = map_registers(CCI_PA(0), 0x1000);
	cam->ccis[1] = map_registers(CCI_PA(1), 0x1000);
	p->cpas = map_registers(CPAS_PA, 0x1000);
	p->hw.camnoc = map_registers(CAMNOC_PA, CAMNOC_SIZE);
	p->hw.csid = map_registers(CSID_PA, 0x1000);
	p->top = map_registers(CSID_TOP_PA, 0x1000);
	p->hw.ife = map_registers(IFE_PA, IFE_SIZE);
	if (!cam->gcc || !cam->camcc || !cam->ccis[0] || !cam->ccis[1] || !p->cpas || !p->hw.camnoc || !p->hw.csid || !p->top ||
	    !p->hw.ife) {
		return false;
	}
	if (!p->power_held) {
		path_step(p, "MMCX, MXC and camera NoC votes");
		cam_log("cam_probe: requesting %s\n", p->step);
		if (!hakios_cam_power_vote(&p->power, HAKIOS_RPMH_CAMERA, true)) {
			return false;
		}
		p->power_held = true;
	}
	path_step(p, "Titan camera clocks");
	if (!cam_clocks_up(cam)) {
		return false;
	}
	path_step(p, "capture clocks busy");
	for (unsigned i = 0; i < sizeof(sensor_gates) / sizeof(sensor_gates[0]); i++) {
		if (read_reg(cam->camcc + sensor_gates[i]) & CLK_ENABLE) {
			return false;
		}
	}
	path_step(p, "CamCC PLL0 and PLL3");
	if (!p->plls) {
		p->plls = cam_plls;
	}
	for (unsigned i = 0; i < sizeof(cam_plls) / sizeof(cam_plls[0]); i++) {
		p->pll_tried[i] = true;
		if (!pll_up(cam->camcc, &p->plls[i], &p->pll_ours[i])) {
			return false;
		}
	}
	path_step(p, "sensor clock sources");
	for (unsigned i = 0; i < sizeof(sensor_sources) / sizeof(sensor_sources[0]); i++) {
		vm_offset_t cmd = cam->camcc + sensor_sources[i].cmd;
		if (i != CAMNOC_AXI_SOURCE) {
			p->sources[i].rate = read_reg(cmd + 4) & RCG_RATE_MASK;
		}
		p->sources[i].changed = true;
		if (!source_set(cmd, sensor_sources[i].rate)) {
			cam_log("cam_probe: clock source %#x did not take %#x\n", sensor_sources[i].cmd, sensor_sources[i].rate);
			return false;
		}
	}
	path_step(p, "IFE0 power domain");
	p->gdsc = read_reg(cam->camcc + IFE_GDSCR);
	if (p->gdsc == UINT32_MAX || (p->gdsc & GDSC_HW_CONTROL)) {
		return false;
	}
	p->gdsc_changed = true;
	write_reg(cam->camcc + IFE_GDSCR, (p->gdsc & ~GDSC_COLLAPSE) | GDSC_RETAIN);
	if (!poll_reg(cam->camcc + IFE_GDSCR, GDSC_POWERED, GDSC_POWERED, 500)) {
		return false;
	}
	path_step(p, "capture clock gates");
	if (!gates_acquire(cam->camcc, sensor_gates, sizeof(sensor_gates) / sizeof(sensor_gates[0]), 0, &p->gates)) {
		return false;
	}
	path_step(p, "capture block versions or active DMA");
	cam_log("cam_probe: camera %#x, CSID %#x, IFE bus %#x\n", read_reg(p->cpas), read_reg(p->hw.csid), read_reg(p->hw.ife + 0xc00));
	if (read_reg(p->cpas) != 0x00060800 || !read_reg(p->hw.csid) || read_reg(p->hw.csid) == UINT32_MAX ||
	    (read_reg(p->hw.ife + IFE_WM_RDI0 + WM_CFG) & WM_ENABLE) || (read_reg(p->hw.csid + CSID_RDI_CFG0) & RDI_ENABLE)) {
		return false;
	}
	p->saved_route = read_reg(p->top);
	p->routed = true;
	write_reg(p->top, 0x101); /* CSID0 to full IFE0 */
	for (unsigned i = 0; i < sizeof(ife_qos) / sizeof(ife_qos[0]); i++) {
		p->saved_qos[i] = read_reg(p->hw.camnoc + ife_qos[i].reg);
		write_reg(p->hw.camnoc + ife_qos[i].reg, ife_qos[i].value);
	}
	path_step(p, "CSID0 routed to IFE0");
	return true;
}

/* True if everything went back as it was. */
static bool
sensor_base_down(struct sensor_path *p)
{
	struct cam_probe *cam = &p->cam;
	bool restored = true;
	if (p->routed) {
		for (unsigned i = 0; i < sizeof(ife_qos) / sizeof(ife_qos[0]); i++) {
			const uint32_t held = read_reg(p->hw.camnoc + ife_qos[i].reg);

			write_reg(p->hw.camnoc + ife_qos[i].reg, p->saved_qos[i]);
			const uint32_t back = read_reg(p->hw.camnoc + ife_qos[i].reg);
			if (back != p->saved_qos[i] || held != ife_qos[i].value) {
				cam_log("cam_probe: camera network %#x: %#x at first, given %#x, held %#x, back at %#x\n", ife_qos[i].reg,
				    p->saved_qos[i], ife_qos[i].value, held, back);
			}
			restored = back == p->saved_qos[i] && restored;
		}
		write_reg(p->top, p->saved_route);
		restored = read_reg(p->top) == p->saved_route && restored;
	}
	if (cam->camcc) {
		restored = gates_release(cam->camcc, sensor_gates, sizeof(sensor_gates) / sizeof(sensor_gates[0]), p->gates) && restored;
	}
	if (p->gdsc_changed) {
		uint32_t mask = GDSC_COLLAPSE | GDSC_RETAIN;
		write_reg(cam->camcc + IFE_GDSCR, (read_reg(cam->camcc + IFE_GDSCR) & ~mask) | (p->gdsc & mask));
		mask |= GDSC_POWERED;
		restored = poll_reg(cam->camcc + IFE_GDSCR, mask, p->gdsc & mask, 500) && restored;
	}
	for (unsigned i = sizeof(sensor_sources) / sizeof(sensor_sources[0]); i-- > 0;) {
		if (p->sources[i].changed) {
			/* CAMNOC AXI goes back to the TCXO of level 1; cam_restore() puts back its original rate. */
			restored = source_set(cam->camcc + sensor_sources[i].cmd, p->sources[i].rate) && restored;
		}
	}
	for (unsigned i = sizeof(cam_plls) / sizeof(cam_plls[0]); i-- > 0;) {
		if (p->pll_tried[i] && p->pll_ours[i]) {
			pll_down(cam->camcc, &p->plls[i]);
		}
	}
	if (cam->gcc && cam->camcc && cam->ccis[0] && cam->ccis[1]) {
		restored = cam_restore(cam) && restored;
	}
	if (p->power_held) {
		restored = hakios_cam_power_vote(&p->power, HAKIOS_RPMH_CAMERA, false) && restored;
	}
	unmap_registers(p->hw.ife, IFE_SIZE);
	unmap_registers(p->top, 0x1000);
	unmap_registers(p->hw.csid, 0x1000);
	unmap_registers(p->hw.camnoc, CAMNOC_SIZE);
	unmap_registers(p->cpas, 0x1000);
	unmap_registers(cam->ccis[1], 0x1000);
	unmap_registers(cam->ccis[0], 0x1000);
	unmap_registers(cam->camcc, CAMCC_SIZE);
	unmap_registers(cam->gcc, 0x1000);
	const struct cam_pll *plls = p->plls;
	const char *step = p->step;

	bzero(p, sizeof(*p));
	p->plls = plls;
	p->step = step;
	return restored;
}

/* ---- each sensor by itself ---- */

/* The low-level code on that sensor's wires, from the board's sensor@N (cam_wiring_sensor() looked them over). */
static void
lens_wire(unsigned idx)
{
	const struct hakios_camera_sensor *w = &hakios_board()->cameras.sensors[idx];

	wired_sensor = idx;
	wired = &sensor_tabs[idx];
	const struct hakios_camera_supply *supply[] = { &w->vana, &w->vdig, &w->vio, NULL, &w->vaux };
	for (unsigned i = 0; i < 5; i++) {
		if (supply[i] == NULL) {
			rails[i].name = w->focus_supply[0] ? w->focus_supply : NULL;
			rails[i].mv = w->focus_mv;
			rails[i].mode = -1;
		} else if (supply[i]->kind == HAKIOS_SUPPLY_RPMH && supply[i]->rpmh[0]) {
			rails[i].name = supply[i]->rpmh;
			rails[i].mv = supply[i]->mv;
			rails[i].mode = supply[i]->ldo == 0xff ? -1 : supply[i]->ldo;
		} else {
			rails[i].name = NULL;
			rails[i].mv = 0;
			rails[i].mode = -1;
		}
	}
	pins[MCLK_PIN] = w->mclk_pin;
	pins[SDA_PIN] = w->sda;
	pins[SCL_PIN] = w->scl;
	pins[RESET_PIN] = w->reset;
	unsigned last = 0;
	tlmm_first = ~0u;
	for (unsigned i = 0; i < 4; i++) {
		tlmm_first = MIN(tlmm_first, pins[i]);
		last = MAX(last, pins[i]);
	}
	tlmm_size = (vm_size_t)(last - tlmm_first + 1) * 0x1000;
	lens_gates[0] = CAMERA.csiphy_branch[w->csiphy];
	lens_gates[1] = CAMERA.csiphy_timer_branch[w->csiphy];
}

/* The wired sensor powered, clocked and answering; the camera's own part is up. */
static bool
lens_up(struct sensor_path *p)
{
	struct cam_lens *l = &lenses[wired_sensor];
	const vm_offset_t camcc = p->cam.camcc, timer = camcc + CAMERA.csiphy_timer_rcg[WIRED->csiphy];

	l->focus = HAKIOS_CAMERA_NO_FOCUS;
	l->mapped = true;
	l->cam.gcc = p->cam.gcc;
	l->cam.camcc = camcc;
	l->cci = l->cam.cci = p->cam.ccis[WIRED->cci];
	l->cam.tlmm = map_registers(TLMM_PA, TLMM_SIZE);
	l->phy = map_registers(CSIPHY1_PA, CSIPHY_SIZE);
	for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); i++) {
		l->rail_names[i] = rails[i].name;
	}
	path_step(p, "the sensor's registers");
	if (!l->cam.tlmm || !l->phy) {
		return false;
	}
	path_step(p, "the sensor's clocks busy");
	if (((read_reg(camcc + MCLK_BRANCH) | read_reg(camcc + lens_gates[0]) | read_reg(camcc + lens_gates[1])) & CLK_ENABLE) != 0) {
		return false;
	}
	path_step(p, "the sensor's CSIPHY clocks");
	l->timer.rate = read_reg(timer + 4) & RCG_RATE_MASK;
	l->timer.changed = true;
	if (!source_set(timer, CSIPHY_TIMER_RATE) || !gates_acquire(camcc, lens_gates, 2, 0, &l->phy_gates)) {
		return false;
	}
	path_step(p, "CCI reset");
	if (!cci_start(&p->cam)) {
		return false;
	}
	path_step(p, "sensor power and chip ID");
	if (!sensor_probe(&l->cam)) {
		return false;
	}
	l->answers = true;
	return true;
}

/*
 * That sensor off, however far it had come, streaming or not (nothing listens to it any more). A supply it switched on that
 * another sensor needs still -- they have the one for their pins in common -- is the other's to switch off from here on.
 */
static bool
lens_down(struct sensor_path *p, unsigned idx)
{
	struct cam_lens *l = &lenses[idx];
	const unsigned was = wired_sensor;
	bool ok = true;

	if (!l->mapped) {
		return true;
	}
	lens_wire(idx);
	if (l->running) {
		ok = sensor_stream_set(l->cci, false);
	}
	if (l->answers) {
		af_park(l->cci);
	}
	ois_park(l->answers ? l->cci : 0);
	if (l->phy && l->phy_gates) {
		csiphy_stop(l->phy);
	}
	ok = gates_release(p->cam.camcc, lens_gates, 2, l->phy_gates) && ok;
	if (l->timer.changed) {
		ok = source_set(p->cam.camcc + CAMERA.csiphy_timer_rcg[WIRED->csiphy], l->timer.rate) && ok;
	}
	for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); i++) {
		for (unsigned k = 0; k < 4 && l->cam.rails[i].changed; k++) {
			for (unsigned n = 0; k != idx && lenses[k].mapped && n < sizeof(rails) / sizeof(rails[0]); n++) {
				if (lenses[k].rail_names[n] != NULL && l->rail_names[i] != NULL &&
				    strcmp(lenses[k].rail_names[n], l->rail_names[i]) == 0) {
					lenses[k].cam.rails[n] = l->cam.rails[i];
					l->cam.rails[i].changed = false;
					break;
				}
			}
		}
	}
	if (l->cam.tlmm) {
		ok = lens_restore(&l->cam) && ok;
		unmap_registers(l->cam.tlmm, TLMM_SIZE);
	}
	if (l->phy) {
		unmap_registers(l->phy, CSIPHY_SIZE);
	}
	bzero(l, sizeof(*l));
	lens_wire(was);
	return ok;
}

static bool
lenses_down(struct sensor_path *p)
{
	bool ok = true;

	for (unsigned i = 0; i < 4; i++) {
		ok = lens_down(p, i) && ok;
	}
	return ok;
}

static bool stream_exposure(vm_offset_t cci, uint32_t lines, uint32_t gain, uint32_t frame_lines);

/*
 * The wired sensor on its way to LENS_READY -- powered, its tables written, its motors up, its exposure set, not streaming --
 * until that time (0: all the way). False when it does not answer.
 */
static bool
lens_step(struct sensor_path *p, uint64_t until)
{
	struct cam_lens *l = &lenses[wired_sensor];

	while (l->stage != LENS_READY) {
		const bool init = l->stage == LENS_INIT;
		const struct cam_reg *regs = init ? cam_init_regs : cam_mode_regs;
		const unsigned count = init ? cam_init_count : cam_mode_count;

		switch (l->stage) {
		case LENS_OFF:
			if (!lens_up(p)) {
				return false;
			}
			l->mode = wired->mode;
			ois_power();
			l->stage = LENS_INIT;
			break;
		case LENS_INIT:
		case LENS_MODE:
			path_step(p, init ? "the sensor's init table" : "the sensor's mode table");
			while (l->at < count && (until == 0 || mach_absolute_time() < until)) {
				if (!cci_table(l->cci, &regs[l->at], 1, init ? "init" : "mode")) {
					return false;
				}
				l->at++;
			}
			if (l->at < count) {
				return true;
			}
			l->at = 0;
			if (!init && !sensor_turn(l->cci)) {
				return false;
			}
			l->stage = init ? LENS_MODE : LENS_STABILIZER;
			break;
		case LENS_STABILIZER:
			ois_up(l->cci);
			l->stage = LENS_FOCUS;
			break;
		case LENS_FOCUS:
			af_up(l->cci);
			cam_read_eeprom(l->cci);
			cam_read_module_light(l->cci);
			l->stage = LENS_EXPOSURE;
			break;
		case LENS_EXPOSURE:
			path_step(p, "first exposure");
			if (!stream_exposure(l->cci, l->lines, l->gain, l->frame_lines)) {
				return false;
			}
			/* (SMIA's registers: the OV08A10 has its own, and keeps to the room) */
			if (cam_test_pattern != 0 && cam_test_pattern <= 2 && wired->exp_kind != EXP_OV16 &&
			    !(cci_write16(l->cci, 0x0602, 400) && cci_write16(l->cci, 0x0604, 500) && cci_write16(l->cci, 0x0606, 200) &&
			    cci_write16(l->cci, 0x0608, 500) && cci_write16(l->cci, 0x0600, (uint16_t)cam_test_pattern))) {
				cam_log("cam_probe: stream: the %s took no test pattern\n", WIRED->chip);
			}
			l->stage = LENS_READY;
			break;
		case LENS_READY:
			break;
		}
		if (until != 0 && mach_absolute_time() >= until) {
			return true;
		}
	}
	return true;
}

/* The camera and the active sensor, for the probe's levels: all of it up, and all of it down again. */
static bool
sensor_path_up(struct sensor_path *p)
{
	if (!sensor_base_up(p) || !lens_up(p)) {
		return false;
	}
	p->hw.phy = lenses[wired_sensor].phy;
	p->hw.cci = lenses[wired_sensor].cci;
	return true;
}

static bool
sensor_path_down(struct sensor_path *p, bool *streaming)
{
	if (*streaming) {
		*streaming = !cci_write8(p->hw.cci, IMX789_MODE_SELECT, 0);
		delay(40000);
	}
	bool ok = lenses_down(p);

	return sensor_base_down(p) && ok;
}

static bool
cam_sensor_run(vm_offset_t kva, struct sensor_result *r, bool *stopped)
{
	struct sensor_path p = { 0 };
	bool streaming = false;
	bool ok = sensor_path_up(&p);
	if (ok) {
		p.step = "IMX789 through CSIPHY1, CSID0 and IFE0 RDI0";
		ok = sensor_frames(&p.hw, r, &streaming, kva);
	}
	if (!ok) {
		cam_log("cam_probe: sensor capture failed at %s\n", p.step);
	}
	bool restored = sensor_path_down(&p, &streaming);
	*stopped = !streaming;
	cam_log("cam_probe: sensor stream stopped %u, clocks and power restore %s\n", (unsigned)*stopped,
	    restored ? "OK" : "FAILED");
	return ok && restored && *stopped;
}

static bool
cam_sensor_capture(void)
{
	vm_size_t size = round_page(RAW_BYTES);
	vm_offset_t kva;
	if (kmem_alloc(kernel_map, &kva, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		cam_log("cam_probe: level 3 FAIL (frame buffer allocation)\n");
		return false;
	}
	struct hakios_smmu_context *ctx = hakios_smmu_claim(IFE_SID, IFE_SID_MASK, IFE_IOVA, size, "camera IFE");
	if (!ctx) {
		cam_log("cam_probe: level 3 FAIL (IFE stream claim)\n");
		kmem_free(kernel_map, kva, size);
		return false;
	}
	memset((void *)kva, TPG_FILL, size);
	flush_dcache(kva, (unsigned)size, FALSE);
	vm_size_t mapped = 0;
	int map_error = map_buffer(ctx, IFE_IOVA, kva, size, &mapped);
	struct sensor_result r = { 0 };
	bool stopped = true, captured = false;
	if (!map_error) {
		captured = cam_sensor_run(kva, &r, &stopped);
		captured = hakios_smmu_faults(ctx) && captured;
	}
	int unmap_error = mapped ? hakios_smmu_unmap(ctx, IFE_IOVA, mapped) : 0;
	int release_error = hakios_smmu_release(ctx);
	cam_log("cam_probe: IFE SID %#x/%#x IOVA %#llx bytes %#lx: map %d, unmap %d, release %d\n", IFE_SID, IFE_SID_MASK,
	    IFE_IOVA, (unsigned long)size, map_error, unmap_error, release_error);
	cam_log("cam_probe: IMX789 frame counter %#x -> %#x (short exposure %#x -> %#x), frame interval %llu us, "
	    "%u/%u sampled bytes differ between frames 0 and 1\n", r.count[0], r.count[1], r.short_count[0], r.short_count[1],
	    r.interval_ns / 1000, r.frames_differ, RAW_FRAME_BYTES / 97 + 1);
	cam_log("cam_probe: exposure %u -> %u lines: mean %u -> %u, brightest block at %u,%u %u.%02u -> %u.%02u (%s)\n",
	    r.coarse, r.short_coarse, raw_mean(&r.stats[0]), raw_mean(&r.stats[2]), r.block_row, r.block_col,
	    r.long_block16 / 16, r.long_block16 % 16 * 100 / 16, r.short_block16 / 16, r.short_block16 % 16 * 100 / 16,
	    !r.exposure_judged ? "scene too dark or saturated to judge" :
	    r.exposure_follows ? "follows the exposure" : "DOES NOT follow the exposure");
	bool frames_ok = captured && r.counted && r.interval_ns > 25000000 && r.interval_ns < 45000000 && r.frames_differ > 0;
	for (unsigned s = 0; s < RAW_SLOTS; s++) {
		/* 0xa5 is also a real RAW10 byte: a dark frame keeps about 0.2 % of them (fourth boot). */
		frames_ok = frames_ok && r.stats[s].written_permille >= 990 && r.stats[s].hi > r.stats[s].lo;
	}
	bool pass = frames_ok && (!r.exposure_judged || r.exposure_follows);
	/* Frames that arrived are worth a look even when a later check failed; valid says which. */
	if (!unmap_error && !release_error && stopped && r.captured) {
		static const char *const names[RAW_SLOTS] = { "hakios-camera-raw0", "hakios-camera-raw1", "hakios-camera-raw2" };
		bool published = true;
		for (unsigned s = 0; s < RAW_SLOTS; s++) {
			published = cam_frame_publish(1 + s, names[s], kva + s * RAW_FRAME_BYTES, RAW_WIDTH, RAW_HEIGHT, RAW_STRIDE, 2) &&
			    published;
			cam_frames[1 + s].header.valid = pass;
		}
		if (published) {
			cam_log("cam_probe: level 3 %s (IMX789 settle %u, dump /dev/hakios-camera-raw0-2)\n", pass ? "PASS" : "FAIL", r.settle);
			return pass;
		}
		cam_log("cam_probe: could not publish the sensor frames\n");
	}
	if (stopped && (!release_error || (!map_error && !unmap_error))) {
		kmem_free(kernel_map, kva, size);
	} else {
		cam_log("cam_probe: retaining frame buffer after uncertain SMMU teardown\n");
	}
	cam_log("cam_probe: level 3 FAIL (sensor frames or teardown)\n");
	return false;
}

/* ---- level 5: IFE0's pixel path, CamX's init packet (CAMERA-PLAN section 4.2) ---- */

/*
 * Stock OxygenOS previews this mode through CSID IPP -> IFE CAMIF -> the CLC pipeline (demosaic,
 * colour correction, gamma, RGB to YUV) -> FD Y/C, 640 x 480 linear NV12 (section 4.1). Level 5 does
 * the same on CSID0/IFE0: the init packet's register writes and DMI tables (camife.py ->
 * fw/camera-imx789-ife.bin, read at run time like the sensor tables), the IFE top words CamX's update packets
 * leave live (IFE2 snapshot), CSID IPP as CSID2 ran it, and the FD write masters (bus clients 8 and
 * 9, completion group 2: CSID buffer-done bit 2). IFE0 runs at 594 MHz (pixel_plls).
 *
 * cam_ife_cdm=1  Run level 5's captured IFE register and DMI writes through RT CDM0.
 *
 * FD_SESSIONS full sessions (path up, init, FD_SLOTS frames, path down), as section 4.2 asks for
 * repeated capture and teardown. The last session's frames are /dev/hakios-camera-fd0-2.
 */
/* fw/camera-imx789-ife.bin of the small image (components/camera/tools/camife.py, "RWIFE001": cam_ife_load()) */
#define CAM_IFE_FILE    "camera-imx789-ife.bin"
static struct {
	uint32_t writes, tables, init_words, cdm_bytes, cdm_words, fixups;
	char source[64];
} cam_ife;
static const uint32_t *cam_ife_init, *cam_ife_cdm, *cam_ife_cdm_fixups;
#define CAM_IFE_CDM_BYTES   cam_ife.cdm_bytes
#define CAM_IFE_INIT_WRITES cam_ife.writes
#define CAM_IFE_INIT_SOURCE cam_ife.source

#define FD_WIDTH         640u
#define FD_HEIGHT        480u
#define FD_Y_BYTES       (FD_WIDTH * FD_HEIGHT)
#define FD_C_BYTES       (FD_Y_BYTES / 2u)
#define FD_FRAME_BYTES   (FD_Y_BYTES + FD_C_BYTES)
#define FD_SLOT_BYTES    0x80000u /* Y at 0, C right after it: one NV12 image, 16 KiB aligned */
/* FULL (bus clients 0 and 1, completion group 0) as linear NV12 instead of CamX's UBWC, 1440 x 1080. */
#define FULL_WIDTH       1440u
#define FULL_HEIGHT      1080u
#define FULL_STRIDE      1536u
#define FULL_SLOT_BYTES  0x280000u
#define NATIVE_FULL_STRIDE 4096u
#define FULL_OFFSET        0x180000u /* after the FD slots */
#define SCRATCH_BYTES    0x200000u /* DS4, DS16 and the stats outputs, all on one buffer */
/* PIXEL_RAW (bus client 10): the Bayer data inside the IFE, 16 bits a pixel as CamX's packer 0x25, frame 0 only. */
#define PRAW_STRIDE      (RAW_WIDTH * 2u)
#define PRAW_BYTES       (PRAW_STRIDE * RAW_HEIGHT)
#define IFE_WM_PRAW      0x1800
#define IFE_WM_FULL_Y    0x0e00
#define IFE_WM_FULL_C    0x0f00
#define FULL_BUF_DONE    (1u << 0)
#define IFE_WM_DISP_Y    0x1200
#define IFE_WM_DISP_C    0x1300
#define DISP_BUF_DONE    (1u << 1)
#define FD_SLOTS         3u
#define FD_SESSIONS      3u
#define FD_FILL          0xa5
#define IFE_WM_FD_Y      0x1600
#define IFE_WM_FD_C      0x1700
#define FD_BUF_DONE      (1u << 2)
#define CSID_IPP_STATUS  0x0ac
#define CSID_IPP_MASK    0x0b0
#define CSID_IPP_CLEAR   0x0b4
#define CSID_IPP_CFG0    0x300
#define CSID_IPP_CTRL    0x304
#define IPP_RUP_AUP      (1u | 1u << 16)
#define IPP_CFG0         0x802b2000u /* enable, DT RAW10, VC 0, decode format 2 (CSID2) */

/*
 * The sensor's frame, all of it, is the IFE's: with the CSID's crop of its pixel path anywhere inside of the frame the IFE
 * never took a line, whatever size it was told (2026-12-22). The init stream is CamX's for the IMX789's 4000 x 3008.
 */
static struct {
	uint32_t width, height;
} ife_in;
SYSCTL_DECL(_kern_hakios);
/* A test's: registers written last before the pixel path starts, and read when it gives no frame: "c310=17242 i24=0", "c38c i5c" */
static char cam_ife_patch[512], cam_ife_peek[512];
static uint32_t cam_ife_skip;
SYSCTL_STRING(_kern_hakios, OID_AUTO, cam_ife_patch, CTLFLAG_RW | CTLFLAG_LOCKED, cam_ife_patch, sizeof(cam_ife_patch),
    "registers an IFE session writes last (hex; c: CSID, i: IFE): c310=17242 i24=0");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cam_ife_peek, CTLFLAG_RW | CTLFLAG_LOCKED, cam_ife_peek, sizeof(cam_ife_peek),
    "registers logged when an IFE session gives no frame (hex; c: CSID, i: IFE): c38c i5c");
SYSCTL_UINT(_kern_hakios, OID_AUTO, cam_ife_skip, CTLFLAG_RW | CTLFLAG_LOCKED, &cam_ife_skip, 0,
    "another sensor's IFE session goes without: 1 its lens shading, 2 the input's size, 4 the scaler's size; any: 8 DISP's writing");

/* (the whole of the init stream's own sensor: nothing of the stream is changed) */
static bool
ife_in_native(void)
{
	return ife_in.width == 4000 && ife_in.height == 3008;
}

static bool
ife_in_choose(void)
{
	/* (more than the init stream's 16 by 12 blocks of lens shading, or its curves' middle, were made for) */
	if (RAW_WIDTH > 4096 || RAW_HEIGHT > 3072 || (RAW_WIDTH & 15) != 0 || (RAW_HEIGHT & 7) != 0) {
		return false;
	}
	ife_in.width = RAW_WIDTH;
	ife_in.height = RAW_HEIGHT;
	return true;
}

struct ife_capture_layout {
	uint32_t width, height, stride, chroma_offset, slot_bytes, scratch_base, praw_base;
	bool native;
};

static uint32_t
ife_full_stride(uint32_t width)
{
	return (width + 127u) & ~127u;
}

static struct ife_capture_layout
ife_full_layout_stride(uint32_t width, uint32_t height, uint32_t stride)
{
	bool native = (width == RAW_WIDTH && height == RAW_HEIGHT);
	struct ife_capture_layout layout = {
		.native = native,
		.width = width,
		.height = height,
		.stride = stride,
	};
	layout.chroma_offset = layout.stride * layout.height;
	layout.slot_bytes = (width == FULL_WIDTH && height == FULL_HEIGHT) ?
	    FULL_SLOT_BYTES : (uint32_t)round_page(layout.chroma_offset * 3 / 2);
	layout.scratch_base = FULL_OFFSET + FD_SLOTS * layout.slot_bytes;
	layout.praw_base = layout.scratch_base + SCRATCH_BYTES;
	return layout;
}

static struct ife_capture_layout
ife_full_layout_size(uint32_t width, uint32_t height)
{
	return ife_full_layout_stride(width, height, ife_full_stride(width));
}

static struct ife_capture_layout
ife_full_layout(bool native)
{
	return ife_full_layout_size(native ? RAW_WIDTH : FULL_WIDTH, native ? RAW_HEIGHT : FULL_HEIGHT);
}

/*
 * Words CamX leaves set during preview that neither the init nor the update packet writes (IFE2
 * snapshot): core_cfg_1 and 3-6, stats throttle, epoch, top debug, and CLC 0x6500's enable.
 */
static const struct {
	uint16_t reg;
	uint32_t value;
} ife_top_words[] = {
	{ 0x028, 0x00000010 }, { 0x068, 0x000aaaa0 }, { 0x070, 0x0f150f0f }, { 0x074, 0x0f0f1503 },
	{ 0x078, 0x00000f07 }, { 0x080, 0x000aaaa0 }, { 0x084, 0x00012491 }, { 0x088, 0x00040001 },
	{ 0x094, 0x00000001 }, { 0x098, 0x00000001 }, { 0x09c, 0x000005df }, { 0x0fc, 0x00000003 },
	{ 0x6560, 0x00000001 },
};

/* The stats CLCs' module_cfg words (0xb000-0xc060), switched off. */
static const uint16_t stats_clcs[] = { 0xb060, 0xb260, 0xb460, 0xb660, 0xb860, 0xba60, 0xbc60, 0xbe60, 0xc060 };

/* FULL's stock IPE input keeps 10-bit samples, and so does DISP. Use FD's 8-bit rounding and clamps for linear NV12. */
static const uint16_t full_round_clamp[] = { 0x9c74, 0x9c88, 0x9e74, 0x9e7c, 0x9e88, 0x9e8c };

/* CSID2's IPP during preview (cfg1 = crop, pix store, early EOF, timestamps; full 4000 x 3008 crop). */
static const struct {
	uint16_t reg;
	uint32_t value;
} ipp_words[] = {
	{ 0x310, 0x00017242 }, { 0x318, 0x00000009 }, { 0x330, 0x02000000 }, { 0x334, 0x05df0000 },
	{ 0x338, 0x00000001 }, { 0x33c, 0x00000001 }, { 0x35c, 0x0f9f0000 }, { 0x360, 0x0bbf0000 },
	{ 0x364, 0x00000000 }, { 0x368, 0x00000001 }, { 0x36c, 0x00000000 }, { 0x370, 0x00000001 },
	{ 0x374, 0x00000000 }, { 0x378, 0x00000001 }, { 0x37c, 0x00000001 }, { 0x380, 0x00000000 },
	{ 0x384, 0x0000001f }, { 0x388, 0x0bc00fa0 },
};

/*
 * The other outputs CamX ran (IFE2 snapshot): DS4, DS16 and the stats write masters, with CamX's
 * cfg, frame increment, image cfg 0, stride (frame size for the frame-based ones) and packer. They
 * all write the scratch buffer; nothing reads it. Left off, the first boot's pixel path overflowed
 * (CSID IPP recovery overflow) after one frame.
 */
static const struct {
	uint8_t wm;
	uint32_t cfg, incr, image0, stride, packer;
} scratch_wms[] = {
	{ 2, 0x00000001, 0x0003c000, 0x008700b4, 0x00000600, 0xa }, { 3, 0x00000001, 0x00008000, 0x0022002d, 0x00000200, 0xa },
	{ 11, 0x00010001, 0x000a0000, 0, 0x000a0000, 0xa }, { 12, 0x00010001, 0x00008000, 0, 0x00008000, 0xa },
	{ 13, 0x00010001, 0x00048000, 0, 0x00048000, 0xa }, { 14, 0x00010001, 0x00151800, 0, 0x00151800, 0xa },
	{ 15, 0x00020001, 0x00000a00, 0x0005000a, 0x00000050, 0xa }, { 16, 0x00020001, 0x00002d00, 0x00090004, 0x00000020, 0xa },
	{ 17, 0x00010001, 0x00008000, 0, 0x00008000, 0xa }, { 18, 0x00010001, 0x00010000, 0, 0x00010000, 0x8 },
	{ 19, 0x00010001, 0x00001000, 0, 0x00001000, 0x8 },
};
#define IFE_WM(n) (0x0e00u + (n) * 0x100u)


struct ife_cdm;
/* NE2213 rt-cdm0 and msm_cam_smmu_cpas_cdm, with CDM 2.1 FIFO 0 register offsets. */
#define CDM_PA          ((vm_offset_t)CAMERA.cdm)
#define CDM_SIZE        0x400UL
#define CDM_IOVA        0x12000000u
#define CDM_SID_MASK    0x400u
#define CDM_VERSION     0x00u
#define CDM_RESET       0x10u
#define CDM_CORE_CFG    0x18u
#define CDM_CORE_EN     0x1cu
#define CDM_IRQ_MASK    0x30u
#define CDM_IRQ_CLEAR   0x34u
#define CDM_IRQ_CMD     0x38u
#define CDM_IRQ_STATUS  0x44u
#define CDM_FIFO_BASE   0x50u
#define CDM_FIFO_LEN    0x54u
#define CDM_FIFO_STORE  0x58u
#define CDM_FIFO_CFG    0x5cu
#define CDM_PENDING     0x6cu
#define CDM_USER_DATA   0x80u
#define CDM_AHB_ERROR   0xe0u
#define CDM_AHB_BASE    0xf0u
#define CDM_INVALID_BL  0x1d0u
#define CDM_RESET_DONE  0x1u
#define CDM_INLINE_IRQ  0x2u
#define CDM_ERRORS      0x70000u
#define CDM_TAG         0x35u /* also in the generated GEN_IRQ command */

/* Each masked match also covers its 0x24xx alias listed in the stock device tree. */
static const unsigned cdm_sids[] = { 0x20c0, 0x20a0 };

struct ife_cdm {
	struct hakios_smmu_context *ctx[sizeof(cdm_sids) / sizeof(cdm_sids[0])];
	vm_offset_t kva;
	vm_size_t size, live;                   /* live: where its last page is, for a list while the frames come */
	bool idle;
};
static LCK_GRP_DECLARE(stream_lck_grp, "hakios-camera");
static LCK_MTX_DECLARE(stream_lock, &stream_lck_grp);
static bool stream_shading_pending;             /* (under stream_lock) the sensor in use was given another lens shading */

/*
 * The lens shading's blocks (0x4300's): 16 by 12 of them over the picture, in pairs of pixels, an even number of them a
 * side. 4000 x 3008 has 126, that begin 8 and 4 outside of it; another size's begin at its corner.
 */
static uint32_t
ife_shading_block(void)
{
	return (MAX((ife_in.width + 31) / 32, (ife_in.height + 23) / 24) + 1) & ~1u;
}

#define SHADING_POINTS (HAKIOS_CAMERA_SHADING_W * HAKIOS_CAMERA_SHADING_H)
/* The sensor's lens shading as the IFE has it: a word a point, sel 1: R | Gr << 14, 2: B | Gb << 14. Under stream_lock. */
static void
ife_shading_words(uint32_t sel, uint32_t *to)
{
	const uint32_t block = 2 * ife_shading_block();
	const struct cam_mode *usual = &cam_cur->modes[0];
	const struct cam_area area = cam_mode_area(cam_cur);
	const unsigned colours[2] = { sel == 1 ? 0u : 3u, sel == 1 ? 1u : 2u };
	/* (the init stream's own blocks lie as far over the picture's one edge as over the other) */
	const int32_t left = ife_in_native() ? (int32_t)((HAKIOS_CAMERA_SHADING_W - 1) * block - ife_in.width) / 2 : 0;
	const int32_t top = ife_in_native() ? (int32_t)((HAKIOS_CAMERA_SHADING_H - 1) * block - ife_in.height) / 2 : 0;

	for (uint32_t p = 0; p < SHADING_POINTS; p++) {
		int32_t x = (int32_t)(p % HAKIOS_CAMERA_SHADING_W * block) - left;
		int32_t y = (int32_t)(p / HAKIOS_CAMERA_SHADING_W * block) - top;
		/* (the table is of the usual mode's frame) */
		x = area.x + x * (int32_t)area.pitch;
		y = area.y + y * (int32_t)area.pitch;
		uint32_t gx = (uint32_t)MIN(MAX(x, 0), (int32_t)usual->width - 1) * (HAKIOS_CAMERA_SHADING_W - 1) * 256 / usual->width;
		uint32_t gy = (uint32_t)MIN(MAX(y, 0), (int32_t)usual->height - 1) * (HAKIOS_CAMERA_SHADING_H - 1) * 256 / usual->height;
		uint32_t value[2];

		for (unsigned c = 0; c < 2; c++) {
			const uint16_t (*t)[HAKIOS_CAMERA_SHADING_W] = cam_cur->shading[colours[c]];
			uint32_t i = gx >> 8, j = gy >> 8, u = gx & 255, l = gy & 255;

			value[c] = ((t[j][i] * (256 - u) + t[j][i + 1] * u) * (256 - l) +
			    (t[j + 1][i] * (256 - u) + t[j + 1][i + 1] * u) * l + 32768) >> 16;
			value[c] = MIN(value[c], 0x3fffu);
		}
		to[p] = value[0] | value[1] << 14;
	}
}

/* The init stream's tables of lens shading replaced by the sensor's own. */
static bool
ife_cdm_shading(uint32_t *cmd)
{
	const uint32_t points = SHADING_POINTS;
	const uint32_t *w = cam_ife_init, *end = cam_ife_init + cam_ife.init_words;
	unsigned replaced = 0;

	while (end - w > 2) {
		uint32_t kind = w[0] >> 24, count = w[0] & 0xffffff, reg = w[1] & 0xffffff, sel = w[1] >> 24;
		const uint32_t *v = w + 2;

		if (count > (uint32_t)(end - v)) {
			break;
		}
		w = v + count;
		if (kind != 2 || reg != 0x4308 || (sel != 1 && sel != 2) || count != points) {
			continue;
		}
		uint32_t at = 0;
		while (at + points <= cam_ife.cdm_words && memcmp(cam_ife_cdm + at, v, points * 4) != 0) {
			at++;
		}
		if (at + points > cam_ife.cdm_words) {
			break;
		}
		ife_shading_words(sel, cmd + at);
		replaced++;
	}
	if (replaced < 2) {
		cam_log("cam_probe: ife: the init stream's lens shading not found (%u of 2)\n", replaced);
		return false;
	}
	return true;
}

/*
 * HLG's curve (BT.2100's OETF) at 256ths of the brightest light, of 4095: the first twelfth of the light by a square root, the
 * rest by a logarithm. The light an exposure of SDR has for its white is at 0.265 here, 75 % of the signal.
 */
static const uint16_t ife_hlg[257] = {
	0, 443, 627, 768, 887, 991, 1086, 1173, 1254, 1330, 1402, 1470, 1536, 1598, 1659, 1717,
	1773, 1828, 1881, 1932, 1982, 2031, 2079, 2123, 2165, 2205, 2243, 2279, 2313, 2346, 2377, 2407,
	2436, 2463, 2490, 2516, 2541, 2565, 2588, 2611, 2633, 2654, 2675, 2695, 2714, 2733, 2752, 2770,
	2788, 2805, 2822, 2838, 2854, 2870, 2886, 2901, 2916, 2930, 2944, 2958, 2972, 2985, 2999, 3012,
	3024, 3037, 3049, 3061, 3073, 3085, 3097, 3108, 3119, 3130, 3141, 3152, 3162, 3173, 3183, 3193,
	3203, 3213, 3223, 3232, 3242, 3251, 3260, 3269, 3278, 3287, 3296, 3305, 3313, 3322, 3330, 3338,
	3346, 3355, 3363, 3370, 3378, 3386, 3394, 3401, 3409, 3416, 3424, 3431, 3438, 3445, 3452, 3459,
	3466, 3473, 3480, 3487, 3494, 3500, 3507, 3513, 3520, 3526, 3532, 3539, 3545, 3551, 3557, 3563,
	3569, 3575, 3581, 3587, 3593, 3599, 3605, 3610, 3616, 3622, 3627, 3633, 3638, 3644, 3649, 3654,
	3660, 3665, 3670, 3675, 3681, 3686, 3691, 3696, 3701, 3706, 3711, 3716, 3721, 3726, 3730, 3735,
	3740, 3745, 3750, 3754, 3759, 3763, 3768, 3773, 3777, 3782, 3786, 3791, 3795, 3799, 3804, 3808,
	3812, 3817, 3821, 3825, 3830, 3834, 3838, 3842, 3846, 3850, 3854, 3858, 3862, 3866, 3870, 3874,
	3878, 3882, 3886, 3890, 3894, 3898, 3902, 3905, 3909, 3913, 3917, 3920, 3924, 3928, 3932, 3935,
	3939, 3942, 3946, 3950, 3953, 3957, 3960, 3964, 3967, 3971, 3974, 3978, 3981, 3985, 3988, 3991,
	3995, 3998, 4001, 4005, 4008, 4011, 4015, 4018, 4021, 4024, 4028, 4031, 4034, 4037, 4040, 4043,
	4047, 4050, 4053, 4056, 4059, 4062, 4065, 4068, 4071, 4074, 4077, 4080, 4083, 4086, 4089, 4092,
	4095,
};

/* The init stream's curves of the three colours (GLUT, a word a 256th: the value, and the way to the next from bit 12 on)
 * replaced by HLG's. */
static bool
ife_cdm_hlg(uint32_t *cmd)
{
	enum { GLUT = 0x5f08, POINTS = 256 };
	const uint32_t *w = cam_ife_init, *end = cam_ife_init + cam_ife.init_words, *v = NULL;
	unsigned replaced = 0;

	while (!v && end - w > 2 && (w[0] & 0xffffff) <= (uint32_t)(end - w - 2)) {
		if (w[0] >> 24 == 2 && (w[1] & 0xffffff) == GLUT && (w[0] & 0xffffff) == POINTS) {
			v = w + 2;
		}
		w += 2 + (w[0] & 0xffffff);
	}
	for (uint32_t at = 0; v && at + POINTS <= cam_ife.cdm_words; at++) {
		if (memcmp(cam_ife_cdm + at, v, POINTS * 4) == 0) {
			for (uint32_t i = 0; i < POINTS; i++) {
				cmd[at + i] = (uint32_t)(ife_hlg[i + 1] - ife_hlg[i]) << 12 | ife_hlg[i];
			}
			at += POINTS - 1;
			replaced++;
		}
	}
	if (replaced != 3) {
		cam_log("cam_probe: ife: the init stream's curves not found (%u of 3)\n", replaced);
	}
	return replaced == 3;
}

static bool
ife_cdm_prepare(struct ife_cdm *cdm, bool hdr)
{
	cdm->live = round_page((cam_ife.cdm_words * 4u));
	cdm->size = cdm->live + PAGE_SIZE;
	if (kmem_alloc(kernel_map, &cdm->kva, cdm->size, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		cdm->kva = 0;
		return false;
	}
	uint32_t *cmd = (uint32_t *)cdm->kva;
	memcpy(cmd, cam_ife_cdm, (cam_ife.cdm_words * 4u));
	for (unsigned i = 0; i < cam_ife.fixups; i++) {
		cmd[cam_ife_cdm_fixups[i]] += CDM_IOVA;
	}
	/* (the init stream has the back camera's own, by the light it was recorded in: what it has until it is given another) */
	lck_mtx_lock(&stream_lock);
	bool shaded = cam_cur->shaded ? (cam_ife_skip & 1) || ife_cdm_shading(cmd) : ife_in_native() || (cam_ife_skip & 1);
	stream_shading_pending = false;
	lck_mtx_unlock(&stream_lock);
	if (!shaded) {
		return false;
	}
	if (hdr && !ife_cdm_hlg(cmd)) {
		return false;
	}
	flush_dcache(cdm->kva, (unsigned)cdm->size, FALSE);
	for (unsigned i = 0; i < sizeof(cdm_sids) / sizeof(cdm_sids[0]); i++) {
		cdm->ctx[i] = hakios_smmu_claim(cdm_sids[i], CDM_SID_MASK, CDM_IOVA, cdm->size, "camera RT CDM");
		if (!cdm->ctx[i] || hakios_smmu_map_kva(cdm->ctx[i], CDM_IOVA, cdm->kva, cdm->size, HAKIOS_SMMU_READ)) {
			return false;
		}
	}
	return true;
}

static bool
ife_cdm_release(struct ife_cdm *cdm)
{
	bool released = cdm->idle;
	if (cdm->idle) {
		for (unsigned i = 0; i < sizeof(cdm_sids) / sizeof(cdm_sids[0]); i++) {
			if (cdm->ctx[i]) {
				released = hakios_smmu_release(cdm->ctx[i]) == 0 && released;
			}
		}
	}
	if (released && cdm->kva) {
		kmem_free(kernel_map, cdm->kva, cdm->size);
	}
	if (!released) {
		cam_log("cam_probe: ife: retaining CDM buffer after uncertain teardown\n");
	}
	return released;
}

static void
ife_cdm_clear(vm_offset_t cdm)
{
	write_reg(cdm + CDM_IRQ_CLEAR, CDM_RESET_DONE | CDM_INLINE_IRQ | 4u | CDM_ERRORS);
	write_reg(cdm + CDM_IRQ_CMD, 1);
}

/* Pause and flush FIFO 0 before the DMA mapping can be released, even after a replay timeout. */
static bool
ife_cdm_reset(vm_offset_t cdm)
{
	write_reg(cdm + CDM_CORE_EN, 3);
	spin_us(1000);
	ife_cdm_clear(cdm);
	write_reg(cdm + CDM_IRQ_MASK, CDM_RESET_DONE | CDM_INLINE_IRQ | CDM_ERRORS);
	write_reg(cdm + CDM_RESET, 9);
	bool idle = poll_reg(cdm + CDM_IRQ_STATUS, CDM_RESET_DONE, CDM_RESET_DONE, 2000) &&
	    poll_reg(cdm + CDM_PENDING, 0x1ff, 0, 2000);
	write_reg(cdm + CDM_CORE_EN, 0);
	ife_cdm_clear(cdm);
	return idle;
}

static bool
ife_cdm_replay(struct ife_cdm *dma)
{
	vm_offset_t cdm = map_registers(CDM_PA, CDM_SIZE);
	if (!cdm) {
		return false;
	}
	uint32_t version = read_reg(cdm + CDM_VERSION);
	uint32_t pending = read_reg(cdm + CDM_PENDING);
	if (version != 0x20010000 || (pending & 0x01ff01ff) || (read_reg(cdm + CDM_PENDING + 4) & 0x01ff01ff)) {
		cam_log("cam_probe: ife: RT CDM0 unavailable (version %#x, pending %#x)\n", version, pending);
		unmap_registers(cdm, CDM_SIZE);
		return false;
	}
	uint32_t en = read_reg(cdm + CDM_CORE_EN);
	uint32_t cfg = read_reg(cdm + CDM_CORE_CFG);
	uint32_t fifo_cfg = read_reg(cdm + CDM_FIFO_CFG);
	uint32_t irq_mask = read_reg(cdm + CDM_IRQ_MASK);
	bool complete = false;
	if (ife_cdm_reset(cdm)) {
		write_reg(cdm + CDM_CORE_CFG, 0x11f); /* stop on AHB error, burst of 16 */
		write_reg(cdm + CDM_FIFO_CFG, 64u << 16);
		write_reg(cdm + CDM_CORE_EN, 1);
		write_reg(cdm + CDM_FIFO_BASE, CDM_IOVA);
		write_reg(cdm + CDM_FIFO_LEN, CDM_TAG << 24 | (CAM_IFE_CDM_BYTES - 1));
		dma->idle = false;
		write_reg(cdm + CDM_FIFO_STORE, 1);
		uint32_t status = 0;
		for (unsigned i = 0; i < 2000; i++) {
			status = read_reg(cdm + CDM_IRQ_STATUS);
			if (status & (CDM_INLINE_IRQ | CDM_ERRORS)) {
				break;
			}
			spin_us(10);
		}
		uint32_t tag = read_reg(cdm + CDM_USER_DATA) & 0xff;
		uint32_t base = read_reg(cdm + CDM_AHB_BASE);
		complete = (status & (CDM_INLINE_IRQ | CDM_ERRORS)) == CDM_INLINE_IRQ &&
		    tag == CDM_TAG && base == 0; /* IFE0 is at the RT wrapper base. */
		cam_log("cam_probe: ife: RT CDM0 %s (%u bytes, status %#x, tag %#x, AHB base %#x, AHB error %#x, invalid BL %#x)\n",
		    complete ? "complete" : "failed", CAM_IFE_CDM_BYTES, status, tag, base,
		    read_reg(cdm + CDM_AHB_ERROR), read_reg(cdm + CDM_INVALID_BL));
		dma->idle = ife_cdm_reset(cdm);
	} else {
		cam_log("cam_probe: ife: RT CDM0 initial reset timed out\n");
	}
	write_reg(cdm + CDM_IRQ_MASK, irq_mask);
	if (dma->idle) {
		write_reg(cdm + CDM_CORE_CFG, cfg);
		write_reg(cdm + CDM_FIFO_CFG, fifo_cfg);
		write_reg(cdm + CDM_CORE_EN, en);
	}
	unmap_registers(cdm, CDM_SIZE);
	for (unsigned i = 0; i < sizeof(cdm_sids) / sizeof(cdm_sids[0]); i++) {
		complete = hakios_smmu_faults(dma->ctx[i]) && complete;
	}
	return complete && dma->idle;
}

/* A short list of the last page's while the frames come: some tens of microseconds. */
static bool
ife_cdm_live(struct ife_cdm *dma, uint32_t bytes)
{
	vm_offset_t cdm = map_registers(CDM_PA, CDM_SIZE);
	if (!cdm) {
		return false;
	}
	if ((read_reg(cdm + CDM_PENDING) & 0x01ff01ff) || !dma->idle) {
		unmap_registers(cdm, CDM_SIZE);
		return false;
	}
	uint32_t en = read_reg(cdm + CDM_CORE_EN), cfg = read_reg(cdm + CDM_CORE_CFG);
	uint32_t fifo_cfg = read_reg(cdm + CDM_FIFO_CFG), irq_mask = read_reg(cdm + CDM_IRQ_MASK), status = 0;

	ife_cdm_clear(cdm);
	write_reg(cdm + CDM_IRQ_MASK, CDM_RESET_DONE | CDM_INLINE_IRQ | CDM_ERRORS);
	write_reg(cdm + CDM_CORE_CFG, 0x11f);
	write_reg(cdm + CDM_FIFO_CFG, 64u << 16);
	write_reg(cdm + CDM_CORE_EN, 1);
	write_reg(cdm + CDM_FIFO_BASE, CDM_IOVA + (uint32_t)dma->live);
	write_reg(cdm + CDM_FIFO_LEN, CDM_TAG << 24 | (bytes - 1));
	dma->idle = false;
	write_reg(cdm + CDM_FIFO_STORE, 1);
	for (unsigned i = 0; i < 1000 && !(status & (CDM_INLINE_IRQ | CDM_ERRORS)); i++) {
		spin_us(1);
		status = read_reg(cdm + CDM_IRQ_STATUS);
	}
	bool complete = (status & (CDM_INLINE_IRQ | CDM_ERRORS)) == CDM_INLINE_IRQ && poll_reg(cdm + CDM_PENDING, 0x1ff, 0, 100);
	if (complete) {
		write_reg(cdm + CDM_CORE_EN, 0);
		ife_cdm_clear(cdm);
		dma->idle = true;
	} else {
		cam_log("cam_probe: ife: RT CDM0 did not finish a list between frames (status %#x, AHB error %#x)\n", status,
		    read_reg(cdm + CDM_AHB_ERROR));
		dma->idle = ife_cdm_reset(cdm);
	}
	write_reg(cdm + CDM_IRQ_MASK, irq_mask);
	if (dma->idle) {
		write_reg(cdm + CDM_CORE_CFG, cfg);
		write_reg(cdm + CDM_FIFO_CFG, fifo_cfg);
		write_reg(cdm + CDM_CORE_EN, en);
	}
	unmap_registers(cdm, CDM_SIZE);
	return complete;
}

/*
 * The lens shading made another while the frames come. The IFE has two of each such table: it is written to the one that is
 * not in use (0x4358: which one is written), and the next frame is made with that (0x435c), as CamX does it with the others
 * of its tables. In use is the first, from the init stream on.
 */
static bool
ife_shading_apply(vm_offset_t ife, struct ife_cdm *dma, uint32_t *bank)
{
	enum { LIST = 17, REG = 0x4308 };       /* words of commands, before the tables */
	uint32_t *w = (uint32_t *)(dma->kva + dma->live), at = (uint32_t)dma->live, n = 0;
	const uint32_t other = *bank ^ 1u, bytes = SHADING_POINTS * 4u;

	_Static_assert((LIST + 2 * SHADING_POINTS) * 4 <= 4096, "a page holds it");
	lck_mtx_lock(&stream_lock);
	for (uint32_t sel = 1; sel <= 2; sel++) {
		ife_shading_words(sel, w + LIST + (sel - 1) * SHADING_POINTS);
	}
	lck_mtx_unlock(&stream_lock);
	w[n++] = 8u << 24;                      /* from the IFE's first register on */
	w[n++] = 3u << 24 | 1;                  /* one register */
	w[n++] = 0x4358;
	w[n++] = other;
	for (uint32_t sel = 1; sel <= 2; sel++) {
		w[n++] = 1u << 24 | (bytes - 1);        /* a table */
		w[n++] = CDM_IOVA + at + LIST * 4 + (sel - 1) * bytes;
		w[n++] = sel << 24 | REG;
	}
	w[n++] = 6u << 24 | 1;                  /* done */
	w[n++] = CDM_TAG;
	flush_dcache(dma->kva + dma->live, (unsigned)((LIST + 2 * SHADING_POINTS) * 4), FALSE);
	if (!ife_cdm_live(dma, n * 4)) {
		return false;
	}
	write_reg(ife + 0x435c, other);
	*bank = other;
	return true;
}

/*
 * Bit 0: data at +0xc (else +8); bit 1: address written per word; bit 2: config is DMISel alone; bit 3:
 * config 0x40 | DMISel, the TFE's (cam_tfe_core.c reads a LUT with 0x40 | n in its DMI config, the
 * address 0 once, then the data-low port again and again), else 0x100 | DMISel (vfe40's).
 */
#define DMI_WAYS 9u
static const char *const dmi_ways[DMI_WAYS] = { "data +8, auto", "data +0xc, auto", "data +8, addressed",
	                                        "data +0xc, addressed", "sel only, data +8, addressed",
	                                        "sel only, data +0xc, addressed", "0x40, data +0xc, auto",
	                                        "0x40, data +8, auto", "0x40, data +0xc, addressed" };
static const uint8_t dmi_way_bits[DMI_WAYS] = { 0, 1, 2, 3, 6, 7, 9, 8, 11 };
#define DMI_CFG(bits, sel) (((bits) & 4) ? (sel) : ((bits) & 8) ? (0x40u | (sel)) : (0x100u | (sel)))

static void
dmi_put(vm_offset_t cfg, uint32_t sel, const uint32_t *v, uint32_t n, unsigned way)
{
	way = dmi_way_bits[way];
	vm_offset_t data = cfg + ((way & 1) ? 0xc : 0x8);
	write_reg(cfg, DMI_CFG(way, sel));
	write_reg(cfg + 4, 0);
	for (uint32_t i = 0; i < n; i++) {
		if (way & 2) {
			write_reg(cfg + 4, i);
		}
		write_reg(data, v[i]);
	}
	write_reg(cfg, 0);
}

/* Words that read back differently; *at and *got describe the first. */
static uint32_t
dmi_check(vm_offset_t cfg, uint32_t sel, const uint32_t *v, uint32_t n, unsigned way, uint32_t *at, uint32_t *got)
{
	way = dmi_way_bits[way];
	vm_offset_t data = cfg + ((way & 1) ? 0xc : 0x8);
	uint32_t bad = 0;
	write_reg(cfg, DMI_CFG(way, sel));
	write_reg(cfg + 4, 0);
	for (uint32_t i = 0; i < n; i++) {
		if (way & 2) {
			write_reg(cfg + 4, i);
		}
		uint32_t r = read_reg(data);
		if (r != v[i] && bad++ == 0) {
			*at = i;
			*got = r;
		}
	}
	write_reg(cfg, 0);
	return bad;
}

struct ife_replay {
	unsigned way, tables_ok, tables_bad, tables_zero, writes;
	bool diagnosed;
};

/*
 * Boot 3: only an address written before each word changes the picture, and then every fourth word
 * reads back 0. Register-only experiments on GLUT's DMI port (config 0x5f08, DMISel 1) to learn the
 * convention: reads repeated and on both data offsets, and which config bit auto-increments.
 */
static void
dmi_lab(vm_offset_t ife)
{
	vm_offset_t cfg = ife + 0x5f08;
	uint32_t r1[8], r2[8], r3[8];
	/* 1: addressed writes of 0x100 + i; addressed reads, each read twice, then +0xc. */
	write_reg(cfg, 0x101);
	for (uint32_t i = 0; i < 16; i++) {
		write_reg(cfg + 4, i);
		write_reg(cfg + 8, 0x100 + i);
	}
	for (uint32_t i = 0; i < 8; i++) {
		write_reg(cfg + 4, i);
		r1[i] = read_reg(cfg + 8);
		r2[i] = read_reg(cfg + 8);
		r3[i] = read_reg(cfg + 0xc);
	}
	write_reg(cfg, 0);
	cam_log("cam_probe: ife: dmi lab 1 (addressed 0x100+i): read %#x %#x %#x %#x %#x %#x %#x %#x | again %#x %#x %#x %#x "
	    "%#x %#x %#x %#x | +0xc %#x %#x %#x %#x %#x %#x %#x %#x\n", r1[0], r1[1], r1[2], r1[3], r1[4], r1[5], r1[6], r1[7],
	    r2[0], r2[1], r2[2], r2[3], r2[4], r2[5], r2[6], r2[7], r3[0], r3[1], r3[2], r3[3], r3[4], r3[5], r3[6], r3[7]);
	/* 2: address 0 once, then 8 data writes under each config; read back addressed (second read). */
	static const uint32_t cfgs[] = { 0x101, 0x201, 0x401, 0x801, 0x1001, 0x10001, 0x80000001, 0x1 };
	for (unsigned k = 0; k < sizeof(cfgs) / sizeof(cfgs[0]); k++) {
		for (unsigned port = 8; port <= 0xc; port += 4) {
			uint32_t base = 0x1000 * (k + 1) + (port << 8);
			write_reg(cfg, 0x101); /* clear rows 0-7 */
			for (uint32_t i = 0; i < 8; i++) {
				write_reg(cfg + 4, i);
				write_reg(cfg + 8, 0);
			}
			write_reg(cfg, cfgs[k]);
			write_reg(cfg + 4, 0);
			for (uint32_t i = 0; i < 8; i++) {
				write_reg(cfg + port, base + i);
			}
			uint32_t addr_after = read_reg(cfg + 4);
			write_reg(cfg, 0x101);
			for (uint32_t i = 0; i < 8; i++) {
				write_reg(cfg + 4, i);
				(void)read_reg(cfg + 8);
				r1[i] = read_reg(cfg + 8);
			}
			write_reg(cfg, 0);
			cam_log("cam_probe: ife: dmi lab 2 cfg %#x data +%#x (wrote %#x+i): addr after %#x, rows %#x %#x %#x %#x %#x %#x "
			    "%#x %#x\n", cfgs[k], port, base, addr_after, r1[0], r1[1], r1[2], r1[3], r1[4], r1[5], r1[6], r1[7]);
		}
	}
}

/* Write a table one way and read it back the same way: exact matches, matches one word late or early. */
static void
dmi_diag(vm_offset_t cfg, uint32_t reg, uint32_t sel, const uint32_t *v, uint32_t n, unsigned way)
{
	uint32_t got[256];
	n = MIN(n, 256u);
	dmi_put(cfg, sel, v, n, way);
	unsigned bits = dmi_way_bits[way];
	vm_offset_t data = cfg + ((bits & 1) ? 0xc : 0x8);
	write_reg(cfg, DMI_CFG(bits, sel));
	write_reg(cfg + 4, 0);
	for (uint32_t i = 0; i < n; i++) {
		if (bits & 2) {
			write_reg(cfg + 4, i);
		}
		got[i] = read_reg(data);
	}
	uint32_t cfg_now = read_reg(cfg), addr_now = read_reg(cfg + 4);
	write_reg(cfg, 0);
	unsigned exact = 0, late = 0, early = 0;
	for (uint32_t i = 0; i < n; i++) {
		exact += got[i] == v[i];
		late += i > 0 && got[i] == v[i - 1];
		early += i + 1 < n && got[i] == v[i + 1];
	}
	cam_log("cam_probe: ife: DMI %#x sel %u %s: %u exact, %u late, %u early of %u; cfg %#x addr %#x; "
	    "read %#x %#x %#x %#x %#x %#x, wrote %#x %#x %#x %#x %#x %#x\n", reg, sel, dmi_ways[way], exact, late, early, n,
	    cfg_now, addr_now, got[0], got[1], got[2], got[3], got[4], got[5], v[0], v[1], v[2], v[3], v[4], v[5]);
}

static bool
ife_replay(vm_offset_t ife, struct ife_replay *r, bool verbose)
{
	const uint32_t *w = cam_ife_init, *end = cam_ife_init + cam_ife.init_words;
	unsigned logged = 0;
	while (w + 2 <= end) {
		uint32_t kind = w[0] >> 24, n = w[0] & 0xffffffu, reg = w[1] & 0xffffffu, sel = w[1] >> 24;
		const uint32_t *v = w + 2;
		if (v + n > end || reg + 4u * n > IFE_SIZE || (kind == 2 && reg + 0x10u > IFE_SIZE)) {
			cam_log("cam_probe: ife: bad init op %#x at %#x\n", w[0], reg);
			return false;
		}
		if (kind == 1) {
			for (uint32_t i = 0; i < n; i++) {
				write_reg(ife + reg + 4 * i, v[i]);
			}
			r->writes += n;
		} else if (kind == 2) {
			vm_offset_t cfg = ife + reg;
			uint32_t at = 0, got = 0, bad;
			if (verbose && !r->diagnosed && n >= 16 && v[0] != 0) {
				r->diagnosed = true;
				for (unsigned way = 0; way < DMI_WAYS; way++) {
					dmi_diag(cfg, reg, sel, v, n, way);
				}
			}
			dmi_put(cfg, sel, v, n, r->way);
			bad = dmi_check(cfg, sel, v, n, r->way, &at, &got);
			if (bad) {
				r->tables_bad++;
				if (verbose && logged++ < 4) {
					cam_log("cam_probe: ife: DMI %#x sel %u: %u/%u words differ (first %u: %#x, wrote %#x)\n", reg, sel,
					    bad, n, at, got, v[at]);
				}
			} else {
				r->tables_ok++;
			}
		} else {
			cam_log("cam_probe: ife: unknown init op %#x\n", w[0]);
			return false;
		}
		w = v + n;
	}
	return w == end;
}

/* Init registers that read back differently now (double-buffered ones take their value at the reg update). */
static unsigned
ife_readback(vm_offset_t ife)
{
	const uint32_t *w = cam_ife_init, *end = cam_ife_init + cam_ife.init_words;
	unsigned bad = 0;
	while (w + 2 <= end) {
		uint32_t kind = w[0] >> 24, n = w[0] & 0xffffffu, reg = w[1] & 0xffffffu;
		for (uint32_t i = 0; kind == 1 && i < n; i++) {
			uint32_t now = read_reg(ife + reg + 4 * i);
			if (now != w[2 + i] && bad++ < 12) {
				cam_log("cam_probe: ife: init %#x = %#x, reads %#x\n", reg + 4 * i, w[2 + i], now);
			}
		}
		w += 2 + n;
	}
	return bad;
}

static void
wm_start(vm_offset_t wm, uint32_t iova, uint32_t image0, uint32_t stride, uint32_t packer, uint32_t incr, uint32_t cfg)
{
	write_reg(wm + WM_IMAGE_CFG0, image0);
	write_reg(wm + 0x10, 0); /* image_cfg_1: no offset */
	write_reg(wm + WM_IMAGE_CFG2, stride);
	write_reg(wm + WM_PACKER_CFG, packer);
	write_reg(wm + WM_FRAME_INCR, incr);
	write_reg(wm + WM_ADDRESS, iova);
	write_reg(wm + 0x30, 0);
	write_reg(wm + 0x34, 1);
	write_reg(wm + 0x38, 0);
	write_reg(wm + 0x3c, 1);
	write_reg(wm + 0x60, 0); /* no prefetch beyond the window */
	write_reg(wm + WM_CFG, cfg);
}

/* NV12 (packer 3, PLAIN_8_LSB_MSB_10 as CamX's FD), line based. */
/* And P010 (PLAIN_16_10BPP, the ten bits upmost), widths in samples as ever. */
static void
p010_wm_start(vm_offset_t wm, uint32_t iova, uint32_t width, uint32_t height, uint32_t stride)
{
	wm_start(wm, iova, height << 16 | width, stride, 5, 0, WM_ENABLE);
}

static void
nv12_wm_start(vm_offset_t wm, uint32_t iova, uint32_t width, uint32_t height, uint32_t stride, uint32_t incr)
{
	wm_start(wm, iova, height << 16 | width, stride, 3, incr, WM_ENABLE);
}

/* Every output's buffer for frame n. */
static void
outputs_arm(const struct sensor_hw *hw, const struct ife_capture_layout *layout, uint32_t n)
{
	uint32_t fd = (uint32_t)IFE_IOVA + n * FD_SLOT_BYTES, full = (uint32_t)IFE_IOVA + FULL_OFFSET + n * layout->slot_bytes;
	write_reg(hw->ife + IFE_WM_FD_Y + WM_ADDRESS, fd);
	write_reg(hw->ife + IFE_WM_FD_C + WM_ADDRESS, fd + FD_Y_BYTES);
	write_reg(hw->ife + IFE_WM_FULL_Y + WM_ADDRESS, full);
	write_reg(hw->ife + IFE_WM_FULL_C + WM_ADDRESS, full + layout->chroma_offset);
	for (unsigned i = 0; i < sizeof(scratch_wms) / sizeof(scratch_wms[0]); i++) {
		write_reg(hw->ife + IFE_WM(scratch_wms[i].wm) + WM_ADDRESS, (uint32_t)IFE_IOVA + layout->scratch_base);
	}
}

/* Write masters off; true once all have stopped. */
static bool
outputs_stop(const struct sensor_hw *hw)
{
	vm_offset_t wms[7 + sizeof(scratch_wms) / sizeof(scratch_wms[0])];
	unsigned n = 0;
	wms[n++] = hw->ife + IFE_WM_FD_Y;
	wms[n++] = hw->ife + IFE_WM_FD_C;
	wms[n++] = hw->ife + IFE_WM_FULL_Y;
	wms[n++] = hw->ife + IFE_WM_FULL_C;
	wms[n++] = hw->ife + IFE_WM_PRAW;
	wms[n++] = hw->ife + IFE_WM_DISP_Y;
	wms[n++] = hw->ife + IFE_WM_DISP_C;
	for (unsigned i = 0; i < sizeof(scratch_wms) / sizeof(scratch_wms[0]); i++) {
		wms[n++] = hw->ife + IFE_WM(scratch_wms[i].wm);
	}
	for (unsigned i = 0; i < n; i++) {
		write_reg(wms[i] + WM_CFG, 0);
	}
	bool stopped = true;
	for (unsigned i = 0; i < n; i++) {
		stopped = poll_reg(wms[i] + WM_CFG, WM_ENABLE, 0, 500) && stopped;
	}
	return stopped;
}

struct fd_stats {
	uint32_t written_permille, y_lo, y_hi, y_mean, u_mean, v_mean;
	uint8_t grid[3][4];
};

static void
fd_stats(const uint8_t *frame, uint32_t width, uint32_t height, uint32_t stride, uint32_t c_offset, struct fd_stats *s)
{
	uint32_t written = 0, lo = 255, hi = 0;
	uint64_t sum = 0, us = 0, vs = 0, cells[3][4] = { { 0 } };
	for (uint32_t row = 0; row < height; row++) {
		for (uint32_t col = 0; col < width; col++) {
			uint8_t y = frame[row * stride + col];
			written += y != FD_FILL;
			lo = MIN(lo, y);
			hi = MAX(hi, y);
			sum += y;
			cells[row * 3 / height][col * 4 / width] += y;
		}
	}
	for (uint32_t row = 0; row < height / 2; row++) {
		for (uint32_t col = 0; col < width; col += 2) {
			us += frame[c_offset + row * stride + col];
			vs += frame[c_offset + row * stride + col + 1];
		}
	}
	uint32_t pixels = width * height;
	s->written_permille = (uint32_t)((uint64_t)written * 1000 / pixels);
	s->y_lo = lo;
	s->y_hi = hi;
	s->y_mean = (uint32_t)(sum / pixels);
	s->u_mean = (uint32_t)(us / (pixels / 4));
	s->v_mean = (uint32_t)(vs / (pixels / 4));
	for (unsigned r = 0; r < 3; r++) {
		for (unsigned c = 0; c < 4; c++) {
			s->grid[r][c] = (uint8_t)(cells[r][c] / (pixels / 12));
		}
	}
}

struct fd_session {
	unsigned frames, readback_bad;
	struct ife_replay replay;
	uint64_t interval_ns;
	uint32_t ipp_status, ipp_first, buf_seen, ife_status0, ife_status1, ipp_violation, bus_violation, overflow, image_error,
	    camnoc_err;
	uint32_t measure[3];
	bool stopped, reset, stall_logged, tpg_stopped;
	uint32_t overflow_us; /* after frame 0's buffer done, +1; 0 = not seen */
};

/* While the pixel path waits: the IPP's state, the IFE's frame counters and its per-module busy nibbles. */
static void
ife_stall_log(const struct sensor_hw *hw, const char *when, uint32_t overflow_us, uint32_t ipp, uint32_t buf)
{
	cam_log("cam_probe: ife: %s: IPP status %#x (overflow %s%u us), buf %#x, CAMIF debug %#x %#x, IFE diag %#x %#x "
	    "frame counts %#x %#x, top status %#x/%#x, violation of module %u\n", when, ipp, overflow_us ? "at " : "not seen ", overflow_us ? overflow_us - 1 : 0,
	    buf, read_reg(hw->csid + 0x340), read_reg(hw->csid + 0x344), read_reg(hw->ife + 0x54), read_reg(hw->ife + 0x58),
	    read_reg(hw->ife + 0x5c), read_reg(hw->ife + 0x60), read_reg(hw->ife + 0x44), read_reg(hw->ife + 0x48),
	    read_reg(hw->ife + 0x64));
	cam_log("cam_probe: ife: %s: top debug a0-e0: %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x, "
	    "bus debug %#x, WM debug FD Y %#x %#x FULL Y %#x %#x\n", when, read_reg(hw->ife + 0xa0), read_reg(hw->ife + 0xa4),
	    read_reg(hw->ife + 0xa8), read_reg(hw->ife + 0xac), read_reg(hw->ife + 0xb0), read_reg(hw->ife + 0xb4),
	    read_reg(hw->ife + 0xb8), read_reg(hw->ife + 0xbc), read_reg(hw->ife + 0xc0), read_reg(hw->ife + 0xc4),
	    read_reg(hw->ife + 0xc8), read_reg(hw->ife + 0xcc), read_reg(hw->ife + 0xd0), read_reg(hw->ife + 0xd4),
	    read_reg(hw->ife + 0xd8), read_reg(hw->ife + 0xdc), read_reg(hw->ife + 0xe0), read_reg(hw->ife + 0xcd8),
	    read_reg(hw->ife + IFE_WM_FD_Y + 0x84), read_reg(hw->ife + IFE_WM_FD_Y + 0x88),
	    read_reg(hw->ife + IFE_WM_FULL_Y + 0x84), read_reg(hw->ife + IFE_WM_FULL_Y + 0x88));
}

/* After the write masters have stopped: IPP and RX off, CSIPHY1 in reset, CSID0 reset, IFE IRQ masks off. */
static bool
ipp_teardown(const struct sensor_hw *hw)
{
	write_reg(hw->csid + CSID_IPP_CFG0, 0);
	write_reg(hw->csid + CSID_IPP_MASK, 0);
	write_reg(hw->csid + CSID_RX_CFG0, 0);
	write_reg(hw->csid + CSID_RX_CFG1, 0);
	write_reg(hw->csid + CSID_RX_CAPTURE, 0);
	write_reg(hw->csid + CSID_BUF_MASK, 0);
	write_reg(hw->csid + CSID_RX_MASK, 0);
	write_reg(hw->csid + CSID_IPP_CLEAR, UINT32_MAX);
	write_reg(hw->ife + 0x34, 0);
	write_reg(hw->ife + 0xc18, 0);
	if (!hw->phy_stays) {
		csiphy_stop(hw->phy);
	}
	return csid_reset(hw->csid);
}

static void
ife_pixel_configure(const struct sensor_hw *hw, bool ten_bits)
{
	for (unsigned i = 0; i < sizeof(ife_top_words) / sizeof(ife_top_words[0]); i++) {
		write_reg(hw->ife + ife_top_words[i].reg, ife_top_words[i].value);
	}
	for (unsigned i = 0; !ten_bits && i < sizeof(full_round_clamp) / sizeof(full_round_clamp[0]); i++) {
		uint16_t reg = full_round_clamp[i];
		write_reg(hw->ife + reg, read_reg(hw->ife + reg - 0x2000));
		write_reg(hw->ife + reg - 0x1800, read_reg(hw->ife + reg - 0x2000));
	}
	/*
	 * The stats CLCs off, and their write masters not started: with them, BAF and BFW stayed busy after
	 * frame 0 and the IFE back-pressured CSID IPP into overflow recovery (boot 4). AE, AWB and AF run on the CPU.
	 */
	{
		for (unsigned i = 0; i < sizeof(stats_clcs) / sizeof(stats_clcs[0]); i++) {
			write_reg(hw->ife + stats_clcs[i], read_reg(hw->ife + stats_clcs[i]) & ~1u);
		}
	}
	/* What makes a quarter of FULL's picture, for nobody: off. A chroma of 414 lines (Time-lapse's preview, 1472 x 828), which
	 * four does not divide, stopped the IFE with a violation of module 50 after a frame. */
	for (unsigned c = 0; c < 2; c++) {
		write_reg(hw->ife + 0xa060 + 0x200 * c, read_reg(hw->ife + 0xa060 + 0x200 * c) & ~1u);
	}
	write_reg(hw->ife + 0x3c, UINT32_MAX); /* top IRQ clear 0 and 1, then the global clear */
	write_reg(hw->ife + 0x40, UINT32_MAX);
	write_reg(hw->ife + 0x30, 1);
	write_reg(hw->ife + 0x34, 0x7f051);      /* CamX's top mask: SOF, EOF, errors */
	write_reg(hw->ife + 0xc18, 0xd0000000u); /* CamX's bus mask: violations, overflow */
	write_reg(hw->ife + 0xc60, 1);           /* clear the bus overflow status */

}

/* The whole frame made scaled_width by scaled_height by an output's scalers, and what the crop behind them lets through of it.
 * AT: the output's first scaler, FULL's (0x9800) or DISP's (0x8000). */
static void
ife_cut_size(vm_offset_t ife, uint32_t at, const struct hakios_camera_cut *v)
{
	for (unsigned c = 0; c < 2; c++) {
		vm_offset_t scale = ife + at + 0x200 * c, crop = ife + at + 0x400 + 0x200 * c;
		uint32_t width = v->width >> c, height = v->height >> c, x = v->x >> c, y = v->y >> c;
		uint32_t phase_h = (uint32_t)(((uint64_t)ife_in.width << 21) / (v->scaled_width >> c));
		uint32_t phase_v = (uint32_t)(((uint64_t)ife_in.height << 21) / (v->scaled_height >> c));

		/* (Q21, below CamX's two bits: a chroma step of 8 pixels and more needs the 25th) */
		write_reg(scale + 0x6c, 0xc0000000u | phase_h);
		write_reg(scale + 0x74, 0xc0000000u | phase_v);
		write_reg(crop + 0x68, y << 16 | (y + height - 1));     /* first and last line, then pixel */
		write_reg(crop + 0x6c, x << 16 | (x + width - 1));
	}
}

static void
ife_view_size(vm_offset_t ife, const struct hakios_camera_view *v)
{
	ife_cut_size(ife, 0x9800, &v->cut[0]);
	for (unsigned c = 0; c < 2; c++) {
		uint32_t width = v->cut[0].width >> c, height = v->cut[0].height >> c;

		write_reg(ife + 0xa000 + 0x200 * c + 0x78, (((height + 3) / 4) << 16) | ((width + 3) / 4));
		write_reg(ife + 0xa000 + 0x200 * c + 0x7c, (height << 16) | width);
	}
	if (v->cut[1].width == 0) {
		return;
	}
	ife_cut_size(ife, 0x8000, &v->cut[1]);
	/* What goes on from DISP to its own quarter and sixteenth, which nobody takes: the last line and pixel of each, luma, then
	 * chroma. The quarter is cut to what the sixteenth's chroma divides without a rest: else the IFE stops with a violation. */
	const uint32_t w4 = (v->cut[1].width / 4) & ~7u, h4 = (v->cut[1].height / 4) & ~7u;
	for (unsigned c = 0; c < 2; c++) {
		vm_offset_t at = ife + 0x200 * c;

		write_reg(at + 0x8904, (v->cut[1].height >> c) - 1);
		write_reg(at + 0x8908, v->cut[1].width - 1);
		write_reg(at + 0x8c68, (h4 >> c) - 1);
		write_reg(at + 0x8c6c, (w4 >> c) - 1);
		write_reg(at + 0x9104, (h4 >> c) - 1);
		write_reg(at + 0x9108, w4 - 1);
		write_reg(at + 0x9468, (h4 >> c) / 4 - 1);
		write_reg(at + 0x946c, (w4 >> c) / 4 - 1);
	}
}

static void
ife_scale_size(vm_offset_t ife, uint32_t out_w, uint32_t out_h)
{
	const struct hakios_camera_view whole = { .cut[0] = { .width = out_w, .height = out_h,
	    .scaled_width = out_w, .scaled_height = out_h } };

	ife_view_size(ife, &whole);
}

/*
 * RGB to YCbCr (BT.601), 0x6168 on: Y, Cb and Cr's rows, each G | B << 16, R (signed Q10), the offset (12 bits, << 19),
 * and three words more that stay. The init stream has the full range; the video range is 219 and 224 of 255 of it. And
 * BT.2020's for HDR, 876 and 896 of 1023.
 */
static void
ife_colour_range(vm_offset_t ife, uint32_t flags)
{
	const unsigned video = flags & HAKIOS_CAMERA_VIEW_HDR ? 2 : flags & HAKIOS_CAMERA_VIEW_VIDEO_RANGE ? 1 : 0;
	static const uint32_t rows[3][3][3] = {
		{ { 0x00750259, 0x0132, 0 }, { 0x01fe1eae, 0x1f54, 0x40000000 }, { 0x1fad1e55, 0x01fe, 0x40000000 } },
		{ { 0x00640204, 0x0107, 0x08000000 }, { 0x01c01ed7, 0x1f69, 0x40000000 }, { 0x1fb71e89, 0x01c0, 0x40000000 } },
		{ { 0x00340252, 0x00e6, 0x08000000 }, { 0x01c01ebd, 0x1f83, 0x40000000 }, { 0x1fdc1e64, 0x01c0, 0x40000000 } },
	};

	for (unsigned c = 0; c < 3; c++) {
		for (unsigned i = 0; i < 3; i++) {
			write_reg(ife + 0x6168 + 0x18 * c + 4 * i, rows[video][c][i]);
		}
	}
}

static void
ife_view_apply(vm_offset_t ife, const struct hakios_camera_view *v)
{
	ife_view_size(ife, v);
	ife_colour_range(ife, v->flags);
}

/* After the init stream: what in it says the size of the picture coming in, for another than 4000 x 3008. */
static void
ife_input_size(vm_offset_t ife)
{
	const uint32_t w = ife_in.width, h = ife_in.height, block = ife_shading_block(), half = block / 2;
	/* the scalers to 640 x 480 (FD and its twin, whose output nothing takes) and FULL's: Y, then UV */
	static const uint16_t scalers[] = { 0x7800, 0x8000, 0x9800 };

	write_reg(ife + 0x3d8c, h << 16 | w);
	write_reg(ife + 0x5464, w - 1);
	write_reg(ife + 0x5468, h - 1);
	write_reg(ife + 0x5494, w / 2);          /* (the middle its noise and shading grow from: 1992, 1526 on the IMX789) */
	write_reg(ife + 0x5498, h / 2);
	write_reg(ife + 0x5b88, h / 8);
	for (unsigned i = 0; i < sizeof(scalers) / sizeof(scalers[0]); i++) {
		for (unsigned c = 0; c < 2; c++) {
			vm_offset_t scale = ife + scalers[i] + 0x200 * c;

			write_reg(scale + 0x68, (w - 1) << 16 | (h - 1));
			if (scalers[i] != 0x7800) {
				write_reg(scale + 0x7c, h - 1);
				write_reg(scale + 0x80, w - 1);
			}
			if (scalers[i] != 0x9800) {
				write_reg(scale + 0x6c, 0xc0000000u | (uint32_t)(((uint64_t)w << 21) / (FD_WIDTH >> c)));
				write_reg(scale + 0x74, 0xc0000000u | (uint32_t)(((uint64_t)h << 21) / (FD_HEIGHT >> c)));
			}
		}
	}
	/* the lens shading's blocks and their halves, less one, with what divides by them; it begins at the corner */
	write_reg(ife + 0x436c, (block - 1) << 16 | (block - 1));
	write_reg(ife + 0x4370, ((1u << 19) / half) << 13 | (half - 1));
	write_reg(ife + 0x4374, ((1u << 19) / half) << 13 | (half - 1));
	write_reg(ife + 0x4378, 0);
	write_reg(ife + 0x4380, (1u << 23) / block);
	write_reg(ife + 0x4384, 0);
	write_reg(ife + 0x4388, 0);
}

static void
ife_native_size(vm_offset_t ife)
{
	ife_scale_size(ife, RAW_WIDTH, RAW_HEIGHT);
}

/* cam_ife_patch's writes, or cam_ife_peek's reads into the log */
static void
ife_test_registers(const struct sensor_hw *hw, const char *list, bool write)
{
	while (*list != 0) {
		char block = *list++;

		if (block != 'c' && block != 'i') {
			continue;
		}
		char *end;
		uint32_t reg = (uint32_t)strtoul(list, &end, 16);

		if (end == list || (reg & 3) || reg >= (block == 'c' ? 0x1000u : 0xd000u)) {
			cam_log("cam_probe: ife: a test's register is not one: %c%s\n", block, list);
			return;
		}
		list = end;
		vm_offset_t at = (block == 'c' ? hw->csid : hw->ife) + reg;
		if (write && *list == '=') {
			uint32_t value = (uint32_t)strtoul(list + 1, &end, 16);

			list = end;
			cam_log("cam_probe: ife: test: %c%x %#x -> %#x\n", block, reg, read_reg(at), value);
			write_reg(at, value);
		} else if (!write) {
			cam_log("cam_probe: ife: test: %c%x is %#x\n", block, reg, read_reg(at));
		}
	}
}

static void
ipp_configure(const struct sensor_hw *hw)
{
	write_reg(hw->csid + CSID_IPP_CFG0, IPP_CFG0 & ~RDI_ENABLE);
	for (unsigned i = 0; i < sizeof(ipp_words) / sizeof(ipp_words[0]); i++) {
		write_reg(hw->csid + ipp_words[i].reg, ipp_words[i].value);
	}
	/* camif_frame_cfg: the order of the colours, for all of the IFE: 0 RGGB, 1 GRBG, 2 BGGR, 3 GBRG (the last two not as bayer's) */
	write_reg(hw->csid + 0x330, (cam_cur->bayer < 2 ? cam_cur->bayer : 5u - cam_cur->bayer) << 24);
	if (!ife_in_native()) {
		write_reg(hw->csid + 0x35c, (ife_in.width - 1) << 16);
		write_reg(hw->csid + 0x360, (ife_in.height - 1) << 16);
		write_reg(hw->csid + 0x388, ife_in.height << 16 | ife_in.width);
	}
	write_reg(hw->csid + CSID_IPP_CTRL, 0);
	ife_test_registers(hw, cam_ife_patch, true);
	write_reg(hw->csid + CSID_IPP_CFG0, IPP_CFG0);
	write_reg(hw->csid + CSID_RUP_AUP, IPP_RUP_AUP);
}

static bool
fd_frames(const struct sensor_hw *hw, struct fd_session *r, bool *streaming, bool verbose, unsigned variant,
    struct ife_cdm *cdm, const struct ife_capture_layout *layout)
{
	bool from_tpg = false;
	vm_offset_t tpg = 0;
	if (from_tpg) {
		tpg = map_registers(TPG_PA, 0x1000);
		if (!tpg || (read_reg(tpg + TPG_CTRL) & TPG_ENABLE)) {
			unmap_registers(tpg, 0x1000);
			return false;
		}
	} else if (!cci_table(hw->cci, cam_init_regs, cam_init_count, "init") ||
	    !cci_table(hw->cci, cam_mode_regs, cam_mode_count, "mode") || !sensor_turn(hw->cci)) {
		return false;
	} else if (!cdm || variant != 1) {
		/* SMIA test pattern: 0x0600/0x0601 mode (2 colour bars, 1 solid), 0x0602-0x0609 R, Gr, B, Gb (10-bit). */
		bool ok = cci_write8(hw->cci, 0x0600, 0) && cci_write8(hw->cci, 0x0601, 2);
		for (uint16_t reg = 0x0602; ok && reg <= 0x0609; reg += 2) {
			ok = cci_write8(hw->cci, reg, 0x02) && cci_write8(hw->cci, reg + 1, 0x00);
		}
		if (!ok) {
			cam_log("cam_probe: ife: IMX789 test pattern write failed\n");
			return false;
		}
	}
	if (!csid_reset(hw->csid)) {
		unmap_registers(tpg, 0x1000);
		cam_log("cam_probe: CSID reset before the pixel path failed\n");
		return false;
	}
	if (cdm) {
		if (!ife_cdm_replay(cdm)) {
			unmap_registers(tpg, 0x1000);
			return false;
		}
	} else
	{
		uint64_t t0 = mach_absolute_time(), ns = 0;
		static const unsigned session_way[FD_SESSIONS] = { 6, 7, 2 };
		r->replay.way = session_way[variant];
		if (!ife_replay(hw->ife, &r->replay, verbose)) {
			unmap_registers(tpg, 0x1000);
			return false;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		cam_log("cam_probe: ife: %s: %u writes, DMI %s, %u tables read back, %u differ, %u all zero, %llu us\n",
		    CAM_IFE_INIT_SOURCE, r->replay.writes, dmi_ways[r->replay.way], r->replay.tables_ok, r->replay.tables_bad,
		    r->replay.tables_zero, ns / 1000);
	}
	ife_pixel_configure(hw, false);
	if (layout->native) {
		ife_native_size(hw->ife);
	}

	vm_offset_t wy = hw->ife + IFE_WM_FD_Y, wc = hw->ife + IFE_WM_FD_C;
	uint32_t iova = (uint32_t)IFE_IOVA;
	nv12_wm_start(wy, iova, FD_WIDTH, FD_HEIGHT, FD_WIDTH, FD_SLOT_BYTES);
	nv12_wm_start(wc, iova + FD_Y_BYTES, FD_WIDTH, FD_HEIGHT / 2, FD_WIDTH, FD_SLOT_BYTES);
	write_reg(hw->ife + IFE_WM_FULL_Y + 0x48, 0); /* UBWC mode_cfg off: linear */
	write_reg(hw->ife + IFE_WM_FULL_C + 0x48, 0);
	nv12_wm_start(hw->ife + IFE_WM_FULL_Y, iova + FULL_OFFSET, layout->width, layout->height, layout->stride, layout->slot_bytes);
	nv12_wm_start(hw->ife + IFE_WM_FULL_C, iova + FULL_OFFSET + layout->chroma_offset, layout->width, layout->height / 2,
	    layout->stride, layout->slot_bytes);
	wm_start(hw->ife + IFE_WM_PRAW, iova + layout->praw_base, RAW_HEIGHT << 16 | RAW_WIDTH, PRAW_STRIDE, 0x25, 0, WM_ENABLE);
	for (unsigned i = 0; false && i < sizeof(scratch_wms) / sizeof(scratch_wms[0]); i++) {
		wm_start(hw->ife + IFE_WM(scratch_wms[i].wm), iova + layout->scratch_base, scratch_wms[i].image0, scratch_wms[i].stride,
		    scratch_wms[i].packer, 0, scratch_wms[i].cfg);
	}

	write_reg(hw->csid + CSID_BUF_MASK, UINT32_MAX); /* FD's group 2, and the others to see which complete */
	write_reg(hw->csid + CSID_IPP_MASK, 0x10b8601cu); /* CSID2's IPP mask */
	write_reg(hw->csid + CSID_RX_MASK, 0x0fffffff);
	write_reg(hw->csid + CSID_TOP_MASK, UINT32_MAX);
	ipp_configure(hw);
	if (from_tpg) {
		write_reg(hw->csid + CSID_RX_CFG0, tpg_rx_cfg0(&tpg_link));
		write_reg(hw->csid + CSID_RX_CFG1, 1u | 1u << 6);
		write_reg(hw->csid + CSID_RX_CAPTURE, rx_capture(tpg_link.cphy));
	} else {
		csiphy_start(hw->phy, CAM_TABLES_SETTLE);
		write_reg(hw->csid + CSID_RX_CFG0, SENSOR_RX_CFG0);
		write_reg(hw->csid + CSID_RX_CFG1, 1u | 1u << 6);
		write_reg(hw->csid + CSID_RX_CAPTURE, rx_capture(1));
	}
	write_reg(hw->csid + CSID_IPP_CTRL, 1); /* resume at frame boundary, internal start */
	cam_log("cam_probe: ife: IPP cfg0 %#x cfg1 %#x, FD WM Y %#x C %#x, IFE core_cfg_1 %#x\n",
	    read_reg(hw->csid + CSID_IPP_CFG0), read_reg(hw->csid + 0x310), read_reg(wy + WM_CFG), read_reg(wc + WM_CFG),
	    read_reg(hw->ife + 0x28));

	bool on;
	if (from_tpg) {
		struct tpg_link slow = tpg_link;
		slow.throttle = 0x11111111u; /* one cycle in four: full rate overflowed IPP in frame 0 (boot 5) */
		cam_tpg_start(tpg, &slow, RAW_WIDTH, RAW_HEIGHT);
		on = (read_reg(tpg + TPG_CTRL) & TPG_ENABLE) != 0;
	} else {
		*streaming = true;
		on = cci_write8(hw->cci, IMX789_MODE_SELECT, 1);
		if (!on) {
			cam_log("cam_probe: IMX789 stream on failed\n");
		}
	}
	uint64_t last = mach_absolute_time(), deadline;
	uint32_t done = layout->native ? FD_BUF_DONE | FULL_BUF_DONE : FD_BUF_DONE;
	clock_interval_to_deadline(1500, NSEC_PER_MSEC, &deadline);
	while (on && r->frames < FD_SLOTS && mach_absolute_time() < deadline) {
		uint32_t status = read_reg(hw->csid + CSID_BUF_STATUS);
		if (status == UINT32_MAX) {
			break;
		}
		if ((status & done) != done) {
			if (r->frames == 1 && !r->stall_logged) {
				uint64_t since = 0;
				absolutetime_to_nanoseconds(mach_absolute_time() - last, &since);
				uint32_t ipp = read_reg(hw->csid + CSID_IPP_STATUS);
				if (!r->overflow_us && (ipp & (1u << 19))) {
					r->overflow_us = (uint32_t)(since / 1000) + 1;
				}
				if (since > 50 * NSEC_PER_MSEC) {
					r->stall_logged = true;
					ife_stall_log(hw, "50 ms after frame 0", r->overflow_us, ipp, status);
				}
			}
			spin_us(10);
			continue;
		}
		uint64_t now = mach_absolute_time();
		if (r->frames == 0) {
			r->ipp_first = read_reg(hw->csid + CSID_IPP_STATUS);
		}
		if (r->frames + 1 == FD_SLOTS) {
			write_reg(hw->csid + CSID_IPP_CTRL, 0); /* halt at the next frame boundary */
		} else {
			outputs_arm(hw, layout, r->frames + 1);
			write_reg(hw->csid + CSID_RUP_AUP, IPP_RUP_AUP);
		}
		r->buf_seen |= status;
		write_reg(hw->csid + CSID_BUF_CLEAR, status);
		write_reg(hw->csid + CSID_IRQ_CMD, 1);
		if (r->frames == 1) {
			absolutetime_to_nanoseconds(now - last, &r->interval_ns);
		}
		last = now;
		r->frames++;
	}
	write_reg(hw->csid + CSID_IPP_CTRL, 0);
	r->ipp_status = read_reg(hw->csid + CSID_IPP_STATUS);
	r->ife_status0 = read_reg(hw->ife + 0x44);
	r->ife_status1 = read_reg(hw->ife + 0x48);
	r->ipp_violation = read_reg(hw->ife + 0x64);
	/* vfe680_dbg_reg_info: 4 bits of busy state per CLC and bus client, top_debug_cfg 3. */
	cam_log("cam_probe: ife: top debug a0-e0: %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x, "
	    "bus debug %#x, WM FD Y debug %#x %#x, FULL Y %#x %#x\n", read_reg(hw->ife + 0xa0), read_reg(hw->ife + 0xa4),
	    read_reg(hw->ife + 0xa8), read_reg(hw->ife + 0xac), read_reg(hw->ife + 0xb0), read_reg(hw->ife + 0xb4),
	    read_reg(hw->ife + 0xb8), read_reg(hw->ife + 0xbc), read_reg(hw->ife + 0xc0), read_reg(hw->ife + 0xc4),
	    read_reg(hw->ife + 0xc8), read_reg(hw->ife + 0xcc), read_reg(hw->ife + 0xd0), read_reg(hw->ife + 0xd4),
	    read_reg(hw->ife + 0xd8), read_reg(hw->ife + 0xdc), read_reg(hw->ife + 0xe0), read_reg(hw->ife + 0xcd8),
	    read_reg(hw->ife + IFE_WM_FD_Y + 0x84), read_reg(hw->ife + IFE_WM_FD_Y + 0x88),
	    read_reg(hw->ife + IFE_WM_FULL_Y + 0x84), read_reg(hw->ife + IFE_WM_FULL_Y + 0x88));
	for (unsigned i = 0; i < 3; i++) {
		r->measure[i] = read_reg(hw->csid + 0x38c + 4 * i);
	}
	if (verbose) {
		r->readback_bad = ife_readback(hw->ife);
	}
	uint32_t packets = read_reg(hw->csid + 0x240), rx = read_reg(hw->csid + CSID_RX_STATUS);
	if (from_tpg) {
		write_reg(tpg + TPG_CTRL, 0);
		r->tpg_stopped = poll_reg(tpg + TPG_CTRL, TPG_ENABLE, 0, 500);
		write_reg(tpg + TPG_IRQ_MASK, 0);
		write_reg(tpg + TPG_IRQ_CLEAR, 1);
		write_reg(tpg + TPG_IRQ_CMD, 1);
		write_reg(tpg + TPG_RESET, 1);
		unmap_registers(tpg, 0x1000);
	} else if (cci_write8(hw->cci, IMX789_MODE_SELECT, 0)) {
		*streaming = false;
	}
	delay(40000);
	r->stopped = outputs_stop(hw);
	r->bus_violation = read_reg(hw->ife + 0xc64);
	r->overflow = read_reg(hw->ife + 0xc68);
	r->image_error = read_reg(hw->ife + 0xc70);
	r->camnoc_err = read_reg(hw->camnoc + 0x2010);
	cam_log("cam_probe: ife: %u/%u %s frames, interval %llu us, buffer-done groups seen %#x, CSID buf %#x IPP %#x "
	    "(at frame 0 %#x) RX %#x top %#x, packets %u CRC %u\n",
	    r->frames, FD_SLOTS, layout->native ? "FD + FULL" : "FD", r->interval_ns / 1000, r->buf_seen,
	    read_reg(hw->csid + CSID_BUF_STATUS), r->ipp_status,
	    r->ipp_first, rx,
	    read_reg(hw->csid + CSID_TOP_STATUS), packets, read_reg(hw->csid + 0x248));
	cam_log("cam_probe: ife: IFE top %#x/%#x PP violation %#x, bus IRQ %#x/%#x violation %#x overflow %#x image %#x, "
	    "WM Y %#x C %#x, CAMNOC errvld %#x, IPP measure %#x %#x %#x\n",
	    r->ife_status0, r->ife_status1, r->ipp_violation, read_reg(hw->ife + 0xc28), read_reg(hw->ife + 0xc2c),
	    r->bus_violation, r->overflow, r->image_error, read_reg(wy + 0x70), read_reg(wc + 0x70), r->camnoc_err,
	    r->measure[0], r->measure[1], r->measure[2]);
	if (verbose) {
		cam_log("cam_probe: ife: %u of %u init registers read back differently after the frames\n", r->readback_bad,
		    CAM_IFE_INIT_WRITES);
	}
	r->reset = ipp_teardown(hw);
	return on && r->stopped && r->reset && !*streaming && (!from_tpg || r->tpg_stopped) && r->frames == FD_SLOTS &&
	       !r->bus_violation &&
	       !r->overflow && !r->image_error && !r->ipp_violation && !(r->camnoc_err & 1u);
}

/* Pass, and *safe when nothing could still be writing (the caller may go on to level 4's streaming). */
static bool
cam_ife_capture(unsigned level, bool *safe)
{
	*safe = false;
	struct ife_capture_layout layout = ife_full_layout(level == 6);
	uint32_t full_bytes = layout.chroma_offset * 3 / 2;
	vm_size_t size = round_page(layout.praw_base + PRAW_BYTES);
	vm_offset_t kva;
	if (kmem_alloc(kernel_map, &kva, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		cam_log("cam_probe: level %u FAIL (frame buffer allocation)\n", level);
		*safe = true;
		return false;
	}
	struct hakios_smmu_context *ctx = hakios_smmu_claim(IFE_SID, IFE_SID_MASK, IFE_IOVA, size, "camera IFE");
	if (!ctx) {
		cam_log("cam_probe: level %u FAIL (IFE stream claim)\n", level);
		kmem_free(kernel_map, kva, size);
		*safe = true;
		return false;
	}
	vm_size_t mapped = 0;
	int map_error = map_buffer(ctx, IFE_IOVA, kva, size, &mapped);
	bool pass = !map_error, stopped = true, restored_all = true;
	unsigned use_cdm = 0;
	PE_parse_boot_argn("cam_ife_cdm", &use_cdm, sizeof(use_cdm));
	use_cdm = use_cdm || layout.native;
	struct ife_cdm *cdm = NULL;
	bool cdm_ready = !use_cdm;
	struct ife_cdm cdm_dma = { .idle = true };
	if (use_cdm && !map_error) {
		cdm = &cdm_dma;
		cdm_ready = ife_cdm_prepare(cdm, false);
	}
	if (use_cdm && !cdm_ready) {
		cam_log("cam_probe: ife: RT CDM0 replay buffer unavailable\n");
	}
	struct fd_stats st[FD_SLOTS], fs;
	unsigned sessions = 0;
	for (unsigned s = 0; !map_error && cdm_ready && s < FD_SESSIONS; s++) {
		memset((void *)kva, FD_FILL, size);
		flush_dcache(kva, (unsigned)size, FALSE);
		struct sensor_path p = { .plls = pixel_plls };
		struct fd_session r = { 0 };
		bool streaming = false;
		bool ok = sensor_path_up(&p);
		if (ok) {
			p.step = "IFE0 pixel path";
			/*
			 * Boot 6: clearing a CLC's module_cfg bit 0 does not bypass it (no frame at all), and the TPG
			 * overflowed IPP even at a quarter of its rate, so the sessions are the sensor again.
			 */
			/*
			 * Boot 9: PIXEL_RAW is the room at black (64, noise to 81), so every table's first entries
			 * decide the picture. The IMX789's own test pattern (SMIA 0x0601) gives known input over the
			 * real link: colour bars, then a solid mid grey, then the room.
			 */
			static const char *const variants[FD_SESSIONS] = { "colour bars, DMI 0x40 +0xc auto",
				                                           "colour bars, DMI 0x40 +8 auto",
				                                           "colour bars, DMI 0x100 +8 addressed" };
			const char *mode = variants[s];
			if (cdm) {
				mode = s == 1 ? "RT CDM0, live scene" : "RT CDM0, colour bars";
			}
			cam_log("cam_probe: ife: session %u: %s\n", s + 1, mode);
			ok = fd_frames(&p.hw, &r, &streaming, s == 0, s, cdm, &layout);
		}
		if (!ok) {
			cam_log("cam_probe: ife: session %u failed at %s\n", s + 1, p.step);
		}
		bool restored = sensor_path_down(&p, &streaming);
		bool clean = hakios_smmu_faults(ctx);
		flush_dcache(kva, (unsigned)size, FALSE);
		bool frames_ok = r.frames == FD_SLOTS;
		{
			const uint16_t *pr = (const uint16_t *)(kva + layout.praw_base);
			uint32_t lo = 0xffff, hi = 0, written = 0;
			uint64_t sum[4] = { 0 };
			for (uint32_t y = 0; y < RAW_HEIGHT; y += 2) {
				for (uint32_t x = 0; x < RAW_WIDTH; x += 2) {
					for (unsigned c = 0; c < 4; c++) {
						uint16_t v = pr[(y + c / 2) * RAW_WIDTH + x + c % 2];
						sum[c] += v;
						lo = MIN(lo, v);
						hi = MAX(hi, v);
						written += v != 0xa5a5;
					}
				}
			}
			uint32_t quads = RAW_WIDTH * RAW_HEIGHT / 4;
			const uint16_t *mid = pr + (RAW_HEIGHT / 2) * RAW_WIDTH;
			cam_log("cam_probe: ife: session %u PIXEL_RAW: %u/1000 written, %u-%u, 2x2 means %llu %llu / %llu %llu, mid row "
			    "%u %u %u %u %u %u %u %u\n", s + 1, (uint32_t)((uint64_t)written * 1000 / (quads * 4)), lo, hi,
			    sum[0] / quads, sum[1] / quads, sum[2] / quads, sum[3] / quads, mid[100], mid[101], mid[600], mid[601],
			    mid[2000], mid[2001], mid[3500], mid[3501]);
		}
		for (unsigned f = 0; f < FD_SLOTS; f++) {
			fd_stats((const uint8_t *)kva + f * FD_SLOT_BYTES, FD_WIDTH, FD_HEIGHT, FD_WIDTH, FD_Y_BYTES, &st[f]);
			cam_log("cam_probe: ife: session %u frame %u: Y %u/1000 written, %u-%u mean %u, U %u V %u, "
			    "Y grid %u %u %u %u / %u %u %u %u / %u %u %u %u\n", s + 1, f, st[f].written_permille, st[f].y_lo,
			    st[f].y_hi, st[f].y_mean, st[f].u_mean, st[f].v_mean, st[f].grid[0][0], st[f].grid[0][1],
			    st[f].grid[0][2], st[f].grid[0][3], st[f].grid[1][0], st[f].grid[1][1], st[f].grid[1][2],
			    st[f].grid[1][3], st[f].grid[2][0], st[f].grid[2][1], st[f].grid[2][2], st[f].grid[2][3]);
			frames_ok = frames_ok && st[f].written_permille >= 950 && st[f].y_hi > st[f].y_lo;
			if (f == 0) {
				const uint8_t *row = (const uint8_t *)kva + (FD_HEIGHT / 2) * FD_WIDTH;
				const uint8_t *uv = (const uint8_t *)kva + FD_Y_BYTES + (FD_HEIGHT / 4) * FD_WIDTH;
				cam_log("cam_probe: ife: session %u frame 0 mid row Y: %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u, "
				    "UV: %u,%u %u,%u %u,%u %u,%u %u,%u %u,%u %u,%u %u,%u\n", s + 1, row[20], row[60], row[100], row[140],
				    row[180], row[220], row[260], row[300], row[340], row[380], row[420], row[460], row[500], row[540],
				    row[580], row[620], uv[40], uv[41], uv[120], uv[121], uv[200], uv[201], uv[280], uv[281], uv[360],
				    uv[361], uv[440], uv[441], uv[520], uv[521], uv[600], uv[601]);
			}
			fd_stats((const uint8_t *)kva + FULL_OFFSET + f * layout.slot_bytes, layout.width, layout.height, layout.stride,
			    layout.chroma_offset, &fs);
			if (cdm) {
				frames_ok = frames_ok && fs.written_permille >= 950 && fs.y_hi > fs.y_lo;
			}
			cam_log("cam_probe: ife: session %u FULL %u: Y %u/1000 written, %u-%u mean %u, U %u V %u, "
			    "Y grid %u %u %u %u / %u %u %u %u / %u %u %u %u\n", s + 1, f, fs.written_permille, fs.y_lo, fs.y_hi,
			    fs.y_mean, fs.u_mean, fs.v_mean, fs.grid[0][0], fs.grid[0][1], fs.grid[0][2], fs.grid[0][3],
			    fs.grid[1][0], fs.grid[1][1], fs.grid[1][2], fs.grid[1][3], fs.grid[2][0], fs.grid[2][1],
			    fs.grid[2][2], fs.grid[2][3]);
		}
		cam_log("cam_probe: ife: session %u %s (frames %s, SMMU %s, stream stopped %u, restore %s)\n", s + 1,
		    ok && frames_ok && clean && restored ? "OK" : "FAILED", frames_ok ? "OK" : "bad", clean ? "clean" : "FAULTED",
		    (unsigned)!streaming, restored ? "OK" : "FAILED");
		pass = pass && ok && frames_ok && clean && restored;
		restored_all = restored_all && restored;
		sessions++;
		if (streaming) {
			stopped = false;
			break; /* the sensor would not stop: no more sessions */
		}
		if (cdm && !cdm->idle) {
			break;
		}
	}
	bool cdm_released = true;
	if (cdm) {
		cdm_released = ife_cdm_release(cdm);
	}
	int unmap_error = mapped ? hakios_smmu_unmap(ctx, IFE_IOVA, mapped) : 0;
	int release_error = hakios_smmu_release(ctx);
	cam_log("cam_probe: ife: %u sessions, IFE SID %#x IOVA %#llx bytes %#lx: map %d, unmap %d, release %d\n", sessions,
	    IFE_SID, IFE_IOVA, (unsigned long)size, map_error, unmap_error, release_error);
	pass = pass && cdm_released && !unmap_error && !release_error && sessions == FD_SESSIONS;
	*safe = stopped && cdm_released && !unmap_error && !release_error;
	if (*safe && sessions && !map_error) {
		static const char *const names[2][FD_SLOTS] = {
			{ "hakios-camera-fd0", "hakios-camera-fd1", "hakios-camera-fd2" },
			{ "hakios-camera-full0", "hakios-camera-full1", "hakios-camera-full2" },
		};
		bool published = true;
		for (unsigned f = 0; f < FD_SLOTS; f++) {
			for (unsigned k = 0; k < 2; k++) {
				unsigned n = (k ? 7 : 4) + f;
				published = (k ? cam_frame_publish(n, names[k][f], kva + FULL_OFFSET + f * layout.slot_bytes, layout.width,
				                     layout.height, layout.stride, 3)
				               : cam_frame_publish(n, names[k][f], kva + f * FD_SLOT_BYTES, FD_WIDTH, FD_HEIGHT,
				                     FD_WIDTH, 3)) &&
				    published;
				cam_frames[n].header.bytes = k ? full_bytes : FD_FRAME_BYTES;
				cam_frames[n].header.data_type = 0x3231564e; /* 'NV12' */
				cam_frames[n].header.bits = 8;
				cam_frames[n].header.packing = 0;
				cam_frames[n].header.valid = pass;
			}
		}
		cam_log("cam_probe: level %u %s (IFE0 pixel path, %u x %u and %u x %u NV12%s)\n", level,
		    pass ? "PASS" : "FAIL", FD_WIDTH, FD_HEIGHT, layout.width, layout.height,
		    published ? ", dump /dev/hakios-camera-fd0-2 and -full0-2" : ", frames not published");
		return pass;
	}
	if (*safe || (!map_error && !unmap_error && !release_error)) {
		kmem_free(kernel_map, kva, size);
	} else {
		cam_log("cam_probe: retaining FD buffer after uncertain SMMU teardown\n");
	}
	cam_log("cam_probe: level %u FAIL (pixel path%s)\n", level, restored_all ? "" : ", restore failed");
	return false;
}

/* ---- level 4: /dev/hakios-camera, the rear IMX789's mode 1 frames for Darwin ---- */

/*
 * The ABI of sys/hakios.camera.h. The first read after an open starts a session: the sensor path as
 * level 3 brings it up, the stock init and mode 1 tables, then RDI0 into a ring of STREAM_SLOTS
 * frames. After each buffer done the write master gets the next free slot and an address update in
 * the vertical blanking (about 1.4 ms in mode 1; without one it drops the next frame). CSID0's
 * buffer-done interrupt (GIC INTID 496, DT SPI 0x1d0, rising edge) does that switch to a slot the
 * thread armed beforehand, so the thread only has to re-arm within a frame. If no interrupt comes
 * with the first frame, the session falls back to sleeping until 3.5 ms before each frame is due
 * and spinning on the buffer-done status. A session ends at the last close, after STREAM_IDLE_MS without a read, or on a
 * fault, and its end puts back everything level 3 restores. Reads waiting when a session fails get
 * EIO; the next read starts another session. Only a teardown that could leave DMA running (the
 * stream or the write master would not stop, or the SMMU mapping would not go) keeps the camera off
 * for the rest of the run. cam_probe_fail=1 fails the first session after its third frame, to check
 * that recovery.
 *
 * Exposure: SMIA registers under group hold (0x0104): 0x0340 frame length, 0x0202 coarse integration,
 * 0x0204 analog gain. The frame header's gain is linear, STREAM_GAIN_UNITY for 1x; the register code is
 * 16384 - 16384 / gain (Sony's 14-bit global gain). The module file gives mode 1 64x at most. The
 * margin is the mode table's frame length less its coarse time (3144 - 3096 lines).
 */
#define STREAM_SLOTS          8u   /* frames kept: a photograph is of those from before its shutter (HAKIOS_CAMERA_PAST) */
#define STREAM_PICTURES       4u   /* the memory of their pictures, which nobody reads later: two slots share one */
#define STREAM_GAIN_UNITY     256u
#define STREAM_GAIN_MAX       (64u * STREAM_GAIN_UNITY)
#define STREAM_MARGIN         48u
#define STREAM_LINES_MIN      16u
#define STREAM_FRAME_LINES_MAX 0xfff0u
#define STREAM_IDLE_MS        1000u
#define STREAM_NO_FRAME_MS    1500u
#define STREAM_START_GAIN     (2u * STREAM_GAIN_UNITY)
#define STREAM_RING_BYTES     ((vm_size_t)STREAM_SLOTS * RAW_FRAME_BYTES)
#define STREAM_FULL_BASE      round_page(STREAM_RING_BYTES)
#define STREAM_IFE_DONE       (RDI0_BUF_DONE | FULL_BUF_DONE | FD_BUF_DONE | (stream_second.width && !(cam_ife_skip & 8) ? DISP_BUF_DONE : 0))
#define STREAM_SECOND_BYTES   0x800000u /* 1920 x 1440 P010: where the second picture goes when no surface is offered for it */
#define RDI0_RUP_AUP          (1u << 4 | 1u << 20)

static bool stream_ife, stream_ife_pref;
static unsigned stream_target_sensor;
static uint32_t stream_beside = HAKIOS_CAMERA_NONE;     /* HAKIOS_CAMERA_BESIDE: the sensor to have running as well */
static uint32_t cam_beside = 1;         /* kern.hakios.cam_beside: 0: none runs beside another (to measure what it costs) */
SYSCTL_UINT(_kern_hakios, OID_AUTO, cam_beside, CTLFLAG_RW | CTLFLAG_LOCKED, &cam_beside, 0,
    "1: the lens next in the zoom runs beside the one in use, so that the picture goes over between two frames; 0: it does not");
static struct ife_capture_layout stream_full, stream_full_default;
static uint32_t stream_target_full_w, stream_target_full_h, stream_full_max_slot_bytes;
static uint32_t stream_target_stride;
static struct stream_second {
	uint32_t width, height, stride;
} stream_second, stream_target_second;  /* the IFE's other picture (a view's cut[1]), as the session has it and as asked for */
static bool stream_hdr, stream_target_hdr;      /* HAKIOS_CAMERA_VIEW_HDR, likewise */
static uint32_t stream_pictures = STREAM_PICTURES;      /* as many as there is room for: of 4K in HDR two */
static bool stream_full_again;  /* the same size may do, but not the session: it has a view's crop and range */
static uint32_t stream_target_fps = 30u;
static bool stream_target_wide;

/* the mode of the sensor in use for what is asked for. Another size of frame than its usual one needs its lens shading. */
static unsigned
stream_mode_wanted(void)
{
	return cam_mode_pick(cam_cur, stream_target_fps, stream_target_wide, !stream_ife_pref || cam_cur->shaded);
}

/* whether another size of the IFE's picture was asked for than the session has */
static bool
stream_full_changed(void)
{
	return stream_target_full_w != stream_full.width || stream_target_full_h != stream_full.height ||
	       stream_target_stride != stream_full.stride || stream_full_again || stream_target_hdr != stream_hdr ||
	       memcmp(&stream_target_second, &stream_second, sizeof(stream_second)) != 0;
}
static bool cam_select_sensor(unsigned idx);

/*
 * IOSurfaces offered for the IFE's picture (HAKIOS_CAMERA_OFFER), each in a window of its own of the IFE's address space
 * behind the ring, and kept there while its pool has it. A steadied movie's pool goes round with 44, for the pictures the graph
 * looks ahead by, and its preview's with 7: with fewer places than that every frame's was mapped anew and its 27 MB flushed,
 * 4 ms and more of each. All under stream_lock.
 */
#define STREAM_MAPS           64u
#define STREAM_MAP_BYTES      0x1c00000u /* 4000 x 2250 P010 and what may lie between its planes */
enum { MAP_IDLE, MAP_OFFERED, MAP_SLOT };
static struct stream_map {
	void *surface;
	uint32_t sid, luma, chroma;     /* the IFE's addresses */
	vm_offset_t luma_kva, chroma_kva;
	vm_size_t bytes;
	uint8_t state, cut;             /* cut: which of the view's pictures it is for */
	bool forget;                    /* taken back while the IFE writes it: its frame is given to nobody */
	uint64_t used;
} stream_maps[STREAM_MAPS];
static struct hakios_smmu_context *stream_maps_ctx;    /* of the session that has frames; else NULL, and none is taken */
static uint32_t stream_maps_base;
static uint64_t stream_maps_uses;
/* the view asked for (its id 0: none, the whole frame), whether the session has still to be told, and what its frames have */
static struct hakios_camera_view stream_view;
static bool stream_view_pending;
static struct {
	uint8_t now, next;
	uint64_t from;          /* the frame next is of; 0: none */
} stream_view_id;

enum { SLOT_FREE, SLOT_WRITING, SLOT_READY, SLOT_READING };
static struct {
	uint8_t state, view;
	uint64_t sequence, time;
	uint32_t lines, gain, frame_lines, digital, focus;
	uint32_t luma[2], chroma[2];    /* where the IFE writes its pictures: the slot's own memory, or map's */
	struct stream_map *map[2];
} stream_slot[STREAM_SLOTS];

static uint32_t
stream_full_iova(unsigned slot)
{
	return (uint32_t)IFE_IOVA + (uint32_t)STREAM_FULL_BASE + slot * stream_full.slot_bytes; /* slot: stream_pictures is behind them */
}

static void
stream_arm(vm_offset_t csid, vm_offset_t ife, unsigned slot)
{
	write_reg(ife + IFE_WM_RDI0 + WM_ADDRESS, (uint32_t)IFE_IOVA + slot * RAW_FRAME_BYTES);
	if (stream_ife) {
		uint32_t fd = stream_full_iova(stream_pictures);
		write_reg(ife + IFE_WM_FULL_Y + WM_ADDRESS, stream_slot[slot].luma[0]);
		write_reg(ife + IFE_WM_FULL_C + WM_ADDRESS, stream_slot[slot].chroma[0]);
		if (stream_second.width) {
			write_reg(ife + IFE_WM_DISP_Y + WM_ADDRESS, stream_slot[slot].luma[1]);
			write_reg(ife + IFE_WM_DISP_C + WM_ADDRESS, stream_slot[slot].chroma[1]);
		}
		write_reg(ife + IFE_WM_FD_Y + WM_ADDRESS, fd);
		write_reg(ife + IFE_WM_FD_C + WM_ADDRESS, fd + FD_Y_BYTES);
	}
	write_reg(csid + CSID_RUP_AUP, RDI0_RUP_AUP | (stream_ife ? IPP_RUP_AUP : 0));
}

/* A slot is publishable only after both payloads have finished DMA. A repeated group
 * before its partners means the completions can no longer be paired reliably. */
static bool
stream_frame_done(uint32_t status, uint32_t *pending, bool *fault)
{
	uint32_t mask = stream_ife ? STREAM_IFE_DONE : RDI0_BUF_DONE;
	uint32_t completed = status & mask;
	if (status == UINT32_MAX || (*pending & completed)) {
		*fault = true;
		return false;
	}
	*pending |= completed;
	if (*pending != mask) {
		return false;
	}
	*pending = 0;
	return true;
}

/* the mode's frame length and line time, from its table (cam_tables_load() checks the frame length) */
#define STREAM_FRAME_LINES    CAM_TABLES_FRAME_LENGTH
#define STREAM_LINE_NS        ((uint32_t)(1000000000000ull / ((uint64_t)CAM_TABLES_FPS_MILLI * CAM_TABLES_FRAME_LENGTH)))


static vm_offset_t stream_ring;
/* under stream_lock: open, a read wants frames, frames coming, a fault for good, reads copying now */
static bool stream_open, stream_wanted, stream_streaming, stream_broken;
static unsigned stream_readers;
static uint64_t stream_given, stream_sequence, stream_last_read, stream_failures; /* stream_failures: sessions that failed */
static uint64_t stream_since; /* when the frames of this session began, in ms */
static uint64_t stream_sessions_count, stream_cur_frames, stream_cur_dropped;
static uint64_t stream_last_frames, stream_last_dropped, stream_last_ms;
static unsigned stream_read_errors;

SYSCTL_DECL(_kern_hakios);
static char cam_probe_cameras[64] = "";
SYSCTL_STRING(_kern_hakios, OID_AUTO, cameras, CTLFLAG_RD | CTLFLAG_LOCKED, cam_probe_cameras, 0,
    "cameras served by /dev/hakios-camera (sensor:name, space-separated)");
#define STREAM_DIGITAL_UNITY    CAMERA_DIGITAL_UNITY
static struct {
	uint32_t lines, gain, frame_lines, digital;
	bool pending;
	uint32_t focus;
	bool focus_pending;
} stream_ask = { 0, STREAM_START_GAIN, 0, STREAM_DIGITAL_UNITY, false, 0, false };  /* lines: cam_tables_load() */
struct stream_iq {
	uint32_t flags;
	uint32_t wb_r_q12, wb_g_q12, wb_b_q12;
	int16_t ccm_q7[9];
	bool has_ccm;
	bool pending;
};
static struct stream_iq stream_iq_ask = {
	.wb_r_q12 = 0x20b1u, /* req0-op0 daylight baseline */
	.wb_g_q12 = 0x1000u,
	.wb_b_q12 = 0x17e7u,
};
static struct {
	uint32_t lines, gain, frame_lines, digital;
	uint64_t from;
} stream_now, stream_next;
/* the digital gain the IFE is still to be given, and the frame it is for (0: none); what it was given last; whose that was */
static struct {
	uint32_t digital, given, sensor;
	uint64_t from;
} stream_gain = { .sensor = HAKIOS_CAMERA_NONE };

static uint32_t
ife_clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static uint32_t
ife_ccm_q7_field(int16_t v)
{
	int32_t c = v < -2048 ? -2048 : v > 2047 ? 2047 : v;
	return (uint32_t)c & 0xfffu;
}

/*
 * Push live 3A parameters into IFE0's shadow CLC registers. They latch atomically on the next
 * IPP_RUP_AUP (at ipp_configure() before frame 1, or stream_arm() on every subsequent frame).
 *
 * Register map (verified against Android snap-20261119-013855 req0-op0/req270-op1 and BPS):
 *   0x3b70..0x3b74: 4-ch digital gain, Q10, a channel in each half (req270-op1 set 0x181e181e = 6.03x; 1.0x is 0x04040404;
 *                   twin of BPS 0x2e70..0x2e74)
 *   0x3b78..0x3b84: 4-ch black level taken away before it, 64 of 1023 being 0x10000000 (twin of BPS 0x2e78..0x2e84)
 *   0x3d78..0x3d84: WB R/B gains (Q12) and round(2^24 / g) reciprocals (twin of BPS 0x3078..0x3084)
 *   0x4568..0x4570: Demosaic/ABF G/B/R gains, Q11 in upper 16 bits (twin of BPS 0x3868..0x3870)
 *   0x5868..0x587c: 3x3 CCM, signed 12-bit Q7, input columns R, B, G (twin of BPS 0x4b68..0x4b7c)
 */
static void
ife_apply_iq(vm_offset_t ife, const struct stream_iq *iq, bool reset_baseline)
{
	if (reset_baseline) {
		for (uint32_t c = 0; c < 4; c++) {
			write_reg(ife + 0x3b78 + 4 * c, 0x10000000u);
		}
		write_reg(ife + 0x3d70, 0x00006020u);
	}
	if (reset_baseline || (iq->flags & HAKIOS_CAMERA_IQ_GAINS)) {
		uint32_t wr = ife_clamp_u32(iq->wb_r_q12, 0x0800u, 0x7fffu);
		uint32_t wg = ife_clamp_u32(iq->wb_g_q12, 0x0800u, 0x7fffu);
		uint32_t wb = ife_clamp_u32(iq->wb_b_q12, 0x0800u, 0x7fffu);

		write_reg(ife + 0x3d78, wr);
		write_reg(ife + 0x3d7c, wb);
		write_reg(ife + 0x3d80, ((1u << 24) + wr / 2u) / wr);
		write_reg(ife + 0x3d84, ((1u << 24) + wb / 2u) / wb);

		write_reg(ife + 0x4568, (wg >> 1) << 16);
		write_reg(ife + 0x456c, (wb >> 1) << 16);
		write_reg(ife + 0x4570, (wr >> 1) << 16);
	}
	if ((iq->flags & HAKIOS_CAMERA_IQ_CCM) || (reset_baseline && iq->has_ccm)) {
		const int16_t *m = iq->ccm_q7;

		write_reg(ife + 0x5868, ife_ccm_q7_field(m[0]) | (ife_ccm_q7_field(m[6]) << 16));
		write_reg(ife + 0x586c, ife_ccm_q7_field(m[3]));
		write_reg(ife + 0x5870, ife_ccm_q7_field(m[2]) | (ife_ccm_q7_field(m[8]) << 16));
		write_reg(ife + 0x5874, ife_ccm_q7_field(m[5]));
		write_reg(ife + 0x5878, ife_ccm_q7_field(m[1]) | (ife_ccm_q7_field(m[7]) << 16));
		write_reg(ife + 0x587c, ife_ccm_q7_field(m[4]));
	}
}

/* the digital gain by itself: it goes with the exposure (camera_gain.h), not with the colours */
static void
ife_digital(vm_offset_t ife, uint32_t digital)
{
	const uint32_t word = ((ife_clamp_u32(digital, 0x0400u, 0xffffu) * 1028u + 2048u) >> 12) * 0x10001u;

	write_reg(ife + 0x3b70, word);
	write_reg(ife + 0x3b74, word);
	stream_gain.given = digital;
}

static uint32_t stream_fail_after;

static uint64_t
stream_ms(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static int
sysctl_cam_stats SYSCTL_HANDLER_ARGS
{
	char text[200];
	lck_mtx_lock(&stream_lock);
	bool active = stream_streaming;
	uint64_t sessions = stream_sessions_count;
	uint64_t cur_f = stream_cur_frames, cur_d = stream_cur_dropped;
	uint64_t cur_ms = active ? stream_ms() - stream_since : 0;
	uint64_t last_f = stream_last_frames, last_d = stream_last_dropped, last_ms = stream_last_ms;
	lck_mtx_unlock(&stream_lock);
	snprintf(text, sizeof(text), "state=%s sessions=%llu cur_frames=%llu cur_dropped=%llu cur_ms=%llu "
	    "last_frames=%llu last_dropped=%llu last_ms=%llu",
	    active ? "streaming" : "idle", sessions, cur_f, cur_d, cur_ms, last_f, last_d, last_ms);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, cam_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_cam_stats, "A",
    "IMX789 /dev/hakios-camera session frame and drop counters");

static void
stream_sleep_us(uint32_t us)
{
	/* No timer leeway: a plain kernel wait overslept by milliseconds and missed the address update. */
	uint64_t deadline;
	clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
	assert_wait_deadline_with_leeway((event_t)&stream_sleep_us, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
stream_limits(uint32_t *lines, uint32_t *gain, uint32_t *frame_lines)
{
	*gain = MIN(MAX(*gain, STREAM_GAIN_UNITY), STREAM_GAIN_MAX);
	*lines = MIN(MAX(*lines, STREAM_LINES_MIN), STREAM_FRAME_LINES_MAX - STREAM_MARGIN);
	if (*frame_lines == 0) {
		*frame_lines = MAX(*lines + STREAM_MARGIN, STREAM_FRAME_LINES);
	}
	*frame_lines = MIN(MAX(*frame_lines, STREAM_FRAME_LINES), STREAM_FRAME_LINES_MAX);
	*lines = MIN(*lines, *frame_lines - STREAM_MARGIN);
}

static bool
stream_exposure(vm_offset_t cci, uint32_t lines, uint32_t gain, uint32_t frame_lines)
{
	if (!cci_table(cci, cam_holdon_regs, cam_holdon_count, "group hold")) {
		return false;
	}
	bool ok;
	if (wired->exp_kind == EXP_S5K) {
		uint32_t code = (uint32_t)(((uint64_t)gain * 32u + STREAM_GAIN_UNITY / 2u) / STREAM_GAIN_UNITY);
		code = MIN(MAX(code, 32u), 2048u);
		ok = cci_write16(cci, 0x0340, (uint16_t)frame_lines) &&
		     cci_write16(cci, 0x0202, (uint16_t)lines) &&
		     cci_write16(cci, 0x0204, (uint16_t)code);
	} else if (wired->exp_kind == EXP_OV16) {
		uint32_t code = (uint32_t)(((uint64_t)gain * 256u + STREAM_GAIN_UNITY / 2u) / STREAM_GAIN_UNITY);
		code = MIN(MAX(code, 256u), 0x0f80u);
		ok = cci_write8(cci, 0x380e, (uint8_t)(frame_lines >> 8)) && cci_write8(cci, 0x380f, (uint8_t)frame_lines) &&
		     cci_write8(cci, 0x3501, (uint8_t)(lines >> 8)) && cci_write8(cci, 0x3502, (uint8_t)lines) &&
		     cci_write8(cci, 0x3508, (uint8_t)(code >> 8)) && cci_write8(cci, 0x3509, (uint8_t)code);
	} else {
		uint32_t scale = wired->gain_scale ? wired->gain_scale : 16384u;
		uint32_t code = scale - (uint32_t)(((uint64_t)scale * STREAM_GAIN_UNITY + gain / 2) / gain);
		ok = cci_write8(cci, 0x0340, (uint8_t)(frame_lines >> 8)) && cci_write8(cci, 0x0341, (uint8_t)frame_lines) &&
		     cci_write8(cci, 0x0202, (uint8_t)(lines >> 8)) && cci_write8(cci, 0x0203, (uint8_t)lines) &&
		     cci_write8(cci, 0x0204, (uint8_t)(code >> 8)) && cci_write8(cci, 0x0205, (uint8_t)code);
	}
	return ok && cci_table(cci, cam_holdoff_regs, cam_holdoff_count, "group release");
}

/* The slot's picture goes to its own memory again; the second to what all share, for nobody. */
static void
stream_slot_own(unsigned slot, unsigned cut)
{
	stream_slot[slot].map[cut] = NULL;
	stream_slot[slot].luma[cut] = cut ? stream_full_iova(stream_pictures) + FD_SLOT_BYTES : stream_full_iova(slot % stream_pictures);
	stream_slot[slot].chroma[cut] = stream_slot[slot].luma[cut] +
	    (cut ? stream_second.stride * stream_second.height : stream_full.chroma_offset);
}

/* The slot about to be armed: the surfaces offered longest for its pictures, if there are any. Under stream_lock. */
static void
stream_slot_prepare(unsigned slot)
{
	for (unsigned cut = 0; stream_ife && cut < (stream_second.width ? 2u : 1u); cut++) {
		struct stream_map *m = NULL;

		if (stream_slot[slot].map[cut]) {
			continue;       /* (one whose frame nobody took is written again) */
		}
		stream_slot_own(slot, cut);
		for (unsigned i = 0; i < STREAM_MAPS; i++) {
			struct stream_map *at = &stream_maps[i];

			if (at->state == MAP_OFFERED && at->cut == cut && (!m || at->used < m->used)) {
				m = at;
			}
		}
		if (m) {
			m->state = MAP_SLOT;
			stream_slot[slot].map[cut] = m;
			stream_slot[slot].luma[cut] = m->luma;
			stream_slot[slot].chroma[cut] = m->chroma;
		}
	}
}

/* A frame is done in the slot: true if somebody may have it. Under stream_lock. */
static bool
stream_slot_done(unsigned slot)
{
	bool wanted = true;

	for (unsigned cut = 0; cut < 2; cut++) {
		struct stream_map *m = stream_slot[slot].map[cut];

		if (m && m->forget) {
			m->forget = false;
			m->state = MAP_IDLE;
			stream_slot_own(slot, cut);
			wanted = false;
		}
	}
	return wanted;
}

/* A surface out of the IFE's address space, and let go. */
static bool
stream_unmap(struct hakios_smmu_context *ctx, struct stream_map *m)
{
	if (hakios_smmu_unmap(ctx, stream_maps_base + (uint32_t)(m - stream_maps) * STREAM_MAP_BYTES, m->bytes)) {
		return false;
	}
	hakios_surface_drop(m->surface);
	bzero(m, sizeof(*m));
	return true;
}

/* All of them, the IFE stopped and no reader left; false if one would not go. */
static bool
stream_unmap_all(struct hakios_smmu_context *ctx)
{
	bool gone = true;

	lck_mtx_lock(&stream_lock);
	for (unsigned i = 0; i < STREAM_SLOTS; i++) {
		stream_slot[i].map[0] = stream_slot[i].map[1] = NULL;
	}
	for (unsigned i = 0; i < STREAM_MAPS; i++) {
		if (stream_maps[i].surface) {
			gone = stream_unmap(ctx, &stream_maps[i]) && gone;
		}
	}
	lck_mtx_unlock(&stream_lock);
	return gone;
}

static uint32_t
stream_offers_held(unsigned cut)
{
	uint32_t n = 0;

	for (unsigned i = 0; i < STREAM_MAPS; i++) {
		n += stream_maps[i].state != MAP_IDLE && !stream_maps[i].forget && stream_maps[i].cut == cut;
	}
	return n;
}

static void
stream_offers_back(void)
{
	for (unsigned i = 0; i < STREAM_SLOTS; i++) {
		for (unsigned cut = 0; cut < 2; cut++) {
			struct stream_map *m = stream_slot[i].map[cut];

			if (m && stream_slot[i].state == SLOT_WRITING) {
				m->forget = true;
			} else if (m && stream_slot[i].state != SLOT_READING) {
				m->state = MAP_IDLE;
				stream_slot[i].map[cut] = NULL;
				stream_slot[i].state = SLOT_FREE;
			}
		}
	}
	for (unsigned i = 0; i < STREAM_MAPS; i++) {
		if (stream_maps[i].state == MAP_OFFERED) {
			stream_maps[i].state = MAP_IDLE;
		}
	}
}

/* Takes over the hold on SURFACE when it returns 0. Under stream_lock. */
static int
stream_offer_locked(void *surface, uint32_t sid, unsigned cut, const struct hakios_surface_view *v)
{
	const struct stream_second want = cut ? stream_second :
	    (struct stream_second){ stream_full.width, stream_full.height, stream_full.stride };
	struct stream_map *m = NULL;

	if (!stream_maps_ctx || !stream_streaming || stream_view.id == 0 || stream_full_changed()) {
		return ESTALE;
	}
	if (v->planes != 2 || want.width == 0 || v->width != want.width || v->height != want.height ||
	    v->plane[0].stride != want.stride || v->plane[1].stride != want.stride ||
	    v->plane[0].rows < v->height || v->plane[1].rows < v->height / 2 || v->plane[1].at < v->plane[0].at) {
		return EINVAL;
	}
	/* (one that nobody else has any more, its pool gone or grown smaller, is let go: a place is looked at each time) */
	static unsigned turn;
	struct stream_map *const old = &stream_maps[turn++ % STREAM_MAPS];
	if (old->surface && old->state == MAP_IDLE && hakios_surface_alone(old->surface)) {
		(void)stream_unmap(stream_maps_ctx, old);
	}
	for (unsigned i = 0; i < STREAM_MAPS; i++) {
		struct stream_map *at = &stream_maps[i];

		if (at->surface == surface) {
			if (at->state != MAP_IDLE) {
				return EBUSY;
			}
			hakios_surface_drop(surface);   /* (held once already) */
			m = at;
			goto offered;
		}
	}
	for (unsigned i = 0; i < STREAM_MAPS; i++) {
		struct stream_map *at = &stream_maps[i];

		if (at->state == MAP_IDLE && (!m || (m->surface && (!at->surface || at->used < m->used)))) {
			m = at;
		}
	}
	if (!m || (m->surface && !stream_unmap(stream_maps_ctx, m))) {
		return ENOSPC;
	}
	vm_offset_t luma = (vm_offset_t)v->plane[0].at, chroma = (vm_offset_t)v->plane[1].at, from = luma & ~(vm_offset_t)0xfff;
	vm_size_t bytes = ((chroma + (vm_size_t)v->plane[1].stride * (v->height / 2) + 0xfff) & ~(vm_offset_t)0xfff) - from;
	uint32_t iova = stream_maps_base + (uint32_t)(m - stream_maps) * STREAM_MAP_BYTES;
	if (bytes > STREAM_MAP_BYTES) {
		return EINVAL;
	}
	int error = hakios_smmu_map_kva(stream_maps_ctx, iova, from, bytes, HAKIOS_SMMU_READ | HAKIOS_SMMU_WRITE);
	if (error) {
		return error;
	}
	/* What the processors wrote there goes out now, not over a frame later; from here on they only read it. */
	flush_dcache(from, (unsigned)bytes, FALSE);
	*m = (struct stream_map){ .surface = surface, .sid = sid, .luma = iova + (uint32_t)(luma - from),
		.chroma = iova + (uint32_t)(chroma - from), .luma_kva = luma, .chroma_kva = chroma, .bytes = bytes };
offered:
	m->cut = (uint8_t)cut;
	m->state = MAP_OFFERED;
	m->used = ++stream_maps_uses;
	return 0;
}

static int
stream_offer(struct hakios_camera_offer *o)
{
	struct hakios_surface_view v;
	void *surface = o->surface ? hakios_surface_hold(o->surface, &v) : NULL;
	int error = 0;

	if (o->cut > 1 || (o->surface && !surface)) {
		if (surface) {
			hakios_surface_drop(surface);
		}
		return EINVAL;
	}
	lck_mtx_lock(&stream_lock);
	if (surface) {
		error = stream_offer_locked(surface, o->surface, o->cut, &v);
	} else {
		stream_offers_back();
	}
	o->held = stream_offers_held(o->cut);
	lck_mtx_unlock(&stream_lock);
	if (error) {
		hakios_surface_drop(surface);
	}
	return error;
}

/*
 * The oldest slot that is neither being read nor the one just written; -1 if none. Under stream_lock. Not one whose picture's
 * memory another has that is read, written or new, unless there is no other. (New: the last one counted, before the one just
 * done. One more of them, and the slots go round four at a time.)
 */
static int
stream_pick(int writing)
{
	int pick = -1, any = -1;
	for (int i = 0; i < (int)STREAM_SLOTS; i++) {
		if (i == writing || stream_slot[i].state == SLOT_READING || stream_slot[i].state == SLOT_WRITING) {
			continue;
		}
		if (any < 0 || stream_slot[i].sequence < stream_slot[any].sequence) {
			any = i;
		}
		bool shared = false;
		for (int k = i % (int)stream_pictures; k < (int)STREAM_SLOTS; k += (int)stream_pictures) {
			shared |= k != i && (k == writing || stream_slot[k].state == SLOT_READING || stream_slot[k].state == SLOT_WRITING ||
			    (stream_slot[k].state == SLOT_READY && stream_slot[k].sequence >= stream_sequence));
		}
		if (!shared && (pick < 0 || stream_slot[i].sequence < stream_slot[pick].sequence)) {
			pick = i;
		}
	}
	return pick >= 0 ? pick : any;
}

/* The pictures of frames passed over, which nobody reads any more: their surfaces are for the next ones. Under stream_lock. */
static void
stream_pictures_back(void)
{
	for (unsigned i = 0; i < STREAM_SLOTS; i++) {
		for (unsigned cut = 0; stream_slot[i].state == SLOT_READY && stream_slot[i].sequence < stream_given && cut < 2; cut++) {
			struct stream_map *m = stream_slot[i].map[cut];

			if (m) {
				m->state = m->forget ? MAP_IDLE : MAP_OFFERED;
				m->forget = false;
				stream_slot_own(i, cut);
			}
		}
	}
}

/*
 * CSID0's frames by interrupt. A slot's addresses are given to the write masters when the frame before it begins, and taken
 * over when its own does (the paths' "update done"): a whole frame ahead, as Qualcomm's driver has it. Given when the frame
 * before was written, as they were at first, they had the pause between two frames, 0.9 ms in the mode for 60 of them; with the
 * memory busy the last of a frame comes later than that, and the one after it was never written: 5 in 100 of a 4K60 movie's
 * frames, and nothing said so. The handler gives and counts; the thread does the bookkeeping and has the next slot ready
 * (armed) once a frame is done. Routed to the line: buffer done (top IRQ bit 13; RX bit 2 and RDI0 bit 8 come too, after every
 * level 2 frame) and the paths' update done.
 */
#define CSID0_INTID        CAMERA.csid_interrupt
#define CSID_TOP_BUF_DONE  (1u << 13)
#define CSID_TOP_IPP       (1u << 4)
#define CSID_TOP_RDI0      (1u << 8)
#define CSID_PATH_UPDATED  (1u << 23)   /* of a path's status: what was written for the frame that begins is taken over */
#define STREAM_IRQ_STRAYS  64u
#define STREAM_IRQ_AFRESH  64u  /* so often in a session: another one */
#if defined(GENERIC_GIC_V3_IRQ)
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context);
extern void gic_v3_spi_detach(uint32_t intid);
#endif
static struct {
	vm_offset_t csid, ife;
	int armed;          /* slot for the frame after those given, -1 none (stream_irq_give) */
	uint8_t given[STREAM_SLOTS]; /* the slots given, in turn: the nth buffer done is the nth one's */
	uint32_t gives;     /* how many were ... */
	uint32_t begun;     /* ... and the frames of how many have begun */
	uint32_t updated;   /* the paths that have taken over what is given, of the frame that begins */
	uint32_t frames;    /* buffer dones */
	uint32_t strays;    /* interrupts with nothing to do, since the last one */
	uint32_t stray_top; /* top status bits besides buffer done that came with interrupts */
	uint64_t time;      /* mach time of the last buffer done */
	uint32_t pending;   /* the buffers done of a frame that is not whole yet, */
	uint64_t since;     /* ... from when on; and the frames done with, whole or not: all three the handler's */
	uint32_t counted;
	uint64_t ms;        /* a millisecond of its clock */
	uint32_t together, afresh; /* interrupts with the last of one frame and the first of the next; how often that did not add up */
	bool adrift;        /* it does not: none is given till the thread has begun afresh */
	bool fault;
} stream_irq = { .armed = -1 };
extern boolean_t ml_set_interrupts_enabled(boolean_t);
static LCK_GRP_DECLARE(stream_irq_group, "hakios-camera-irq");
static LCK_SPIN_DECLARE(stream_irq_lock, &stream_irq_group);    /* gives, begun, updated: with interrupts off */

/*
 * The buffers BUF says are done, at NOW: true when a frame is whole with them, the counted'th. Its raw data and its pictures are
 * done one after the other, each with a bit. An interrupt held off for most of a frame, 4 ms at 240 a second, finds the last of one
 * and the first of the next at once. What is done again within 1 ms is the same one, not cleared yet. And where a buffer never
 * came, or two frames' came at once, whose the next ones are is a guess: adrift, until all those given are written
 * (stream_irq_afresh).
 */
static bool
stream_irq_whole(uint32_t buf, uint32_t mask, uint64_t now, uint64_t ms)
{
	const uint32_t done = buf & mask, again = stream_irq.pending & done;
	const bool whole = (stream_irq.pending | done) == mask, next = again && now - stream_irq.since > ms;

	if (stream_irq.adrift) {
		return false;
	}
	if (next && !whole) {
		stream_irq.afresh++;
		stream_irq.adrift = true;
		return false;
	}
	if (next || (stream_irq.pending == 0 && done)) {
		stream_irq.since = now;
	}
	stream_irq.pending = !whole ? stream_irq.pending | done : next ? again : 0;
	stream_irq.together += next;
	stream_irq.counted += whole;
	if (whole && stream_irq.counted + 1 < stream_irq.begun) {
		stream_irq.afresh++;    /* (all of two at once look like one: the third has begun) */
		stream_irq.adrift = true;
	}
	return whole;
}

/* The armed slot to the write masters, unless a frame has not begun yet whose addresses would be written over. Under stream_irq_lock. */
static void
stream_irq_give(void)
{
	const int next = stream_irq.armed;

	if (next >= 0 && stream_irq.begun == stream_irq.gives && stream_irq.csid && !stream_irq.adrift) {
		stream_arm(stream_irq.csid, stream_irq.ife, (unsigned)next);
		stream_irq.given[stream_irq.gives++ % STREAM_SLOTS] = (uint8_t)next;
		__atomic_store_n(&stream_irq.armed, -1, __ATOMIC_RELEASE);
	}
}

static __unused void
stream_irq_arrived(__unused void *context, __unused uint32_t intid)
{
	vm_offset_t csid = __atomic_load_n(&stream_irq.csid, __ATOMIC_ACQUIRE);
	if (!csid) {
		return;
	}
	const uint32_t paths = CSID_TOP_RDI0 | (stream_ife ? CSID_TOP_IPP : 0);
	for (unsigned pass = 0; pass < 4; pass++) {
		uint32_t top = read_reg(csid + CSID_TOP_STATUS), buf = read_reg(csid + CSID_BUF_STATUS);
		const uint32_t rdi = read_reg(csid + CSID_RDI_STATUS), ipp = stream_ife ? read_reg(csid + CSID_IPP_STATUS) : 0;
		const uint32_t updated = (rdi & CSID_PATH_UPDATED ? CSID_TOP_RDI0 : 0) | (ipp & CSID_PATH_UPDATED ? CSID_TOP_IPP : 0);
		bool fault = false;

		if (pass != 0 && updated == 0 && !(buf & (stream_ife ? STREAM_IFE_DONE : RDI0_BUF_DONE))) {
			break;          /* (what came meanwhile would have had no edge of its own) */
		}
		lck_spin_lock(&stream_irq_lock);
		stream_irq.updated |= updated;
		if (stream_irq.updated == paths) {
			stream_irq.updated = 0;
			stream_irq.begun += stream_irq.begun != stream_irq.gives;
		}
		fault = buf == UINT32_MAX || stream_irq.afresh >= STREAM_IRQ_AFRESH;
		const bool done = !fault && stream_irq_whole(buf, stream_ife ? STREAM_IFE_DONE : RDI0_BUF_DONE, mach_absolute_time(), stream_irq.ms);
		if (done) {
			const uint32_t frames = stream_irq.counted;

			if (stream_irq.begun < frames) {
				stream_irq.begun = frames;      /* (its beginning was not seen: before the line was up) */
				stream_irq.updated = 0;
			}
			stream_irq.gives = MAX(stream_irq.gives, frames);
			/* (one comes now and then for what a pass before has dealt with: a storm is many with no frame among them) */
			if (__atomic_load_n(&stream_irq.strays, __ATOMIC_RELAXED) < STREAM_IRQ_STRAYS) {
				__atomic_store_n(&stream_irq.strays, 0, __ATOMIC_RELAXED);
			}
			__atomic_store_n(&stream_irq.time, mach_absolute_time(), __ATOMIC_RELAXED);
			__atomic_store_n(&stream_irq.frames, frames, __ATOMIC_RELEASE);
		}
		stream_irq_give();
		lck_spin_unlock(&stream_irq_lock);
		if (fault) {
			__atomic_store_n(&stream_irq.fault, true, __ATOMIC_RELEASE);
			write_reg(csid + CSID_TOP_MASK, 0);
		} else if (updated == 0 && !(buf & (stream_ife ? STREAM_IFE_DONE : RDI0_BUF_DONE)) &&
		    __atomic_add_fetch(&stream_irq.strays, 1, __ATOMIC_RELAXED) >= STREAM_IRQ_STRAYS) {
			write_reg(csid + CSID_TOP_MASK, 0); /* a storm: the thread sees the strays and polls instead */
		}
		write_reg(csid + CSID_BUF_CLEAR, buf);
		write_reg(csid + CSID_RDI_CLEAR, rdi);
		if (stream_ife) {
			write_reg(csid + CSID_IPP_CLEAR, ipp);
		}
		if (top & ~(CSID_TOP_BUF_DONE | paths)) {
			write_reg(csid + CSID_RX_CLEAR, UINT32_MAX);
			__atomic_fetch_or(&stream_irq.stray_top, top, __ATOMIC_RELAXED);
		}
		write_reg(csid + CSID_TOP_CLEAR, top);
		write_reg(csid + CSID_IRQ_CMD, 1);
		if (done || fault || stream_irq.adrift || __atomic_load_n(&stream_irq.strays, __ATOMIC_RELAXED) >= STREAM_IRQ_STRAYS) {
			thread_wakeup((event_t)&stream_irq.frames);
		}
		if (fault) {
			break;
		}
	}
}

/* Wait up to ms for the interrupt count to pass seen; the count now. */
static uint32_t
stream_irq_wait(uint32_t seen, uint32_t ms, bool leaving)
{
	assert_wait_timeout((event_t)&stream_irq.frames, THREAD_UNINT, ms, NSEC_PER_MSEC);
	uint32_t now = __atomic_load_n(&stream_irq.frames, __ATOMIC_ACQUIRE);
	if (now != seen || __atomic_load_n(&stream_irq.fault, __ATOMIC_ACQUIRE) || __atomic_load_n(&stream_irq.adrift, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&stream_open, __ATOMIC_RELAXED) ||
	    (!leaving && __atomic_load_n(&stream_target_sensor, __ATOMIC_RELAXED) != active_sensor)) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return now;
	}
	thread_block(THREAD_CONTINUE_NULL);
	return __atomic_load_n(&stream_irq.frames, __ATOMIC_ACQUIRE);
}

static bool stream_irq_off; /* the line stormed or stayed silent: later sessions poll */
static bool stream_irq_attached;

/*
 * Hand the frames back to polling: the line goes, the armed slot and one given for a frame to come are free again. Under no
 * lock. The slot that is being written, or -1.
 */
static int
stream_irq_stop(vm_offset_t csid)
{
#if defined(GENERIC_GIC_V3_IRQ)
	if (stream_irq_attached) {
		gic_v3_spi_detach(CSID0_INTID); /* no handler running when it returns */
		stream_irq_attached = false;
	}
#endif
	__atomic_store_n(&stream_irq.csid, 0, __ATOMIC_RELEASE);
	if (csid) {
		write_reg(csid + CSID_TOP_MASK, UINT32_MAX);
		write_reg(csid + CSID_RDI_MASK, 0x7fff); /* as cam_rdi_start */
		write_reg(csid + CSID_RX_MASK, 0x0fffffff);
	}
	lck_mtx_lock(&stream_lock);
	int armed = __atomic_exchange_n(&stream_irq.armed, -1, __ATOMIC_ACQ_REL);
	if (armed >= 0 && stream_slot[armed].state == SLOT_WRITING) {
		stream_slot[armed].state = SLOT_FREE;
	}
	/* (the handler runs no more) */
	int writing = -1;
	for (uint32_t i = stream_irq.frames; i != stream_irq.gives; i++) {
		const unsigned slot = stream_irq.given[i % STREAM_SLOTS];

		if (writing < 0) {
			writing = (int)slot;
		} else if (stream_slot[slot].state == SLOT_WRITING) {
			stream_slot[slot].state = SLOT_FREE;
		}
	}
	stream_irq.gives = stream_irq.frames;
	lck_mtx_unlock(&stream_lock);
	return writing;
}

/* Route RDI0 buffer done to CSID0's line and arm slot 1 for the first frame; false if it cannot. */
static bool
stream_irq_start(const struct sensor_hw *hw)
{
#if defined(GENERIC_GIC_V3_IRQ)
	if (stream_irq_off) {
		return false;
	}
	lck_mtx_lock(&stream_lock);
	stream_slot[1].state = SLOT_WRITING;
	lck_mtx_unlock(&stream_lock);
	stream_irq.ife = hw->ife;
	stream_irq.pending = 0;
	__atomic_store_n(&stream_irq.fault, false, __ATOMIC_RELAXED);
	__atomic_store_n(&stream_irq.frames, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&stream_irq.strays, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&stream_irq.stray_top, 0, __ATOMIC_RELAXED);
	/* (slot 0 has the first frame: its addresses are with the write masters) */
	stream_irq.given[0] = 0;
	stream_irq.gives = 1;
	stream_irq.begun = stream_irq.updated = 0;
	stream_irq.counted = stream_irq.together = stream_irq.afresh = 0;
	stream_irq.adrift = false;
	nanoseconds_to_absolutetime(NSEC_PER_MSEC, &stream_irq.ms);
	__atomic_store_n(&stream_irq.armed, 1, __ATOMIC_RELAXED);
	/* Boot 6: with RX and RDI0 unmasked (cam_rdi_start) the line stormed on top bit 2, RX, whatever the top mask. */
	write_reg(hw->csid + CSID_RX_MASK, 0);
	write_reg(hw->csid + CSID_RDI_MASK, 0);
	write_reg(hw->csid + CSID_RX_CLEAR, UINT32_MAX);
	write_reg(hw->csid + CSID_RDI_CLEAR, UINT32_MAX);
	if (stream_ife) {
		write_reg(hw->csid + CSID_IPP_MASK, 0);
		write_reg(hw->csid + CSID_IPP_CLEAR, UINT32_MAX);
	}
	write_reg(hw->csid + CSID_RDI_MASK, CSID_PATH_UPDATED);
	if (stream_ife) {
		write_reg(hw->csid + CSID_IPP_MASK, CSID_PATH_UPDATED);
	}
	write_reg(hw->csid + CSID_TOP_MASK, CSID_TOP_BUF_DONE | CSID_TOP_RDI0 | (stream_ife ? CSID_TOP_IPP : 0));
	write_reg(hw->csid + CSID_TOP_CLEAR, UINT32_MAX);
	write_reg(hw->csid + CSID_BUF_CLEAR, UINT32_MAX);
	write_reg(hw->csid + CSID_IRQ_CMD, 1);
	__atomic_store_n(&stream_irq.csid, hw->csid, __ATOMIC_RELEASE);
	if (gic_v3_spi_attach(CSID0_INTID, true, stream_irq_arrived, NULL) != KERN_SUCCESS) {
		cam_log("cam_probe: stream: CSID0 interrupt %u attach failed; polling\n", CSID0_INTID);
		stream_irq_off = true;
		(void)stream_irq_stop(hw->csid);
		return false;
	}
	stream_irq_attached = true;
	return true;
#else
	(void)hw;
	return false;
#endif
}

/* Polling from here: the slot the write master writes now (one given for the frame after it loses one). */
static int
stream_irq_fallback(vm_offset_t csid, int writing)
{
	int sw = stream_irq_stop(csid);
	if (sw < 0 || sw == writing) {
		return writing;
	}
	lck_mtx_lock(&stream_lock);
	if (stream_slot[writing].state == SLOT_WRITING) {
		stream_slot[writing].state = SLOT_FREE;
	}
	stream_slot[sw].state = SLOT_WRITING;
	lck_mtx_unlock(&stream_lock);
	return sw;
}

/*
 * How much time and gain each sensor needs for a picture as bright, against the others (256ths): learned at every change of
 * lens, from the exposure before it and the one the new lens has come to, for the next one's first frame to be as bright.
 * [1]: where one of the two had all the gain there is. That says how dark the room is, and how much darker still the picture
 * of that lens -- but for the way back it is the very thing. 0: not learned; the other is taken then (camera_need()).
 */
static uint32_t lens_needs[2][4];

static uint32_t
lens_need(unsigned idx, bool dark)
{
	return camera_need(lens_needs[dark][idx] != 0 ? lens_needs[dark] : lens_needs[!dark], idx);
}
static uint32_t lens_unanswered;        /* a bit for each that failed beside another: not tried again until the camera is opened anew */

static uint32_t
lens_line_ns(const struct cam_sensor_tab *t)
{
	return (uint32_t)(1000000000000ull / ((uint64_t)t->fps_milli * t->frame_length));
}

/* The wired sensor's exposure for a picture as bright as the active one's now. */
static void
lens_expose_as(struct cam_lens *l, unsigned idx)
{
	const struct camera_exposure now = { stream_now.lines, stream_now.gain, stream_now.digital };
	const struct camera_sensor_limits limits = { lens_line_ns(wired), STREAM_LINES_MIN, STREAM_FRAME_LINES_MAX - STREAM_MARGIN,
		STREAM_GAIN_UNITY, STREAM_GAIN_MAX };
	const bool dark = camera_exposure_dark(&now, STREAM_GAIN_MAX);
	const struct camera_exposure e = camera_exposure_as(&now, STREAM_LINE_NS, lens_need(active_sensor, dark), lens_need(idx, dark), &limits);

	l->lines = e.lines;
	l->gain = e.gain;
	l->digital = e.digital;
	l->frame_lines = MAX(l->lines + STREAM_MARGIN, wired->frame_length);
}

/*
 * After a frame, some of what there is to do for the sensor beside the active one (HAKIOS_CAMERA_BESIDE): it is powered, its
 * tables are written and it streams, into a CSIPHY nobody listens to, with the exposure the picture has. When the zoom comes to
 * it, stream_session() has only the CSID's input to change. What is not asked for any more goes down. A few milliseconds at
 * a time, between two frames of the picture there is; what fails takes nothing from that one.
 */
#define LENS_SLICE_US   7000u
static bool
lens_may_run(uint32_t idx, uint32_t fps)
{
	return idx < 4 && idx != active_sensor && sensor_tabs[idx].loaded && fps <= 60 && cam_beside != 0 &&
	    !(lens_unanswered & 1u << idx) && (!stream_ife_pref || sensor_tabs[idx].shaded ||
	    idx == hakios_board()->cameras.darwin_sensor);
}

static void
lens_beside(struct sensor_path *p, uint64_t frame)
{
	lck_mtx_lock(&stream_lock);
	/* (one the picture is to go over to and waits for comes first) */
	uint32_t idx = stream_target_sensor != active_sensor ? stream_target_sensor : stream_beside;
	const uint32_t fps = stream_target_fps;
	const bool wide = stream_target_wide;
	lck_mtx_unlock(&stream_lock);

	if (!lens_may_run(idx, fps)) {
		idx = HAKIOS_CAMERA_NONE;
	}
	const unsigned mode = idx < 4 ? cam_mode_pick(&sensor_tabs[idx], fps, wide, !stream_ife_pref || sensor_tabs[idx].shaded) : 0;

	for (unsigned i = 0; i < 4; i++) {
		struct cam_lens *l = &lenses[i];

		if (i == active_sensor || !l->mapped || (i == idx && l->mode == mode)) {
			continue;
		}
		if (l->focus != HAKIOS_CAMERA_NO_FOCUS && l->focus > 2 * AF_STEP) {
			lens_wire(i);
			(void)af_walk(l->cci, l->focus - 2 * AF_STEP, 3000);    /* (down gently, a part at a time) */
			lens_wire(active_sensor);
		} else {
			cam_log("cam_probe: beside: the %s goes off\n", hakios_board()->cameras.sensors[i].chip);
			(void)lens_down(p, i);
		}
		return;
	}
	if (idx >= 4 || frame < 3) {
		return;
	}
	struct cam_lens *l = &lenses[idx];
	uint64_t slice;
	bool ok = true;

	if (!l->mapped && sensor_tabs[idx].mode != mode) {
		cam_mode_use(&sensor_tabs[idx], mode);
	}
	nanoseconds_to_absolutetime((uint64_t)LENS_SLICE_US * NSEC_PER_USEC, &slice);
	lens_wire(idx);
	if (l->stage != LENS_READY) {
		lens_expose_as(l, idx);
		ok = lens_step(p, mach_absolute_time() + slice);
	} else if (!l->running) {
		csiphy_start(l->phy, CAM_TABLES_SETTLE);
		ok = l->running = sensor_stream_set(l->cci, true);
		cam_log("cam_probe: beside: the %s %s, mode %u, exposure %u lines gain %u/%u\n", WIRED->chip, ok ? "runs" : "does not start",
		    wired->modes[wired->mode].index, l->lines, l->gain, STREAM_GAIN_UNITY);
	} else if (frame % 8 == 0) {
		const uint64_t has = (uint64_t)l->lines * l->gain;
		struct cam_lens as = *l;

		lens_expose_as(&as, idx);
		const uint64_t wants = (uint64_t)as.lines * as.gain;
		l->digital = as.digital;
		if (wants * 16 > has * 17 || wants * 17 < has * 16) {
			l->lines = as.lines;
			l->gain = as.gain;
			l->frame_lines = as.frame_lines;
			ok = stream_exposure(l->cci, l->lines, l->gain, l->frame_lines);
		}
	}
	lens_wire(active_sensor);
	if (!ok) {
		cam_log("cam_probe: beside: the %s failed at %s: not beside another until the camera is opened again\n",
		    hakios_board()->cameras.sensors[idx].chip, p->step);
		lens_unanswered |= 1u << idx;
		(void)lens_down(p, idx);
	}
}

/*
 * The CSID told to stop at the end of the frame, in the pause between two: true when it is in one, with nothing on its way to
 * memory. `done': when the last frame was.
 */
static bool stream_halted;
static bool
stream_in_pause(uint64_t done)
{
	const uint64_t pause = (uint64_t)(stream_now.frame_lines > RAW_HEIGHT ? stream_now.frame_lines - RAW_HEIGHT : 0) * STREAM_LINE_NS;
	uint64_t since;

	absolutetime_to_nanoseconds(mach_absolute_time() - done, &since);
	return since + 400000 < pause;
}

static void
stream_halt(const struct sensor_hw *hw, uint64_t done)
{
	write_reg(hw->csid + CSID_RDI_CTRL, 0); /* halt at the next frame boundary */
	if (stream_ife) {
		write_reg(hw->csid + CSID_IPP_CTRL, 0);
	}
	stream_halted = done != 0 && stream_in_pause(done);
}

/*
 * Frames until the session should end; false on a fault. Called with the sensor streaming into slot 0
 * (and slot 1 armed when irq).
 */
/*
 * From where all that was given is written, or never will be: the write masters had nothing new for three frames. Two are given and
 * made ready, as at the start (stream_irq_start). How many frames have been done with, for the thread to go on from.
 */
static uint32_t
stream_irq_afresh(void)
{
	lck_mtx_lock(&stream_lock);
	boolean_t enabled = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&stream_irq_lock);
	for (uint32_t i = stream_irq.frames; i != stream_irq.gives; i++) {
		stream_slot[stream_irq.given[i % STREAM_SLOTS]].state = SLOT_FREE;
	}
	const uint32_t frames = stream_irq.gives;
	stream_irq.begun = stream_irq.counted = frames;
	stream_irq.pending = stream_irq.updated = 0;
	__atomic_store_n(&stream_irq.frames, frames, __ATOMIC_RELEASE);
	lck_spin_unlock(&stream_irq_lock);
	(void)ml_set_interrupts_enabled(enabled);
	for (unsigned n = 0; n < 2; n++) {
		int next = __atomic_load_n(&stream_irq.armed, __ATOMIC_ACQUIRE);

		if (next < 0 && (next = stream_pick(-1)) >= 0) {
			stream_slot[next].state = SLOT_WRITING;
			stream_slot_prepare((unsigned)next);
		}
		enabled = ml_set_interrupts_enabled(FALSE);
		lck_spin_lock(&stream_irq_lock);
		__atomic_store_n(&stream_irq.armed, next, __ATOMIC_RELEASE);
		__atomic_store_n(&stream_irq.adrift, false, __ATOMIC_RELEASE);
		stream_irq_give();
		lck_spin_unlock(&stream_irq_lock);
		(void)ml_set_interrupts_enabled(enabled);
	}
	lck_mtx_unlock(&stream_lock);
	return frames;
}

/*
 * How many frames have passed with the one done at `now', of which `done' had an interrupt: one that was not written has none, and
 * only the time says so. The time since the last was due, not since its interrupt: that comes up to 2.3 ms late at times, more
 * than half a frame at 240 a second, but never early. `due' goes along with the sensor's clock.
 */
static uint64_t
frames_passed(uint64_t *due, uint64_t now, uint64_t period_ns, uint64_t done, bool even)
{
	uint64_t now_ns;

	absolutetime_to_nanoseconds(now, &now_ns);
	if (!even || now_ns <= *due) {
		*due = now_ns;
		return done;
	}
	const uint64_t passed = MAX(done, (now_ns - *due + period_ns / 8) / period_ns), expected = *due + passed * period_ns;

	*due = now_ns < expected ? now_ns : expected + (now_ns - expected) / 16;
	return passed;
}

/* After a frame, done at `done': the digital gain into the IFE, if it is time for it. */
static void
stream_gain_give(vm_offset_t ife, uint64_t done)
{
	const uint64_t pause = (uint64_t)(stream_now.frame_lines - MIN(stream_now.frame_lines, RAW_HEIGHT)) * STREAM_LINE_NS;
	uint64_t since;

	if (stream_gain.from == 0) {
		return;
	}
	switch (camera_gain_when(stream_sequence, stream_gain.from, pause)) {
	case CAMERA_GAIN_LATER:
		return;
	case CAMERA_GAIN_NEXT_BEGUN:
		absolutetime_to_nanoseconds(mach_absolute_time() - done, &since);
		if (since < pause + 300000) {
			stream_sleep_us((uint32_t)((pause + 300000 - since) / 1000));
		}
		break;
	case CAMERA_GAIN_NOW:
		break;
	}
	ife_digital(ife, stream_gain.digital);
	stream_gain.from = 0;
}

static bool
stream_frames(struct sensor_path *p, struct hakios_smmu_context *ctx, struct ife_cdm *cdm, bool irq, uint64_t *frames, uint64_t *dropped)
{
	uint32_t shading_bank = 0;
	uint64_t shading_from = 0;
	unsigned shading_logs = 0;
	bool shading_failed = false;
	const struct sensor_hw *hw = &p->hw;
	/* the exposure of the lens before this one, to compare with (lens_needs) */
	static uint64_t light_was, light_ms;
	static unsigned light_of;
	static bool light_dark;
	const bool dark_before = light_dark;
	const unsigned lens_before = light_of, front = hakios_board()->cameras.darwin_front;
	/* (of the same scene: not the other side's, nor one of some time ago) */
	const uint64_t light_before = lens_before != active_sensor && lens_before != front && active_sensor != front &&
	    stream_ms() - light_ms < 1000 ? light_was : 0;
	uint64_t warming_since = 0;
	unsigned waits = 0;
	bool leaving = false;
	uint32_t pending = 0;
	int writing = 0;
	uint64_t last_abs = mach_absolute_time(), started_ms = stream_ms(), last_ms = started_ms;
	uint32_t crc_seen = read_reg(hw->csid + 0x248), reported = 0, exposure_logs = 0, iq_logs = 0, late_wakes = 0, irq_seen = 0;
	uint64_t worst_late_us = 0, spin_ns = 0, worst_irq_us = 0;
	unsigned even_frames = 0;       /* in a row, of one length */
	uint64_t due_ns = 0;            /* when the last one was due (frames_passed) */
	for (;;) {
		lck_mtx_lock(&stream_lock);
		bool open = stream_open;
		/*
		 * (another lens of the back that does not run yet: this one's pictures go on until it does, a third of a second.
		 * Not for the front camera, whose pictures nobody would take for this one's)
		 */
		const unsigned to = stream_target_sensor;
		bool warming = irq && to != active_sensor && *frames != 0 && to != hakios_board()->cameras.darwin_front &&
		    active_sensor != hakios_board()->cameras.darwin_front && lens_may_run(to, stream_target_fps) && !lenses[to].running;
		if (!warming) {
			warming_since = 0;
		} else if (warming_since == 0) {
			warming_since = stream_ms();
		} else if (stream_ms() - warming_since > 1500) {
			warming = false;
		}
		bool switching = (to != active_sensor && !warming) ||
		    stream_mode_wanted() != cam_cur->mode ||
		    (stream_ife && stream_full_changed());
		uint64_t idle = stream_ms() - MAX(stream_last_read, stream_since);
		lck_mtx_unlock(&stream_lock);
		/* (to another lens or size in the pause after a frame: else that frame is waited for, and nothing is on its way then) */
		leaving = open && switching && idle <= STREAM_IDLE_MS && irq && *frames != 0 && !stream_in_pause(last_abs) && waits < 3;
		if (leaving) {
			waits++;
			switching = false;
		} else if (!open || switching || idle > STREAM_IDLE_MS) {
			stream_halt(hw, irq && *frames != 0 ? last_abs : 0);
		}
		if (!open || switching || idle > STREAM_IDLE_MS) {
			uint64_t ms = stream_ms() - started_ms;
			cam_log("cam_probe: stream: ending after %llu frames (%llu dropped): %s; %s, %u wakes over 1 ms late, worst %llu us, "
			    "spun %llu ms of %llu, worst interrupt-to-thread %llu us, %u with buffers of two frames, begun afresh %u times\n", *frames, *dropped,
			    !open ? "closed" : switching ? "sensor switch" : "no read for a second", irq ? "by interrupt" : "polling",
			    late_wakes, worst_late_us, spin_ns / NSEC_PER_MSEC, ms, worst_irq_us, stream_irq.together,
			    stream_irq.afresh);
			return true;
		}
		uint64_t period_ns = (uint64_t)stream_now.frame_lines * STREAM_LINE_NS;
		uint64_t now, dt_ns, events = 1, lost, done_sequence;
		int done_slot, next;
		if (irq) {
			if (__atomic_load_n(&stream_irq.strays, __ATOMIC_RELAXED) >= STREAM_IRQ_STRAYS) {
				cam_log("cam_probe: stream: %u CSID0 interrupts without a buffer done (top %#x, bits seen %#x); polling from now on\n",
				    __atomic_load_n(&stream_irq.strays, __ATOMIC_RELAXED), read_reg(hw->csid + CSID_TOP_STATUS),
				    __atomic_load_n(&stream_irq.stray_top, __ATOMIC_RELAXED));
				stream_irq_off = true;
				if (stream_ife) {
					return false;
				}
				writing = stream_irq_fallback(hw->csid, writing);
				irq = false;
				continue;
			}
			uint32_t count = stream_irq_wait(irq_seen, 100, leaving || warming);
			if (__atomic_load_n(&stream_irq.fault, __ATOMIC_ACQUIRE)) {
				cam_log("cam_probe: stream: buffer completions out of sync, %u times\n", stream_irq.afresh);
				return false;
			}
			if (count == irq_seen && __atomic_load_n(&stream_irq.adrift, __ATOMIC_ACQUIRE)) {
				if (stream_irq.afresh <= 4) {
					cam_log("cam_probe: stream: whose the buffers done are is not clear after frame %llu: begun afresh\n", stream_sequence);
				}
				stream_sleep_us((uint32_t)(3 * period_ns / NSEC_PER_USEC));
				irq_seen = stream_irq_afresh();
				continue;
			}
			if (count == irq_seen) {
				uint64_t quiet = stream_ms() - last_ms;
				if (*frames == 0 && quiet > 300 && (read_reg(hw->csid + CSID_BUF_STATUS) & RDI0_BUF_DONE)) {
					cam_log("cam_probe: stream: buffer done without a CSID0 interrupt (top %#x); polling from now on\n",
					    read_reg(hw->csid + CSID_TOP_STATUS));
					stream_irq_off = true;
					if (stream_ife) {
						return false;
					}
					writing = stream_irq_fallback(hw->csid, writing);
					irq = false;
					continue;
				}
				if (quiet > STREAM_NO_FRAME_MS + period_ns / NSEC_PER_MSEC) {
					cam_log("cam_probe: stream: no frame interrupt for %llu ms (%llu frames), CSID buf %#x top %#x RDI %#x RX %#x, "
					    "packets %u CRC %u\n", quiet, *frames, read_reg(hw->csid + CSID_BUF_STATUS),
					    read_reg(hw->csid + CSID_TOP_STATUS), read_reg(hw->csid + CSID_RDI_STATUS),
					    read_reg(hw->csid + CSID_RX_STATUS), read_reg(hw->csid + 0x240), read_reg(hw->csid + 0x248));
					if (stream_ife) {
						cam_log("cam_probe: ife: buffers done %#x of %#x, IPP measured %#x %#x %#x\n", stream_irq.pending,
						    STREAM_IFE_DONE, read_reg(hw->csid + 0x38c), read_reg(hw->csid + 0x390), read_reg(hw->csid + 0x394));
						ife_stall_log(hw, "no frame", 0, read_reg(hw->csid + CSID_IPP_STATUS), read_reg(hw->csid + CSID_BUF_STATUS));
						ife_test_registers(hw, cam_ife_peek, false);
					}
					return false;
				}
				continue;
			}
			uint64_t woke = mach_absolute_time(), late_ns;
			events = count - irq_seen;
			irq_seen = count;
			now = __atomic_load_n(&stream_irq.time, __ATOMIC_RELAXED);
			absolutetime_to_nanoseconds(now - last_abs, &dt_ns);
			absolutetime_to_nanoseconds(woke > now ? woke - now : 0, &late_ns);
			worst_irq_us = MAX(worst_irq_us, late_ns / 1000);
			lck_mtx_lock(&stream_lock);
			/* (this thread was late for all but the last of them: they are written again) */
			for (uint32_t i = count - (uint32_t)events; i + 1 != count; i++) {
				stream_slot[stream_irq.given[i % STREAM_SLOTS]].state = SLOT_FREE;
			}
			done_slot = stream_irq.given[(count - 1) % STREAM_SLOTS];
			writing = done_slot;
			/* (not while the frames' length changes) */
			events = frames_passed(&due_ns, now, period_ns, events, *frames != 0 && even_frames >= 3);
			lost = events - 1;
			done_sequence = stream_sequence + events;
			/*
			 * One slot given for the frame to come and one armed for the one after it: this thread has the length of a frame
			 * for its part then. Where it was late once, the one armed here was given at once, and with none behind it only
			 * the pause between two frames was left from then on, for as long as the camera ran: 0.45 ms at 240 a second,
			 * and 4 to 13 frames in 100 lost on a phone whose processors were held back. So another one, till one stays.
			 */
			next = -1;
			for (unsigned ahead = 0; ahead < 2; ahead++) {
				int slot = __atomic_load_n(&stream_irq.armed, __ATOMIC_ACQUIRE);

				if (slot < 0) {
					slot = stream_pick(writing);
					if (slot >= 0) {
						stream_slot[slot].state = SLOT_WRITING;
						stream_slot_prepare((unsigned)slot);
						/* (given now if the next frame has begun already) */
						const boolean_t enabled = ml_set_interrupts_enabled(FALSE);
						lck_spin_lock(&stream_irq_lock);
						__atomic_store_n(&stream_irq.armed, slot, __ATOMIC_RELEASE);
						stream_irq_give();
						lck_spin_unlock(&stream_irq_lock);
						(void)ml_set_interrupts_enabled(enabled);
					}
				}
				next = ahead == 0 ? slot : next;
				if (slot < 0 || __atomic_load_n(&stream_irq.armed, __ATOMIC_ACQUIRE) >= 0) {
					break;
				}
			}
		} else {
			uint32_t status = read_reg(hw->csid + CSID_BUF_STATUS);
			if (status == UINT32_MAX) {
				cam_log("cam_probe: stream: CSID0 reads all ones\n");
				return false;
			}
			bool fault = false;
			bool done = stream_frame_done(status, &pending, &fault);
			if (fault) {
				cam_log("cam_probe: stream: buffer completions out of sync (status %#x, pending %#x)\n", status, pending);
				return false;
			}
			if (!done) {
				if (status) {
					write_reg(hw->csid + CSID_BUF_CLEAR, status);
					write_reg(hw->csid + CSID_IRQ_CMD, 1);
				}
				uint64_t since_ns;
				absolutetime_to_nanoseconds(mach_absolute_time() - last_abs, &since_ns);
				if (stream_ms() - last_ms > STREAM_NO_FRAME_MS + period_ns / NSEC_PER_MSEC) {
					cam_log("cam_probe: stream: no frame for %llu ms (%llu frames), CSID buf %#x RDI %#x RX %#x, "
					    "packets %u CRC %u\n", stream_ms() - last_ms, *frames, status, read_reg(hw->csid + CSID_RDI_STATUS),
					    read_reg(hw->csid + CSID_RX_STATUS), read_reg(hw->csid + 0x240), read_reg(hw->csid + 0x248));
					return false;
				}
				/*
				 * Sleep until 3.5 ms before the frame is due, then spin: buffer done to the next SOF is 1.4 ms,
				 * and zero-leeway wakes still came up to 1.9 ms late (boot 4: 8 frames dropped with 1.5 ms).
				 */
				uint64_t wake_ns = period_ns > 3500000 ? period_ns - 3500000 : 0;
				if (since_ns + 200000 < wake_ns) {
					uint64_t asked = (wake_ns - since_ns) / 1000, t0 = mach_absolute_time(), slept;
					stream_sleep_us((uint32_t)asked);
					absolutetime_to_nanoseconds(mach_absolute_time() - t0, &slept);
					if (slept / 1000 > asked + 1000) {
						late_wakes++;
						worst_late_us = MAX(worst_late_us, slept / 1000 - asked);
					}
				} else {
					uint64_t t0 = mach_absolute_time(), t1;
					spin_us(20);
					absolutetime_to_nanoseconds(mach_absolute_time() - t0, &t1);
					spin_ns += t1;
				}
				continue;
			}
			/* The next address first: the vertical blanking is short. */
			now = mach_absolute_time();
			absolutetime_to_nanoseconds(now - last_abs, &dt_ns);
			lck_mtx_lock(&stream_lock);
			next = stream_pick(writing);
			if (next >= 0) {
				stream_slot_prepare((unsigned)next);
				stream_arm(hw->csid, hw->ife, (unsigned)next);
			}
			write_reg(hw->csid + CSID_BUF_CLEAR, status);
			write_reg(hw->csid + CSID_IRQ_CMD, 1);
			/* Frames the write master dropped (no address in time) show as a gap in the sequence. */
			events = *frames == 0 ? 1 : MAX(1ull, (dt_ns + period_ns / 2) / period_ns);
			lost = events - 1;
			done_slot = writing;
			done_sequence = stream_sequence + events;
			if (next >= 0) {
				stream_slot[next].state = SLOT_WRITING;
			}
		}
		*dropped += lost;
		stream_sequence += events;
		*frames += irq ? events : 1;
		stream_cur_frames = *frames;
		stream_cur_dropped = *dropped;
		even_frames = stream_next.from && stream_next.frame_lines != stream_now.frame_lines ? 0 : even_frames + 1;
		if (stream_next.from && stream_sequence >= stream_next.from) {
			stream_now.lines = stream_next.lines;
			stream_now.gain = stream_next.gain;
			stream_now.frame_lines = stream_next.frame_lines;
			stream_now.digital = stream_next.digital;
			stream_next.from = 0;
		}
		if (stream_view_id.from && done_sequence >= stream_view_id.from) {
			stream_view_id.now = stream_view_id.next;
			stream_view_id.from = 0;
		}
		if (done_slot >= 0) {
			stream_slot[done_slot].state = stream_slot_done((unsigned)done_slot) ? SLOT_READY : SLOT_FREE;
			stream_slot[done_slot].view = stream_view_id.now;
			stream_slot[done_slot].sequence = done_sequence;
			stream_slot[done_slot].time = now;
			stream_slot[done_slot].lines = stream_now.lines;
			stream_slot[done_slot].gain = stream_now.gain;
			stream_slot[done_slot].frame_lines = stream_now.frame_lines;
			stream_slot[done_slot].digital = stream_now.digital;
			stream_slot[done_slot].focus = af_code;
		}
		if (!irq && next >= 0) {
			writing = next;
		}
		bool ask = stream_ask.pending;
		uint32_t lines = stream_ask.lines, gain = stream_ask.gain, frame_lines = stream_ask.frame_lines;
		const uint32_t digital = stream_ask.digital;
		stream_ask.pending = false;
		bool focus = stream_ask.focus_pending;
		uint32_t position = stream_ask.focus;
		stream_ask.focus_pending = false;
		bool iq_pending = stream_ife && stream_iq_ask.pending;
		/* (not before the last one is in use: the table it is written to would still be) */
		bool shading_pending = stream_ife && stream_shading_pending && !shading_failed && stream_sequence >= shading_from;
		if (shading_pending) {
			stream_shading_pending = false;
		}
		struct stream_iq iq = stream_iq_ask;
		if (iq_pending) {
			stream_iq_ask.flags = 0;
			stream_iq_ask.pending = false;
		}
		/* (one at a time: a frame says which it was made by) */
		bool view_pending = stream_ife && stream_view_pending && stream_view_id.from == 0 && !stream_full_changed();
		struct hakios_camera_view view = stream_view;
		if (view_pending) {
			stream_view_pending = false;
			stream_view_id.next = (uint8_t)view.id;
			stream_view_id.from = stream_sequence + 2;      /* latched with the next frame's end, as the exposure's */
		}
		lck_mtx_unlock(&stream_lock);
		wakeup(&stream_sequence);
		if (leaving) {
			last_abs = now;
			last_ms = stream_ms();
			continue;
		}
		if (view_pending) {
			ife_view_apply(hw->ife, &view);
			/*
			 * What is written before the next frame begins is taken over with it: in the modes for video, whose pause is some
			 * milliseconds, that frame has the view already. (Said to be the one after's, a frame was shown twice zoomed.)
			 */
			if (stream_in_pause(now)) {
				lck_mtx_lock(&stream_lock);
				stream_view_id.from--;
				lck_mtx_unlock(&stream_lock);
			}
		}
		stream_gain_give(hw->ife, now);
		if (iq_pending) {
			ife_apply_iq(hw->ife, &iq, false);
			if (iq_logs++ < 6) {
				cam_log("cam_probe: stream: IFE0 IQ updated (flags %#x, wb %#x/%#x/%#x)\n",
				    iq.flags, iq.wb_r_q12, iq.wb_g_q12, iq.wb_b_q12);
			}
		}
		if (shading_pending) {
			uint64_t t0 = mach_absolute_time(), took;

			shading_failed = !ife_shading_apply(hw->ife, cdm, &shading_bank);
			shading_from = stream_sequence + 3;
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &took);
			if (shading_failed || shading_logs++ < 4) {
				cam_log("cam_probe: stream: another lens shading %s in %llu us\n", shading_failed ? "refused" : "given", took / 1000);
			}
		}
		if (focus) {
			af_move(hw->cci, position);
		}
		ois_follow(hw->cci);
		last_abs = now;
		last_ms = stream_ms();
		if (next < 0) {
			cam_log("cam_probe: stream: no free slot after frame %llu\n", stream_sequence);
			return false;
		}
		if (*frames <= 3 || *frames % 300 == 0) {
			cam_log("cam_probe: stream: frame %llu (%llu done, %llu dropped) into slot %d, %llu us after the last, "
			    "exposure %u lines gain %u/%u frame %u%s\n", stream_sequence, *frames, *dropped, writing, dt_ns / 1000,
			    stream_now.lines, stream_now.gain, STREAM_GAIN_UNITY, stream_now.frame_lines, irq ? ", by interrupt" : "");
		}
		if (ask) {
			stream_limits(&lines, &gain, &frame_lines);
			const bool exposure = lines != stream_now.lines || gain != stream_now.gain || frame_lines != stream_now.frame_lines;
			uint64_t from = exposure || digital != stream_now.digital ? stream_sequence + 2 : 0;

			if (exposure) {
				/*
				 * A sensor has it for the frame after the next if it is told well before the next begins, else for one later
				 * still. In the modes for photographs that is not to be told: the IMX789's pause is 1.4 ms, the writing done 1 ms
				 * into it, and of 48 it had one in time. There the next frame is let begin first, and it never has.
				 */
				const uint64_t pause = (uint64_t)(stream_now.frame_lines - MIN(stream_now.frame_lines, RAW_HEIGHT)) * STREAM_LINE_NS;
				uint64_t since;
				absolutetime_to_nanoseconds(mach_absolute_time() - now, &since);
				if (pause < 3000000 && period_ns > 30000000 && since < pause + 300000) {
					stream_sleep_us((uint32_t)((pause + 300000 - since) / 1000));
				}
				uint64_t t0 = mach_absolute_time(), took;
				bool written = stream_exposure(hw->cci, lines, gain, frame_lines);
				absolutetime_to_nanoseconds(mach_absolute_time() - t0, &took);
				if (exposure_logs++ < 6) {
					cam_log("cam_probe: stream: exposure %u lines gain %u/%u frame %u written in %llu us\n", lines, gain,
					    STREAM_GAIN_UNITY, frame_lines, took / 1000);
				}
				if (!written) {
					cam_log("cam_probe: stream: exposure write failed\n");
					return false;
				}
				/* (the pause of the modes for 60 and 240 frames a second is as long as the writing takes, or shorter) */
				absolutetime_to_nanoseconds(mach_absolute_time() - now, &since);
				const bool before = since + 1500000 < pause && (!irq || __atomic_load_n(&stream_irq.begun, __ATOMIC_RELAXED) == irq_seen);
				from += !before;
			}
			if (from != 0) {
				/*
				 * (for the next session, if it goes on running: that begins with this. And for when it runs beside another:
				 * what it is to have then is given to it where it differs from this)
				 */
				lenses[active_sensor].lines = lines;
				lenses[active_sensor].gain = gain;
				lenses[active_sensor].frame_lines = frame_lines;
				lenses[active_sensor].digital = digital;
				lck_mtx_lock(&stream_lock);
				stream_next.lines = lines;
				stream_next.gain = gain;
				stream_next.frame_lines = frame_lines;
				stream_next.digital = digital;
				stream_next.from = from;
				lck_mtx_unlock(&stream_lock);
				stream_gain.digital = digital;
				stream_gain.from = stream_ife && digital != stream_gain.given ? from : 0;
				stream_gain_give(hw->ife, now);
			}
		}
		if (*frames % 30 == 0) {
			uint32_t violation = read_reg(hw->ife + 0xc64), overflow = read_reg(hw->ife + 0xc68);
			uint32_t image = read_reg(hw->ife + 0xc70), crc = read_reg(hw->csid + 0x248);
			uint32_t noc = read_reg(hw->camnoc + 0x2010);
			if ((violation || overflow || image || crc != crc_seen || (noc & 1u)) && reported++ < 8) {
				cam_log("cam_probe: stream: frame %llu: IFE violation %#x overflow %#x image %#x, CRC %u (was %u), "
				    "CAMNOC errvld %#x\n", stream_sequence, violation, overflow, image, crc, crc_seen, noc);
			}
			crc_seen = crc;
			if (noc & 1u) {
				return false;
			}
		}
		if (*frames % 900 == 0 && !hakios_smmu_faults(ctx)) {
			return false;
		}
		const struct camera_exposure shown = { stream_now.lines, stream_now.gain, stream_now.digital };
		light_was = camera_exposure_light(&shown, STREAM_LINE_NS);
		light_dark = camera_exposure_dark(&shown, STREAM_GAIN_MAX);
		light_of = active_sensor;
		light_ms = stream_ms();
		if (*frames == 60 && light_before != 0 && light_was != 0) {
			const bool dark = light_dark || dark_before;
			uint32_t *needs = lens_needs[dark];

			/* (what is known of them from the light, where the dark says nothing yet, and the other way round) */
			needs[lens_before] = lens_need(lens_before, dark);
			const unsigned of = camera_need_learn(needs, hakios_board()->cameras.darwin_sensor, lens_before, active_sensor, light_before, light_was);
			cam_log("cam_probe: beside: the %s needs %u/256 of what the lens of 1x does%s\n", hakios_board()->cameras.sensors[of].chip, needs[of],
			    dark ? ", in the dark" : "");
		}
		lens_beside(p, *frames);
		if (stream_fail_after && *frames == stream_fail_after) {
			stream_fail_after = 0;
			cam_log("cam_probe: stream: cam_probe_fail: failing this session after frame %llu\n", stream_sequence);
			return false;
		}
	}
}

/* Persistent ring, SMMU context, and RPMh camera power vote kept across fast sensor switches. */
struct stream_persist {
	vm_offset_t kva;
	vm_size_t size;
	vm_size_t mapped;
	struct hakios_smmu_context *ctx;
	struct sensor_path path;        /* the camera's power and clocks, and the sensors on them (lenses[]) */
};

static vm_size_t
stream_max_ring_size(void)
{
	vm_size_t max_size = 0;
	unsigned count = hakios_board()->cameras.sensor_count;
	for (unsigned i = 0; i < count && i < 4; i++) {
		if (!sensor_tabs[i].loaded) {
			continue;
		}
		vm_size_t s = round_page((vm_size_t)STREAM_SLOTS * sensor_tabs[i].modes[0].frame_bytes);
		if (stream_ife_pref) {
			uint32_t slot_b = MAX(stream_full.slot_bytes, stream_full_max_slot_bytes);
			s += STREAM_PICTURES * slot_b + FD_SLOT_BYTES + STREAM_SECOND_BYTES;
		}
		if (s > max_size) {
			max_size = s;
		}
	}
	return max_size ? max_size : round_page(STREAM_RING_BYTES);
}

static void
stream_persist_release(struct stream_persist *ps, bool safe)
{
	if (ps->path.up) {
		hakios_icp_camera_begin();
		bool restored = lenses_down(&ps->path);
		restored = sensor_base_down(&ps->path) && restored;
		hakios_icp_camera_end();
		if (!restored) {
			cam_log("cam_probe: stream: the camera's clocks and power did not all go back as they were\n");
		}
	}
	int unmap_error = ps->mapped && safe ? hakios_smmu_unmap(ps->ctx, IFE_IOVA, ps->mapped) : ps->mapped ? EBUSY : 0;
	int release_error = ps->ctx && !unmap_error ? hakios_smmu_release(ps->ctx) : ps->ctx ? EBUSY : 0;
	ps->ctx = NULL;
	ps->mapped = 0;
	if (ps->kva && safe && !unmap_error && !release_error) {
		kmem_free(kernel_map, ps->kva, ps->size);
	} else if (ps->kva) {
		cam_log("cam_probe: stream: retaining persistent ring on release (unmap %d release %d)\n",
		    unmap_error, release_error);
	}
	ps->kva = 0;
	ps->size = 0;
}

/* One session. False if the teardown could leave DMA running: the camera then stays off. */
static bool
stream_session(struct stream_persist *ps)
{
	bool ok = false, wm_stopped = true, torn_down = true;
	struct sensor_path *const p = &ps->path;
	struct cam_lens *const l = &lenses[active_sensor];
	uint64_t frames = 0, dropped = 0, started = stream_ms();
	const char *step = "frame ring";
	struct ife_cdm cdm = { .idle = true };
	bool cdm_released = true;
	vm_size_t need = round_page(STREAM_RING_BYTES);
	if (stream_ife) {
		need += stream_pictures * stream_full.slot_bytes + FD_SLOT_BYTES + STREAM_SECOND_BYTES;
	}
	vm_size_t size = MAX(need, stream_max_ring_size());
	int map_error = 0, unmap_error = 0, release_error = 0;
	const uint32_t windows = (uint32_t)IFE_IOVA + (uint32_t)((ps->kva && ps->ctx && ps->mapped >= need ? ps->size : size) + 0x1fffff) / 0x200000u * 0x200000u;
	if (ps->kva && ps->ctx && ps->mapped >= need) {
		cam_log("cam_probe: stream: ring of %lu KiB reused (fast switch, 0 ms)\n",
		    (unsigned long)(ps->size / 1024));
	} else {
		if (ps->kva || ps->ctx) {
			stream_persist_release(ps, true);
		}
		if (kmem_alloc(kernel_map, &ps->kva, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			ps->kva = 0;
			goto out;
		}
		ps->size = size;
		flush_dcache(ps->kva, (unsigned)size, FALSE);
		step = "IFE stream claim";
		ps->ctx = hakios_smmu_claim(IFE_SID, IFE_SID_MASK, IFE_IOVA, windows - (uint32_t)IFE_IOVA + STREAM_MAPS * STREAM_MAP_BYTES,
		    "camera IFE stream");
		if (!ps->ctx) {
			goto out;
		}
		step = "IFE mapping";
		uint64_t ring_ms = stream_ms();
		map_error = map_buffer(ps->ctx, IFE_IOVA, ps->kva, size, &ps->mapped);
		if (map_error) {
			goto out;
		}
		cam_log("cam_probe: stream: ring of %lu KiB allocated and claimed in %llu ms, mapped in %llu ms\n",
		    (unsigned long)(size / 1024), ring_ms - started, stream_ms() - ring_ms);
	}
	/* (the RAW10 alone has slower PLLs than the pixel path) */
	const struct cam_pll *const plls = stream_ife ? pixel_plls : cam_plls;
	lens_wire(active_sensor);
	stream_halted = false;
	if (p->up && p->plls != plls) {
		hakios_icp_camera_begin();
		(void)lenses_down(p);
		(void)sensor_base_down(p);
		hakios_icp_camera_end();
	}
	if (!p->up) {
		p->plls = plls;
		hakios_icp_camera_begin();
		bool path = sensor_base_up(p);
		hakios_icp_camera_end();
		if (!path) {
			step = p->step;
			goto out;
		}
	}
	if (l->mapped && l->mode != cam_cur->mode) {
		(void)lens_down(p, active_sensor);
	}
	uint64_t up_ms = stream_ms();
	const bool beside = l->running;
	lck_mtx_lock(&stream_lock);
	if (beside) {
		stream_ask.lines = l->lines;
		stream_ask.gain = l->gain;
		stream_ask.frame_lines = l->frame_lines;
		stream_ask.digital = l->digital;
	} else if (stream_gain.sensor != active_sensor) {
		stream_ask.digital = STREAM_DIGITAL_UNITY;
	}
	stream_gain.sensor = active_sensor;
	uint32_t lines = stream_ask.lines, gain = stream_ask.gain, frame_lines = stream_ask.frame_lines;
	stream_now.digital = stream_ask.digital;
	stream_ask.pending = false;
	stream_ask.focus_pending = false;
	stream_given = stream_sequence = 0;
	for (unsigned i = 0; i < STREAM_SLOTS; i++) {
		stream_slot[i].state = SLOT_FREE;
		stream_slot[i].sequence = 0;
		stream_slot_own(i, 0);
		stream_slot_own(i, 1);
	}
	stream_slot[0].state = SLOT_WRITING;
	stream_ring = ps->kva;
	lck_mtx_unlock(&stream_lock);
	stream_limits(&lines, &gain, &frame_lines);
	const bool exposed = l->stage == LENS_READY && l->lines == lines && l->gain == gain && l->frame_lines == frame_lines;
	l->digital = stream_now.digital;
	l->lines = lines;
	l->gain = gain;
	l->frame_lines = frame_lines;
	if (!lens_step(p, 0) || (!exposed && !stream_exposure(l->cci, lines, gain, frame_lines))) {
		step = p->step;
		goto out;
	}
	p->hw.phy = l->phy;
	p->hw.cci = l->cci;
	p->hw.phy_stays = false;
	cam_log("cam_probe: stream: %s in %llu ms, %u table writes%s\n", SENSOR->chip, stream_ms() - up_ms, cam_init_count + cam_mode_count,
	    beside ? ": none now, it ran beside the last one" : "");
	stream_now.lines = lines;
	stream_now.gain = gain;
	stream_now.frame_lines = frame_lines;
	stream_next.from = stream_gain.from = 0;
	{
		/* what is written while the sensor is read out, of a frame's lines without the pause after them */
		uint64_t bytes = (uint64_t)RAW_STRIDE * RAW_HEIGHT;

		if (stream_ife) {
			bytes += (uint64_t)stream_full.stride * stream_full.height * 3 / 2 +
			    (uint64_t)stream_second.stride * stream_second.height * 3 / 2 + FD_WIDTH * FD_HEIGHT * 3 / 2;
		}
		bytes = bytes * NSEC_PER_SEC / ((uint64_t)RAW_HEIGHT * STREAM_LINE_NS);
		const bool voted = hakios_cam_bandwidth_vote(&p->power, HAKIOS_RPMH_CAMERA, bytes);
		cam_log("cam_probe: stream: %llu MB a second to memory%s\n", bytes / 1000000, voted ? "" : ", NOT voted for");
	}
	step = "CSID0 reset";
	if (!csid_reset(p->hw.csid)) {
		goto out;
	}
	if (stream_ife) {
		step = "IFE RT CDM replay";
		if (!ife_cdm_prepare(&cdm, stream_hdr) || !ife_cdm_replay(&cdm)) {
			goto out;
		}
		ife_pixel_configure(&p->hw, stream_hdr);
		if (!ife_in_native() && !(cam_ife_skip & 2)) {
			ife_input_size(p->hw.ife);
		}
		lck_mtx_lock(&stream_lock);
		struct hakios_camera_view view = stream_view;
		bool viewed = view.id != 0 && !stream_full_changed();
		stream_view_pending = stream_view_pending && !viewed;
		stream_view_id.now = viewed ? (uint8_t)view.id : 0;
		stream_view_id.from = 0;
		lck_mtx_unlock(&stream_lock);
		if (viewed) {
			ife_view_apply(p->hw.ife, &view);
		} else if ((!ife_in_native() && !(cam_ife_skip & 4)) || stream_full.width != FULL_WIDTH || stream_full.height != FULL_HEIGHT) {
			ife_scale_size(p->hw.ife, stream_full.width, stream_full.height);
		}
		lck_mtx_lock(&stream_lock);
		struct stream_iq iq_init = stream_iq_ask;
		stream_iq_ask.flags = 0;
		stream_iq_ask.pending = false;
		lck_mtx_unlock(&stream_lock);
		ife_apply_iq(p->hw.ife, &iq_init, true);
		ife_digital(p->hw.ife, stream_now.digital);
		uint32_t full = stream_full_iova(0);
		uint32_t fd = stream_full_iova(stream_pictures);
		write_reg(p->hw.ife + IFE_WM_FULL_Y + 0x48, 0);
		write_reg(p->hw.ife + IFE_WM_FULL_C + 0x48, 0);
		if (stream_hdr) {
			p010_wm_start(p->hw.ife + IFE_WM_FULL_Y, full, stream_full.width, stream_full.height, stream_full.stride);
			p010_wm_start(p->hw.ife + IFE_WM_FULL_C, full + stream_full.chroma_offset, stream_full.width, stream_full.height / 2,
			    stream_full.stride);
		} else {
			nv12_wm_start(p->hw.ife + IFE_WM_FULL_Y, full, stream_full.width, stream_full.height, stream_full.stride, 0);
			nv12_wm_start(p->hw.ife + IFE_WM_FULL_C, full + stream_full.chroma_offset, stream_full.width,
			    stream_full.height / 2, stream_full.stride, 0);
		}
		if (stream_second.width && !(cam_ife_skip & 8)) {
			write_reg(p->hw.ife + IFE_WM_DISP_Y + 0x48, 0);
			write_reg(p->hw.ife + IFE_WM_DISP_C + 0x48, 0);
			if (stream_hdr) {
				p010_wm_start(p->hw.ife + IFE_WM_DISP_Y, stream_slot[0].luma[1], stream_second.width, stream_second.height,
				    stream_second.stride);
				p010_wm_start(p->hw.ife + IFE_WM_DISP_C, stream_slot[0].chroma[1], stream_second.width,
				    stream_second.height / 2, stream_second.stride);
			} else {
				nv12_wm_start(p->hw.ife + IFE_WM_DISP_Y, stream_slot[0].luma[1], stream_second.width, stream_second.height,
				    stream_second.stride, 0);
				nv12_wm_start(p->hw.ife + IFE_WM_DISP_C, stream_slot[0].chroma[1], stream_second.width,
				    stream_second.height / 2, stream_second.stride, 0);
			}
		}
		nv12_wm_start(p->hw.ife + IFE_WM_FD_Y, fd, FD_WIDTH, FD_HEIGHT, FD_WIDTH, 0);
		nv12_wm_start(p->hw.ife + IFE_WM_FD_C, fd + FD_Y_BYTES, FD_WIDTH, FD_HEIGHT / 2, FD_WIDTH, 0);
		ipp_configure(&p->hw);
	}
	if (!l->running) {
		csiphy_start(p->hw.phy, CAM_TABLES_SETTLE);
	}
	cam_rdi_start(p->hw.csid, p->hw.ife + IFE_WM_RDI0, RAW_STRIDE, 0, (uint32_t)IFE_IOVA, SENSOR_RX_CFG0, rx_capture(1));
	if (stream_ife) {
		write_reg(p->hw.csid + CSID_BUF_MASK, STREAM_IFE_DONE);
		write_reg(p->hw.csid + CSID_IPP_CTRL, 1);
	}
	bool irq = stream_irq_start(&p->hw);
	step = "stream on";
	if (!l->running) {
		l->running = true;
		if (!sensor_stream_set(l->cci, true)) {
			goto out;
		}
	}
	lck_mtx_lock(&stream_lock);
	stream_streaming = true;
	stream_maps_base = windows;
	stream_maps_ctx = stream_ife ? ps->ctx : NULL;
	stream_since = stream_ms();
	stream_cur_frames = 0;
	stream_cur_dropped = 0;
	lck_mtx_unlock(&stream_lock);
	cam_log("cam_probe: stream: %s mode %u %ux%u stride %u, %u slots, exposure %u lines gain %u/%u frame %u lines of %u ns, "
	    "started in %llu ms, frames %s\n", SENSOR->chip, cam_cur->modes[cam_cur->mode].index, RAW_WIDTH, RAW_HEIGHT, RAW_STRIDE, STREAM_SLOTS, lines, gain, STREAM_GAIN_UNITY, frame_lines,
	    STREAM_LINE_NS, stream_ms() - started, irq ? "by CSID0 interrupt" : "by polling");
	if (stream_ife) {
		cam_log("cam_probe: stream: IFE FULL %ux%u stride %u %s + RAW10\n",
		    stream_full.width, stream_full.height, stream_full.stride, stream_hdr ? "P010, HLG," : "NV12");
	}
	step = "frames";
	ok = stream_frames(p, ps->ctx, &cdm, irq, &frames, &dropped);
	/* (the last frame is on its way to its reader: some hundred microseconds) */
	for (unsigned i = 0; ok && stream_halted && i < 12 && __atomic_load_n(&stream_given, __ATOMIC_RELAXED) < stream_sequence; i++) {
		delay_for_interval(250, NSEC_PER_USEC);
	}
out:
	lck_mtx_lock(&stream_lock);
	stream_streaming = false;
	stream_maps_ctx = NULL;
	stream_last_frames = frames;
	stream_last_dropped = dropped;
	stream_last_ms = stream_ms() - started;
	if (!ok) {
		stream_failures++;
	}
	for (unsigned i = 0; i < STREAM_SLOTS; i++) {
		if (stream_slot[i].state != SLOT_READING) {
			stream_slot[i].state = SLOT_FREE;
		}
	}
	lck_mtx_unlock(&stream_lock);
	wakeup(&stream_sequence);
	(void)stream_irq_stop(p->hw.csid && p->routed ? p->hw.csid : 0);
	/* another lens, mode or size at once: the camera stays up, and this sensor with it */
	lck_mtx_lock(&stream_lock);
	bool fast_switch = ok && stream_open && (stream_target_sensor != active_sensor ||
	    stream_mode_wanted() != cam_cur->mode ||
	    (stream_ife && stream_full_changed()));
	lck_mtx_unlock(&stream_lock);
	p->hw.phy_stays = fast_switch && l->running;
	if (p->hw.csid && p->routed) {
		vm_offset_t wm = p->hw.ife + IFE_WM_RDI0;
		if (!stream_halted) {
			stream_halt(&p->hw, 0);
		}
		if (!p->hw.phy_stays && l->running) {
			l->running = !sensor_stream_set(l->cci, false);
		}
		/* (not in a pause: the frame on its way is let come to its end) */
		delay_for_interval(stream_halted ? 1 : 40, NSEC_PER_MSEC);
		write_reg(wm + WM_CFG, 0);
		wm_stopped = poll_reg(wm + WM_CFG, WM_ENABLE, 0, 500);
		cam_log("cam_probe: stream: CSID RX %#x RDI %#x top %#x, packets %u CRC %u ECC %#x, IFE violation %#x overflow %#x "
		    "image %#x, CAMNOC errvld %#x\n", read_reg(p->hw.csid + CSID_RX_STATUS), read_reg(p->hw.csid + CSID_RDI_STATUS),
		    read_reg(p->hw.csid + CSID_TOP_STATUS), read_reg(p->hw.csid + 0x240), read_reg(p->hw.csid + 0x248),
		    read_reg(p->hw.csid + 0x244), read_reg(p->hw.ife + 0xc64), read_reg(p->hw.ife + 0xc68), read_reg(p->hw.ife + 0xc70),
		    read_reg(p->hw.camnoc + 0x2010));
		if (stream_ife) {
			wm_stopped = outputs_stop(&p->hw) && wm_stopped;
			write_reg(p->hw.csid + CSID_RDI_CFG0, 0);
			write_reg(p->hw.csid + CSID_RDI_MASK, 0);
			torn_down = ipp_teardown(&p->hw);
		} else
		{
			torn_down = rdi_teardown(&p->hw);
		}
	}
	cdm_released = ife_cdm_release(&cdm);
	const bool streaming = l->running && !p->hw.phy_stays;
	/* No reader has a surface's picture after this: every slot is FREE, or one is still in it. */
	lck_mtx_lock(&stream_lock);
	while (stream_readers) {
		(void)msleep(&stream_readers, &stream_lock, PZERO, "hakios-camera-drain", NULL);
	}
	lck_mtx_unlock(&stream_lock);
	/* (with the IFE perhaps writing still they stay, and so does the context below) */
	bool unmapped = wm_stopped && !streaming && (!ps->ctx || stream_unmap_all(ps->ctx));
	bool clean = ps->ctx ? hakios_smmu_faults(ps->ctx) : true;
	if (fast_switch && !streaming && wm_stopped && unmapped && torn_down && cdm_released && clean) {
		lck_mtx_lock(&stream_lock);
		while (stream_readers) {
			(void)msleep(&stream_readers, &stream_lock, PZERO, "hakios-camera-drain", NULL);
		}
		stream_ring = 0;
		lck_mtx_unlock(&stream_lock);
		cam_log("cam_probe: stream: session ended at %s (all kept up%s): %llu frames (%llu dropped) in %llu ms; "
		    "write master stopped %u, SMMU clean\n", step, stream_halted ? ", between two frames" : "", frames, dropped,
		    stream_ms() - started, (unsigned)wm_stopped);
		return true;
	}
	hakios_icp_camera_begin();
	bool restored = lenses_down(p) && torn_down;
	restored = sensor_base_down(p) && restored;
	hakios_icp_camera_end();
	unmap_error = ps->mapped && unmapped ? hakios_smmu_unmap(ps->ctx, IFE_IOVA, ps->mapped) : ps->mapped ? EBUSY : 0;
	release_error = ps->ctx && !unmap_error ? hakios_smmu_release(ps->ctx) : ps->ctx ? EBUSY : 0;
	ps->ctx = NULL;
	ps->mapped = 0;
	/* No read copies from the ring after this: every slot is FREE or a reader is still in it. */
	lck_mtx_lock(&stream_lock);
	while (stream_readers) {
		(void)msleep(&stream_readers, &stream_lock, PZERO, "hakios-camera-drain", NULL);
	}
	stream_ring = 0;
	lck_mtx_unlock(&stream_lock);
	bool safe = !streaming && wm_stopped && unmapped && !unmap_error && !release_error && cdm_released;
	if (ps->kva && safe) {
		kmem_free(kernel_map, ps->kva, ps->size);
	} else if (ps->kva) {
		cam_log("cam_probe: stream: retaining the frame ring after uncertain teardown\n");
	}
	ps->kva = 0;
	ps->size = 0;
	cam_log("cam_probe: stream: session %s at %s: %llu frames (%llu dropped) in %llu ms; stream stopped %u, write master stopped %u, "
	    "SMMU %s map %d unmap %d release %d; clocks and power restore %s\n", ok ? "ended" : "FAILED", step, frames, dropped,
	    stream_ms() - started, (unsigned)!streaming, (unsigned)wm_stopped, clean ? "clean" : "FAULTS", map_error, unmap_error,
	    release_error, restored ? "OK" : "FAILED");
	return safe;
}

static int
stream_open_dev(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	char who[32];
	proc_selfname(who, sizeof(who));
	lck_mtx_lock(&stream_lock);
	bool broken = stream_broken;
	stream_open = !broken;
	lck_mtx_unlock(&stream_lock);
	if (!broken && hakios_ssc_camera != NULL) {
		hakios_ssc_camera(true);
	}
	cam_log("cam_probe: stream: opened by %s%s\n", who, broken ? " (camera off: EIO)" : "");
	return broken ? EIO : 0;
}

/* The last close. */
static int
stream_close_dev(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&stream_lock);
	stream_open = false;
	stream_wanted = false;
	stream_target_full_w = stream_full_default.width;
	stream_target_full_h = stream_full_default.height;
	stream_target_stride = stream_full_default.stride;
	bzero(&stream_target_second, sizeof(stream_target_second));
	stream_target_hdr = false;
	bzero(&stream_view, sizeof(stream_view));
	stream_view_pending = false;
	stream_target_fps = 30u;
	stream_target_wide = false;
	stream_lens_still = false;
	stream_beside = HAKIOS_CAMERA_NONE;
	lens_unanswered = 0;
	lck_mtx_unlock(&stream_lock);
	if (hakios_ssc_camera != NULL) {
		hakios_ssc_camera(false);
	}
	wakeup(&stream_open);
	thread_wakeup((event_t)&stream_irq.frames);
	char who[32];
	proc_selfname(who, sizeof(who));
	cam_log("cam_probe: stream: last close by %s\n", who);
	return 0;
}

/* A slot's frame's header, but for its picture. Under stream_lock. */
static void
stream_header(int b, struct hakios_camera_frame *f)
{
	bzero(f, sizeof(*f));
	memcpy(f->magic, HAKIOS_CAMERA_MAGIC, 8);
	f->header_bytes = sizeof(*f);
	f->width = RAW_WIDTH;
	f->height = RAW_HEIGHT;
	f->stride = RAW_STRIDE;
	f->format = 1;
	f->bayer = cam_cur->bayer;
	f->black = RAW_BLACK;
	f->sequence = stream_slot[b].sequence;
	f->time = stream_slot[b].time;
	f->exposure_lines = stream_slot[b].lines;
	f->line_ns = STREAM_LINE_NS;
	f->gain = stream_slot[b].gain;
	f->gain_unity = STREAM_GAIN_UNITY;
	f->gain_max = STREAM_GAIN_MAX;
	f->frame_lines = stream_slot[b].frame_lines;
	f->digital = stream_slot[b].digital;
	f->frame_lines_min = STREAM_FRAME_LINES;
	f->frame_lines_max = STREAM_FRAME_LINES_MAX;
	f->margin = STREAM_MARGIN;
	f->exposure_lines_min = STREAM_LINES_MIN;
	f->sensor = active_sensor;
	f->focus = stream_slot[b].focus;
	f->view = stream_slot[b].view;
	const struct cam_area area = cam_mode_area(cam_cur);
	f->area_x = area.x;
	f->area_y = area.y;
	f->area_width = RAW_WIDTH * area.pitch;
	f->area_height = RAW_HEIGHT * area.pitch;
	f->full_width = cam_cur->modes[0].width;
	f->full_height = cam_cur->modes[0].height;
	strlcpy(f->chip, SENSOR->chip, sizeof(f->chip));
	f->upside_down = !SENSOR->upside_down ? 0 : sensor_turns(active_sensor) ? 2 : 1;
	f->darwin_back = hakios_board()->cameras.darwin_sensor;
	f->darwin_front = hakios_board()->cameras.darwin_front;
}

/* `in_turn': a movie's frames, none left out for its reader being late (HAKIOS_CAMERA_READ_IN_TURN). */
#define STREAM_BEHIND 4u        /* of the slots, two are the IFE's, and its own pictures are fewer than they are */
static int
stream_acquire_slot(bool in_turn, struct hakios_camera_frame *f, int *slot_out, vm_offset_t *at_out,
    vm_offset_t *preview_out, struct ife_capture_layout *full_out, bool *has_ife_out)
{
	uint64_t since = stream_ms();
	int b = -1, error = 0;
	lck_mtx_lock(&stream_lock);
	uint64_t failures = stream_failures;
	stream_last_read = stream_ms();
	for (;;) {
		if (stream_broken || stream_failures != failures) {
			bool say = stream_read_errors++ < 8;
			lck_mtx_unlock(&stream_lock);
			if (say) {
				cam_log("cam_probe: stream: read EIO (%s)\n", stream_broken ? "camera off" : "the session failed");
			}
			return EIO;
		}
		b = -1;
		/* (with another sensor asked for, this one's still: they are shown until the other's come) */
		for (int i = 0; i < (int)STREAM_SLOTS; i++) {
			if (stream_slot[i].state == SLOT_READY && stream_slot[i].sequence > stream_given &&
			    (b < 0 || stream_slot[i].sequence > stream_slot[b].sequence)) {
				b = i;
			}
		}
		const uint64_t newest = b >= 0 ? stream_slot[b].sequence : 0;
		for (int i = 0; in_turn && b >= 0 && i < (int)STREAM_SLOTS; i++) {
			if (stream_slot[i].state == SLOT_READY && stream_slot[i].map[0] && stream_slot[i].sequence > stream_given &&
			    stream_slot[i].sequence + STREAM_BEHIND > newest && stream_slot[i].sequence < stream_slot[b].sequence) {
				b = i;
			}
		}
		if (b >= 0 && stream_ring) {
			break;
		}
		/* 3 s without a frame once they come; 15 s for a session to start (counted from when it began streaming). */
		uint64_t waited = stream_ms() - (stream_streaming ? MAX(since, stream_since) : since);
		if (waited > (stream_streaming ? 3000u : 15000u)) {
			bool say = stream_read_errors++ < 8;
			bool streaming = stream_streaming;
			lck_mtx_unlock(&stream_lock);
			if (say) {
				cam_log("cam_probe: stream: read EAGAIN after %llu ms (%s)\n", waited, streaming ? "streaming" : "not streaming");
			}
			return EAGAIN;
		}
		if (!stream_streaming && !stream_wanted) {
			stream_wanted = true;
			wakeup(&stream_open);
		}
		struct timespec ts = { 0, 100 * NSEC_PER_MSEC };
		error = msleep(&stream_sequence, &stream_lock, PZERO | PCATCH, "hakios-camera", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(&stream_lock);
			return error;
		}
		stream_last_read = stream_ms();
	}
	stream_slot[b].state = SLOT_READING;
	stream_readers++;
	*slot_out = b;
	*at_out = stream_ring + (vm_offset_t)b * RAW_FRAME_BYTES;
	stream_given = stream_slot[b].sequence;
	stream_pictures_back();
	stream_header(b, f);
	*has_ife_out = stream_ife;
	*full_out = stream_full;
	if (stream_ife) {
		f->preview_width = stream_full.width;
		f->preview_height = stream_full.height;
		f->preview_stride = stream_full.stride;
		f->preview_format = stream_hdr;
	}
	*preview_out = stream_ring + STREAM_FULL_BASE + (vm_offset_t)(b % (int)stream_pictures) * stream_full.slot_bytes;
	lck_mtx_unlock(&stream_lock);
	return 0;
}

/* `given': the surface its picture is in is the reader's now */
static void
stream_release_slot(int b, bool given)
{
	lck_mtx_lock(&stream_lock);
	for (unsigned cut = 0; given && cut < 2; cut++) {
		if (stream_slot[b].map[cut]) {
			stream_slot[b].map[cut]->state = MAP_IDLE;
			stream_slot[b].map[cut] = NULL;
		}
	}
	if (stream_slot[b].state == SLOT_READING) {
		stream_slot[b].state = stream_streaming ? SLOT_READY : SLOT_FREE;
	}
	stream_last_read = stream_ms();
	stream_readers--;
	lck_mtx_unlock(&stream_lock);
	wakeup(&stream_readers);
}

static int
stream_read_dev(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_frame f;
	struct ife_capture_layout full;
	vm_offset_t at = 0, preview = 0;
	int b = -1;
	bool has_ife = false;
	/* (what the frames are like, to have room for one: the frame itself is still to be read) */
	const bool look = uio_resid(uio) <= (user_ssize_t)sizeof(f);
	int error = stream_acquire_slot(false, &f, &b, &at, &preview, &full, &has_ife);
	if (error) {
		return error;
	}

	error = uiomove((caddr_t)&f, (int)MIN(sizeof(f), (size_t)uio_resid(uio)), uio);
	if (error == 0 && uio_resid(uio) > 0) {
		uint32_t n = (uint32_t)MIN((uint64_t)f.stride * f.height, (uint64_t)uio_resid(uio));
		uint64_t t0 = mach_absolute_time(), t1, t2;
		/* What the IFE wrote went past the caches; the CPU never writes the ring, so nothing is dirty. */
		flush_dcache(at, n, FALSE);
		t1 = mach_absolute_time();
		error = uiomove((caddr_t)at, (int)n, uio);
		t2 = mach_absolute_time();
		if (f.sequence <= 2 || f.sequence % 300 == 0) {
			uint64_t a, c;
			absolutetime_to_nanoseconds(t1 - t0, &a);
			absolutetime_to_nanoseconds(t2 - t1, &c);
			cam_log("cam_probe: stream: frame %llu read: %u bytes, caches %llu us, copy %llu us\n", f.sequence, n,
			    a / 1000, c / 1000);
		}
	}
	/* (a picture in a surface is only for HAKIOS_CAMERA_READ) */
	if (error == 0 && has_ife && !stream_slot[b].map[0] && uio_resid(uio) > 0) {
		uint32_t n = (uint32_t)MIN((uint64_t)full.chroma_offset * 3 / 2, (uint64_t)uio_resid(uio));
		flush_dcache(preview, n, FALSE);
		error = uiomove((caddr_t)preview, (int)n, uio);
	}
	stream_release_slot(b, false);
	if (look) {
		lck_mtx_lock(&stream_lock);
		if (stream_given == f.sequence) {
			stream_given--;
		}
		lck_mtx_unlock(&stream_lock);
	}
	return error;
}

static int
stream_past(const struct hakios_camera_past *r)
{
	struct hakios_camera_frame f;
	int b = -1, error = 0;

	if (!r->header || r->header_size < sizeof(f) || r->sequence == 0) {
		return EINVAL;
	}
	lck_mtx_lock(&stream_lock);
	for (int i = 0; stream_ring && stream_streaming && active_sensor == stream_target_sensor && i < (int)STREAM_SLOTS; i++) {
		if (stream_slot[i].state == SLOT_READY && stream_slot[i].sequence == r->sequence) {
			b = i;
		}
	}
	if (b < 0) {
		lck_mtx_unlock(&stream_lock);
		return ENOENT;
	}
	stream_header(b, &f);
	const vm_offset_t at = stream_ring + (vm_offset_t)b * RAW_FRAME_BYTES;
	const uint32_t bytes = f.stride * f.height;
	if (r->raw) {
		stream_slot[b].state = SLOT_READING;
		stream_readers++;
	}
	lck_mtx_unlock(&stream_lock);
	if (r->raw) {
		if (r->raw_size < bytes) {
			error = EINVAL;
		} else {
			flush_dcache(at, bytes, FALSE);
			error = copyout((const void *)at, r->raw, bytes);
		}
		stream_release_slot(b, false);
	}
	return error ? error : copyout(&f, r->header, sizeof(f));
}

static int
stream_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flags, __unused struct proc *p)
{
	if (cmd == HAKIOS_CAMERA_OFFER) {
		return stream_ife_pref ? stream_offer((struct hakios_camera_offer *)data) : ENOTSUP;
	}
	if (cmd == HAKIOS_CAMERA_PAST) {
		return stream_past((const struct hakios_camera_past *)data);
	}
	if (cmd != HAKIOS_CAMERA_READ) {
		return ENOTTY;
	}
	struct hakios_camera_read *r = (struct hakios_camera_read *)data;
	if (!r->header || r->header_size < sizeof(struct hakios_camera_frame) || r->reserved) {
		return EINVAL;
	}
	struct hakios_camera_frame f;
	struct ife_capture_layout full;
	vm_offset_t at = 0, preview = 0;
	int b = -1;
	bool has_ife = false;
	int error = stream_acquire_slot((r->flags & HAKIOS_CAMERA_READ_IN_TURN) != 0, &f, &b, &at, &preview, &full, &has_ife);
	if (error) {
		return error;
	}
	if (r->raw && r->raw_size > 0) {
		uint32_t n = (uint32_t)MIN((uint64_t)f.stride * f.height, (uint64_t)r->raw_size);
		flush_dcache(at, n, FALSE);
		error = copyout((const void *)at, r->raw, n);
	}
	/* (the slot is this reader's, and so is its map) */
	const struct stream_map *m = has_ife ? stream_slot[b].map[0] : NULL;
	const struct stream_map *second = has_ife && (r->flags & HAKIOS_CAMERA_READ_SURFACE) ? stream_slot[b].map[1] : NULL;
	const uint32_t luma_bytes = full.stride * full.height;
	if (error == 0 && second) {
		const uint32_t bytes = stream_second.stride * stream_second.height;     /* (the session's while a slot is read) */

		flush_dcache(second->luma_kva, bytes, FALSE);
		flush_dcache(second->chroma_kva, bytes / 2, FALSE);
		f.surface[1] = second->sid;
	}
	if (error == 0 && m) {
		/* What the IFE wrote went past the caches, and the surface's pages are read by processors too. */
		flush_dcache(m->luma_kva, luma_bytes, FALSE);
		flush_dcache(m->chroma_kva, luma_bytes / 2, FALSE);
		if (r->flags & HAKIOS_CAMERA_READ_SURFACE) {
			f.surface[0] = m->sid;
		} else if (r->preview && r->preview_size >= luma_bytes + luma_bytes / 2) {
			error = copyout((const void *)m->luma_kva, r->preview, luma_bytes);
			error = error ? error : copyout((const void *)m->chroma_kva, r->preview + luma_bytes, luma_bytes / 2);
		}
	} else if (error == 0 && has_ife && r->preview && r->preview_size > 0) {
		uint32_t crop_h = full.height;
		uint32_t y0 = 0;
		if ((r->flags & HAKIOS_CAMERA_READ_CROP_16_9) && f.view == 0) {
			uint32_t ch = (uint32_t)((uint64_t)full.width * 9 / 16) & ~1u;
			if (ch >= 2 && ch < full.height) {
				crop_h = ch;
				y0 = ((full.height - crop_h) / 2) & ~1u;
			}
		}
		uint32_t y_bytes = full.stride * crop_h;
		uint32_t uv_bytes = full.stride * (crop_h / 2);
		if (y0 == 0 && crop_h == full.height) {
			uint32_t n = (uint32_t)MIN((uint64_t)full.chroma_offset * 3 / 2, (uint64_t)r->preview_size);
			flush_dcache(preview, n, FALSE);
			error = copyout((const void *)preview, r->preview, n);
		} else if (r->preview_size >= y_bytes + uv_bytes) {
			vm_offset_t src_y = preview + (vm_offset_t)y0 * full.stride;
			vm_offset_t src_uv = preview + full.chroma_offset + (vm_offset_t)(y0 / 2) * full.stride;
			flush_dcache(src_y, y_bytes, FALSE);
			error = copyout((const void *)src_y, r->preview, y_bytes);
			if (error == 0) {
				flush_dcache(src_uv, uv_bytes, FALSE);
				error = copyout((const void *)src_uv, r->preview + y_bytes, uv_bytes);
			}
			if (error == 0) {
				f.preview_height = crop_h;
			}
		} else {
			error = EINVAL;
		}
	}
	if (error == 0) {
		error = copyout(&f, r->header, sizeof(f));
	}
	stream_release_slot(b, error == 0 && (r->flags & HAKIOS_CAMERA_READ_SURFACE));
	return error;
}

/* HAKIOS_CAMERA_KEEP's picture, readable as /dev/hakios-camera-keep: an NCAMKEP1 header, then the bytes. */
static LCK_MTX_DECLARE(keep_lock, &stream_lck_grp);
static vm_offset_t keep_buffer;
static vm_size_t keep_size;
static struct ncam_header keep_header;

static int
keep_picture(const struct hakios_camera_command *c, struct uio *uio)
{
	if (c->bytes == 0 || c->bytes > 64u << 20 || c->d < 1 || c->d > 3 || uio_resid(uio) < (user_ssize_t)c->bytes) {
		return EINVAL;
	}
	vm_size_t size = round_page(c->bytes);
	vm_offset_t kva;
	if (kmem_alloc(kernel_map, &kva, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return ENOMEM;
	}
	int error = uiomove((caddr_t)kva, (int)c->bytes, uio);
	if (error) {
		kmem_free(kernel_map, kva, size);
		return error;
	}
	lck_mtx_lock(&keep_lock);
	vm_offset_t old = keep_buffer;
	vm_size_t old_size = keep_size;
	keep_buffer = kva;
	keep_size = size;
	keep_header = (struct ncam_header){
		"NCAMKEP1", 1, c->a, c->b, c->c, c->bytes, c->d, c->d == 1 ? 10u : 8u, c->d == 1 ? 1u : 0u, 3, 1, { 0 },
	};
	lck_mtx_unlock(&keep_lock);
	if (old) {
		kmem_free(kernel_map, old, old_size);
	}
	cam_log("cam_probe: stream: a picture for the host: %ux%u stride %u, format %u, %u bytes (/dev/hakios-camera-keep)\n",
	    c->a, c->b, c->c, c->d, c->bytes);
	return 0;
}

static int
stream_write_dev(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_command c;
	if (uio_resid(uio) < (user_ssize_t)sizeof(c) || uiomove((caddr_t)&c, sizeof(c), uio) != 0) {
		return EINVAL;
	}
	switch (c.command) {
	case HAKIOS_CAMERA_EXPOSURE:
		lck_mtx_lock(&stream_lock);
		stream_ask.lines = c.a;
		stream_ask.gain = c.b;
		stream_ask.frame_lines = c.c;
		stream_ask.digital = c.d != 0 ? MIN(c.d, 16 * STREAM_DIGITAL_UNITY) : stream_ask.digital;
		stream_ask.pending = true;
		lck_mtx_unlock(&stream_lock);
		return 0;
	case HAKIOS_CAMERA_KEEP:
		return keep_picture(&c, uio);
	case HAKIOS_CAMERA_SENSOR:
		if (c.a >= hakios_board()->cameras.sensor_count || c.a >= 4 || !sensor_tabs[c.a].loaded) {
			return ENODEV;
		}
		lck_mtx_lock(&stream_lock);
		if (stream_target_sensor != c.a) {
			cam_log("cam_probe: stream: switching sensor %u -> %u (%s)\n", stream_target_sensor, c.a,
			    hakios_board()->cameras.sensors[c.a].chip);
			if (stream_beside == c.a) {
				stream_beside = stream_target_sensor;   /* (they change places) */
			}
			stream_target_sensor = c.a;
			stream_wanted = true;
		}
		lck_mtx_unlock(&stream_lock);
		wakeup(&stream_open);
		wakeup(&stream_sequence);
		thread_wakeup((event_t)&stream_irq.frames);
		return 0;
	case HAKIOS_CAMERA_BESIDE:
		lck_mtx_lock(&stream_lock);
		stream_beside = c.a < hakios_board()->cameras.sensor_count ? c.a : HAKIOS_CAMERA_NONE;
		lck_mtx_unlock(&stream_lock);
		return 0;
	case HAKIOS_CAMERA_STILL_LENS:
		__atomic_store_n(&stream_lens_still, c.a != 0, __ATOMIC_RELEASE);
		return 0;
	case HAKIOS_CAMERA_FOCUS:
		lck_mtx_lock(&stream_lock);
		stream_ask.focus = c.a;
		stream_ask.focus_pending = true;
		lck_mtx_unlock(&stream_lock);
		return 0;
	case HAKIOS_CAMERA_IQ: {
		if (!stream_ife) {
			return ENOTSUP;
		}
		if ((c.a & ~(HAKIOS_CAMERA_IQ_GAINS | HAKIOS_CAMERA_IQ_CCM)) || c.a == 0) {
			return EINVAL;
		}
		int16_t ccm[9];
		if (c.a & HAKIOS_CAMERA_IQ_CCM) {
			if (c.bytes != sizeof(ccm) || uio_resid(uio) < (user_ssize_t)sizeof(ccm) ||
			    uiomove((caddr_t)ccm, sizeof(ccm), uio) != 0) {
				return EINVAL;
			}
		} else if (c.bytes != 0) {
			return EINVAL;
		}
		lck_mtx_lock(&stream_lock);
		if (c.a & HAKIOS_CAMERA_IQ_GAINS) {
			stream_iq_ask.wb_r_q12 = c.c & 0xffffu;
			stream_iq_ask.wb_b_q12 = c.c >> 16;
			stream_iq_ask.wb_g_q12 = c.d ? c.d : 0x1000u;
		}
		if (c.a & HAKIOS_CAMERA_IQ_CCM) {
			memcpy(stream_iq_ask.ccm_q7, ccm, sizeof(ccm));
			stream_iq_ask.has_ccm = true;
		}
		stream_iq_ask.flags |= c.a;
		stream_iq_ask.pending = true;
		lck_mtx_unlock(&stream_lock);
		return 0;
	}
	case HAKIOS_CAMERA_IFE_SCALE: {
		if (!stream_ife_pref) {
			return ENOTSUP;
		}
		uint32_t w = c.a ? c.a : stream_full_default.width;
		uint32_t h = c.b ? c.b : stream_full_default.height;
		if (!stream_ife || w < FULL_WIDTH || w > ife_in.width || h < FULL_HEIGHT || h > ife_in.height || (w & 15u) || (h & 7u)) {
			return EINVAL;
		}
		struct ife_capture_layout candidate = ife_full_layout_size(w, h);
		if (candidate.slot_bytes > stream_full_max_slot_bytes) {
			return EINVAL;
		}
		lck_mtx_lock(&stream_lock);
		stream_view_pending = false;
		if (stream_view.id != 0) {
			bzero(&stream_view, sizeof(stream_view));
			stream_full_again = true;
			stream_wanted = true;
		}
		stream_target_stride = ife_full_stride(w);
		bzero(&stream_target_second, sizeof(stream_target_second));
		stream_target_hdr = false;
		if (stream_target_full_w != w || stream_target_full_h != h) {
			cam_log("cam_probe: stream: IFE FULL size %ux%u -> %ux%u\n",
			    stream_target_full_w, stream_target_full_h, w, h);
			stream_target_full_w = w;
			stream_target_full_h = h;
			stream_wanted = true;
		}
		lck_mtx_unlock(&stream_lock);
		wakeup(&stream_open);
		wakeup(&stream_sequence);
		thread_wakeup((event_t)&stream_irq.frames);
		return 0;
	}
	case HAKIOS_CAMERA_IFE_VIEW: {
		struct hakios_camera_view v;

		if (!stream_ife_pref || !stream_ife) {
			return ENOTSUP;
		}
		if (c.bytes != sizeof(v) || uio_resid(uio) < (user_ssize_t)sizeof(v) || uiomove((caddr_t)&v, sizeof(v), uio) != 0) {
			return EINVAL;
		}
		if (v.id == 0 || v.id > 255 || (v.flags & ~(HAKIOS_CAMERA_VIEW_VIDEO_RANGE | HAKIOS_CAMERA_VIEW_HDR))) {
			return EINVAL;
		}
		const bool hdr = v.flags & HAKIOS_CAMERA_VIEW_HDR;
		for (unsigned n = 0; n < (v.cut[1].width ? 2u : 1u); n++) {
			const struct hakios_camera_cut *t = &v.cut[n];

			if (((t->width | t->height | t->scaled_width | t->scaled_height | t->x | t->y) & 1) ||
			    t->width < (n ? 640u : 1280u) || t->height < (n ? 360u : 720u) ||
			    t->scaled_width > ife_in.width || t->scaled_height > ife_in.height ||
			    t->width > t->scaled_width || t->x > t->scaled_width - t->width ||
			    t->height > t->scaled_height || t->y > t->scaled_height - t->height ||
			    t->stride < t->width << hdr || t->stride > 4096u << hdr || (t->stride & 63u)) {
				return EINVAL;
			}
		}
		const struct hakios_camera_cut *t = &v.cut[0], *u = &v.cut[1];
		if (ife_full_layout_stride(t->width, t->height, t->stride).slot_bytes > (hdr ? STREAM_PICTURES / 2 : 1u) * stream_full_max_slot_bytes ||
		    u->width > 1920u || (uint64_t)u->stride * u->height * 3 / 2 > STREAM_SECOND_BYTES) {
			return EINVAL;
		}
		const struct stream_second also = u->width ? (struct stream_second){ u->width, u->height, u->stride } :
		    (struct stream_second){ 0 };
		lck_mtx_lock(&stream_lock);
		bool restarts = stream_target_full_w != t->width || stream_target_full_h != t->height || stream_target_hdr != hdr ||
		    stream_target_stride != t->stride || memcmp(&stream_target_second, &also, sizeof(also)) != 0;
		if (restarts) {
			cam_log("cam_probe: stream: IFE FULL size %ux%u -> a view of %ux%u stride %u at %u,%u of %ux%u%s, and %ux%u stride %u\n",
			    stream_target_full_w, stream_target_full_h, t->width, t->height, t->stride, t->x, t->y, t->scaled_width,
			    t->scaled_height, hdr ? ", HDR" : v.flags & HAKIOS_CAMERA_VIEW_VIDEO_RANGE ? ", video range" : "", u->width, u->height, u->stride);
			stream_target_full_w = t->width;
			stream_target_full_h = t->height;
			stream_target_stride = t->stride;
			stream_target_second = also;
			stream_target_hdr = hdr;
			stream_wanted = true;
		}
		stream_view = v;
		stream_view_pending = true;
		lck_mtx_unlock(&stream_lock);
		if (restarts) {
			wakeup(&stream_open);
			wakeup(&stream_sequence);
			thread_wakeup((event_t)&stream_irq.frames);
		}
		return 0;
	}
	case HAKIOS_CAMERA_IFE_SHADING: {
		struct hakios_camera_shading *sh;
		int error = ENOENT;

		if (!stream_ife_pref) {
			return ENOTSUP;
		}
		if (c.bytes != sizeof(*sh) || uio_resid(uio) < (user_ssize_t)sizeof(*sh)) {
			return EINVAL;
		}
		sh = kalloc_data(sizeof(*sh), Z_WAITOK | Z_ZERO);
		if (sh == NULL) {
			return ENOMEM;
		}
		if (uiomove((caddr_t)sh, sizeof(*sh), uio) != 0) {
			kfree_data(sh, sizeof(*sh));
			return EFAULT;
		}
		sh->chip[sizeof(sh->chip) - 1] = 0;
		lck_mtx_lock(&stream_lock);
		for (unsigned i = 0; i < hakios_board()->cameras.sensor_count && i < 4; i++) {
			if (strcasecmp(hakios_board()->cameras.sensors[i].chip, sh->chip) == 0 && sensor_tabs[i].loaded) {
				/* (a session reads it as it begins; the one there is between two frames) */
				if (!sensor_tabs[i].shaded || c.a == 1) {
					memcpy(sensor_tabs[i].shading, sh->gain, sizeof(sh->gain));
					for (unsigned c = 0; c < 4 && sensor_turns(i); c++) {
						/* (its maker's, for the picture as the sensor has it unturned) */
						uint16_t *g = &sensor_tabs[i].shading[c][0][0];
						const unsigned n = HAKIOS_CAMERA_SHADING_W * HAKIOS_CAMERA_SHADING_H;

						for (unsigned k = 0; k < n / 2; k++) {
							const uint16_t other = g[n - 1 - k];

							g[n - 1 - k] = g[k];
							g[k] = other;
						}
					}
					sensor_tabs[i].shaded = true;
					stream_shading_pending = stream_shading_pending || (c.a == 1 && cam_cur == &sensor_tabs[i]);
				}
				error = 0;
			}
		}
		lck_mtx_unlock(&stream_lock);
		kfree_data(sh, sizeof(*sh));
		return error;
	}
	case HAKIOS_CAMERA_FPS: {
		uint32_t want = c.a >= 200u ? 240u : c.a >= 100u ? 120u : c.a >= 50u ? 60u : 30u;
		bool wide = c.b == 1;
		lck_mtx_lock(&stream_lock);
		if (stream_target_fps != want || stream_target_wide != wide) {
			cam_log("cam_probe: stream: asked for %u fps%s\n", want, wide ? ", 16:9" : "");
			stream_target_fps = want;
			stream_target_wide = wide;
			stream_wanted = stream_wanted || stream_mode_wanted() != cam_cur->mode;
		}
		lck_mtx_unlock(&stream_lock);
		wakeup(&stream_open);
		wakeup(&stream_sequence);
		thread_wakeup((event_t)&stream_irq.frames);
		return 0;
	}
	default:
		return EINVAL;
	}
}

static int
keep_open_dev(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
keep_read_dev(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	off_t off = uio_offset(uio);
	int error = 0;
	if (off < 0) {
		return EINVAL;
	}
	lck_mtx_lock(&keep_lock);
	if (!keep_buffer) {
		lck_mtx_unlock(&keep_lock);
		return 0;
	}
	if (off < (off_t)sizeof(keep_header)) {
		error = uiomove((caddr_t)&keep_header + off, (int)MIN(uio_resid(uio), (off_t)sizeof(keep_header) - off), uio);
		off = uio_offset(uio);
	}
	off -= (off_t)sizeof(keep_header);
	if (!error && uio_resid(uio) > 0 && off >= 0 && off < (off_t)keep_header.bytes) {
		error = uiomove((caddr_t)(keep_buffer + off), (int)MIN(uio_resid(uio), (off_t)keep_header.bytes - off), uio);
	}
	lck_mtx_unlock(&keep_lock);
	return error;
}

static const struct cdevsw stream_cdevsw = {
	.d_open = stream_open_dev, .d_close = stream_close_dev, .d_read = stream_read_dev, .d_write = stream_write_dev,
	.d_ioctl = stream_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0,
};
static const struct cdevsw keep_cdevsw = {
	.d_open = keep_open_dev, .d_close = cam_nothing, .d_read = keep_read_dev, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0,
};

/* Made as the probe thread starts, before cameracaptured looks for cameras. */
static bool
stream_make_nodes(void)
{
	int major = cdevsw_add(-1, &stream_cdevsw), keep_major = cdevsw_add(-1, &keep_cdevsw);
	return major >= 0 && keep_major >= 0 &&
	       devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera") != NULL &&
	       devfs_make_node(makedev(keep_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0444, "hakios-camera-keep") != NULL;
}

/* A session whenever an open device is read, until a teardown that could leave DMA running. */
/*
 * The sensor in use into the mode asked for, its exposure as long as it was. False when the frame has another shape than the
 * last session's: a view of that one's is not one of this. Under stream_lock, between two sessions.
 */
static bool
stream_mode_use(void)
{
	static uint32_t last_width, last_height;
	const unsigned mode = stream_mode_wanted();

	if (mode != cam_cur->mode) {
		const uint64_t ns = (uint64_t)stream_ask.lines * STREAM_LINE_NS;

		cam_mode_use(cam_cur, mode);
		uint64_t lines = MAX(ns / STREAM_LINE_NS, 1), most = STREAM_FRAME_LINES - STREAM_MARGIN;
		if (lines > most) {
			stream_ask.gain = (uint32_t)MIN((uint64_t)stream_ask.gain * lines / most, STREAM_GAIN_MAX);
			lines = most;
		}
		stream_ask.lines = (uint32_t)lines;
		stream_ask.frame_lines = 0;
	}
	stream_ife = stream_ife_pref && ife_in_choose() && (ife_in_native() || cam_cur->shaded);
	const uint64_t now = (uint64_t)RAW_WIDTH * last_height, before = (uint64_t)last_width * RAW_HEIGHT;
	const bool kept = last_height == 0 || (now * 100 < before * 105 && before * 100 < now * 105);
	last_width = RAW_WIDTH;
	last_height = RAW_HEIGHT;
	return kept;
}

/*
 * The view of the last session on this sensor's frame: pictures of the same sizes, of the whole frame as far as their shape
 * goes. So another sensor begins with the pictures that are wanted of it, and not twice: it began with a picture of its
 * whole frame, and as the view asked for after the first of them was of another size the session was made again, a third of a
 * second more without a picture. False when the frame is smaller than a picture. Under stream_lock.
 */
static bool
stream_view_fit(void)
{
	struct hakios_camera_view v = stream_view;

	if (v.id == 0) {
		return false;
	}
	for (unsigned n = 0; n < (v.cut[1].width ? 2u : 1u); n++) {
		struct hakios_camera_cut *t = &v.cut[n];
		const uint32_t in_w = ife_in.width, in_h = ife_in.height;

		if (t->width > in_w || t->height > in_h) {
			return false;
		}
		if ((uint64_t)t->width * in_h >= (uint64_t)t->height * in_w) {
			t->scaled_width = t->width;
			t->scaled_height = (uint32_t)(((uint64_t)in_h * t->width + in_w - 1) / in_w + 1) & ~1u;
		} else {
			t->scaled_height = t->height;
			t->scaled_width = (uint32_t)(((uint64_t)in_w * t->height + in_h - 1) / in_h + 1) & ~1u;
		}
		t->scaled_width = MIN(t->scaled_width, in_w & ~1u);
		t->scaled_height = MIN(t->scaled_height, in_h & ~1u);
		t->x = ((t->scaled_width - t->width) / 2) & ~1u;
		t->y = ((t->scaled_height - t->height) / 2) & ~1u;
	}
	stream_view = v;
	stream_view_pending = true;
	return true;
}

static void
stream_serve(bool from_probe)
{
	(void)PE_parse_boot_argn("cam_probe_fail", &stream_fail_after, sizeof(stream_fail_after));
	stream_fail_after = stream_fail_after ? 3 : 0;
	cam_log("cam_probe: %s serving /dev/hakios-camera (IMX789 mode 1, %u x %u RAW10 BGGR)%s\n",
	    from_probe ? "level 4" : "cam=5", RAW_WIDTH, RAW_HEIGHT,
	    stream_fail_after ? ", the first session to fail after 3 frames" : "");
	unsigned sessions = 0, sensor_was = active_sensor;
	struct stream_persist ps = { 0 };
	for (;;) {
		lck_mtx_lock(&stream_lock);
		if (!(stream_open && (stream_wanted || stream_target_sensor != active_sensor ||
		    stream_mode_wanted() != cam_cur->mode ||
		    (stream_ife && stream_full_changed()))) &&
		    (ps.kva || ps.ctx || ps.path.up)) {
			lck_mtx_unlock(&stream_lock);
			stream_persist_release(&ps, true);
			lck_mtx_lock(&stream_lock);
		}
		while (!(stream_open && (stream_wanted || stream_target_sensor != active_sensor ||
		    stream_mode_wanted() != cam_cur->mode ||
		    (stream_ife && stream_full_changed())))) {
			(void)msleep(&stream_open, &stream_lock, PZERO, "hakios-camera-idle", NULL);
		}
		unsigned want = stream_target_sensor;
		uint32_t want_w = stream_target_full_w, want_h = stream_target_full_h;
		stream_wanted = false;
		stream_sessions_count = ++sessions;
		lck_mtx_unlock(&stream_lock);
		if (want != active_sensor && !cam_select_sensor(want)) {
			cam_log("cam_probe: stream: failed to select sensor %u\n", want);
			stream_persist_release(&ps, true);
			continue;
		}
		lck_mtx_lock(&stream_lock);
		const bool shape_kept = stream_mode_use();
		const bool fitted = stream_ife && want != sensor_was && stream_view_fit();

		sensor_was = want;
		/* (the scalers make nothing larger: with more asked for than the sensor has, the IFE stops in the first frame) */
		if (stream_ife && !fitted && (!shape_kept || stream_target_full_w > ife_in.width || stream_target_full_h > ife_in.height ||
		    (stream_view.id != 0 && (stream_view.cut[0].scaled_width > ife_in.width || stream_view.cut[0].scaled_height > ife_in.height ||
		    stream_view.cut[1].scaled_width > ife_in.width || stream_view.cut[1].scaled_height > ife_in.height)))) {
			bzero(&stream_view, sizeof(stream_view));
			stream_view_pending = false;
			/* (all of the frame, in its shape, until a view is asked for) */
			uint32_t w = MIN(1920u, ife_in.width) & ~15u, h = (uint32_t)((uint64_t)w * ife_in.height / ife_in.width) & ~7u;
			if (h < FULL_HEIGHT || ife_full_layout_size(w, h).slot_bytes > stream_full_max_slot_bytes) {
				w = MIN(stream_full_default.width, ife_in.width);
				h = MIN(stream_full_default.height, ife_in.height);
			}
			stream_target_full_w = w;
			stream_target_full_h = h;
			stream_target_stride = ife_full_stride(stream_target_full_w);
			bzero(&stream_target_second, sizeof(stream_target_second));
			stream_target_hdr = false;
		}
		want_w = stream_target_full_w;
		want_h = stream_target_full_h;
		uint32_t want_stride = stream_target_stride;
		stream_full_again = false;
		stream_second = stream_target_second;
		stream_hdr = stream_target_hdr;
		lck_mtx_unlock(&stream_lock);
		if (stream_ife && (want_w != stream_full.width || want_h != stream_full.height || want_stride != stream_full.stride)) {
			stream_full = ife_full_layout_stride(want_w, want_h, want_stride);
			stream_pictures = MIN(STREAM_PICTURES, STREAM_PICTURES * stream_full_max_slot_bytes / stream_full.slot_bytes);
		}
		cam_log("cam_probe: stream: session %u starting (%s, sensor %u, %u fps, mode %u, %ux%u)\n", sessions, SENSOR->chip,
		    active_sensor, cam_cur->modes[cam_cur->mode].fps, cam_cur->modes[cam_cur->mode].index, RAW_WIDTH, RAW_HEIGHT);
		if (!stream_session(&ps)) {
			lck_mtx_lock(&stream_lock);
			stream_broken = true;
			lck_mtx_unlock(&stream_lock);
			wakeup(&stream_sequence);
			cam_log("cam_probe: %s FAIL (session %u teardown uncertain: the camera stays off)\n",
			    from_probe ? "level 4" : "cam=5", sessions);
			return;
		}
	}
}

static void
cam_probe_thread(void *arg, __unused wait_result_t result)
{
	unsigned level = (unsigned)(uintptr_t)arg;
	if (level == 0) {
		stream_serve(false);
		thread_terminate(current_thread());
		return;
	}
	/* Give USB logging time to start before testing the camera power domain. */
	assert_wait_timeout((event_t)&cam_probe_thread, THREAD_UNINT, 12, NSEC_PER_SEC);
	thread_block(THREAD_CONTINUE_NULL);
	cam_log("cam_probe: mapping camera registers\n");
	struct cam_probe cam = { 0 };
	cam.gcc = map_registers(GCC_PA, 0x1000);
	cam.camcc = map_registers(CAMCC_PA, CAMCC_SIZE);
	cam.cci = cam.ccis[WIRED->cci] = map_registers(CCI_PA(WIRED->cci), 0x1000);
	cam.tlmm = map_registers(TLMM_PA, TLMM_SIZE);
	const char *step = "MMIO map";
	bool ok = cam.gcc && cam.camcc && cam.cci && cam.tlmm;
	if (ok) {
		step = "camera clocks";
		cam_log("cam_probe: starting camera clocks\n");
		ok = cam_clocks_up(&cam);
	}
	if (ok) {
		step = "CCI0 reset";
		ok = cci_start(&cam);
	}
	if (ok) {
		step = "sensor power and chip ID";
		ok = sensor_probe(&cam);
	}
	bool restored = cam_restore(&cam);
	unmap_registers(cam.tlmm, TLMM_SIZE);
	unmap_registers(cam.cci, 0x1000);
	unmap_registers(cam.camcc, CAMCC_SIZE);
	unmap_registers(cam.gcc, 0x1000);
	if (ok && restored) {
		cam_log("cam_probe: level 1 PASS (IMX789 0x0789, state restored)\n");
		if (level >= 2) {
			cam_log("cam_probe: level 2 starting test-pattern capture\n");
			if (cam_tpg_capture() && level >= 3) {
				cam_log("cam_probe: level 3 starting IMX789 capture\n");
				bool sensor_ok = cam_sensor_capture();
				if (sensor_ok && level >= 4) {
					bool safe = true;
					if (level >= 5) {
						cam_log("cam_probe: level %u starting the IFE0 pixel path\n", level);
						(void)cam_ife_capture(level, &safe);
					}
					if (safe) {
						stream_serve(true);
					}
				}
			}
		}
	} else {
		cam_log("cam_probe: level 1 FAIL (%s, restore %s)\n", ok ? "cleanup" : step, restored ? "OK" : "FAILED");
	}
	thread_terminate(current_thread());
}
/* ---- what the board, the SoC file and fw/ say ---- */

/* The sensor's wiring, from the board's camera { } sensor@N and the SoC file's camera { }; false (said why) if it is not one this driver drives. */
static bool
cam_wiring_sensor(unsigned idx)
{
	const struct hakios_board *b = hakios_board();
	if (idx >= b->cameras.sensor_count || idx >= 4) {
		cam_log("cam_probe: disabled: sensor index %u out of range (%u)\n", idx, b->cameras.sensor_count);
		return false;
	}
	const struct hakios_camera_sensor *w = &b->cameras.sensors[idx];
	bool is_imx789 = strcmp(w->chip, "IMX789") == 0;
	bool is_imx615 = strcmp(w->chip, "IMX615") == 0;
	bool is_s5kjn1 = strcmp(w->chip, "S5KJN1SQ03") == 0;
	bool is_ov08a10 = strcmp(w->chip, "OV08A10") == 0;
	if ((!is_imx789 && !is_imx615 && !is_s5kjn1 && !is_ov08a10) || w->cci > 1 || w->cci_master > 1 ||
	    w->vana.kind != HAKIOS_SUPPLY_RPMH || w->vdig.kind != HAKIOS_SUPPLY_RPMH || w->vio.kind != HAKIOS_SUPPLY_RPMH ||
	    (is_imx789 && (w->vaux.kind != HAKIOS_SUPPLY_RPMH || w->focus_motor != HAKIOS_FOCUS_AK7377 || w->focus_supply[0] == 0)) ||
	    w->mclk >= CAMERA.mclk_count || w->csiphy >= CAMERA.csiphy_count) {
		cam_log("cam_probe: disabled: sensor %s (%s) wiring unsupported\n", w->name, w->chip);
		return false;
	}
	if (b->pins.tlmm == 0 || b->clocks.gcc == 0 || CAMERA.camcc == 0 || CAMERA.cci == 0 || CAMERA.cpas == 0 ||
	    CAMERA.camnoc == 0 || CAMERA.csid_top == 0 || CAMERA.csid == 0 || CAMERA.ife == 0 || CAMERA.tpg == 0 ||
	    CAMERA.cdm == 0 || CAMERA.csiphy == 0 || CAMERA.top_gdsc == 0 || CAMERA.ife_gdsc == 0 ||
	    CAMERA.csid_interrupt == 0) {
		cam_log("cam_probe: disabled: the SoC file's camera { } does not say where Titan 680's blocks are\n");
		return false;
	}
	active_sensor = idx;
	cam_cur = &sensor_tabs[idx];
	if (!cam_cur->loaded) {
		cam_cur->slave7 = is_imx789 ? 0x1au : is_ov08a10 ? 0x36u : 0x10u;
		cam_cur->id_addr = is_s5kjn1 ? 0x0000u : is_ov08a10 ? 0x300bu : 0x0016u;
		cam_cur->chip_id = is_imx789 ? 0x0789u : is_imx615 ? 0x0615u : is_s5kjn1 ? 0x38e1u : 0x0841u;
		cam_cur->bayer = is_imx615 ? 0u : is_s5kjn1 ? 2u : 3u;
		cam_cur->mclk_before_reset = is_imx615 || is_ov08a10;
		cam_cur->mclk_delay_us = is_s5kjn1 ? 10000u : 1000u;
	}
	lens_wire(idx);
	const uint32_t gcc[] = { CAMERA.gcc_ahb_branch, CAMERA.gcc_xo_branch, CAMERA.gcc_hf_axi_branch, CAMERA.gcc_sf_axi_branch };
	for (unsigned i = 0; i < 4; i++) {
		if ((gcc[i] & ~0xfffu) != (CAMERA.gcc_ahb_branch & ~0xfffu)) {
			cam_log("cam_probe: disabled: the camera's GCC branches are not on one page\n");
			return false;
		}
		gcc_gates[i] = gcc[i] & 0xfffu;
	}
	return true;
}

/* "RWCTAB02" (components/camera/tools/camsensor.py) */
struct ctab_head {
	char magic[8];
	uint32_t slave, address_bytes, data_bytes, id_address, id, id_mask, lane_assign, modes;
};
struct ctab_mode {
	uint32_t width, height, x, y, lanes, cphy, settle, pixel_clock, line_length, frame_length, fps_milli, data_type;
};
struct ctab_entry {
	uint16_t address, data;
	uint8_t address_bytes, data_bytes, operation, zero;
	uint32_t delay_us;
};

/* One named table of the file into cam_regs_pool[] from cam_regs_used on: word-address byte writes only. */
static bool
ctab_table(const char *file, const uint8_t *at, const uint8_t *end, const char *name, const struct cam_reg **regs, unsigned *count)
{
	uint32_t blocks = *(const uint32_t *)at;
	at += 4;
	for (uint32_t t = 0; t < blocks && at + 12 <= end; t++) {
		uint32_t n = *(const uint32_t *)(at + 8);
		const struct ctab_entry *e = (const struct ctab_entry *)(at + 12);
		if (at + 12 + (uint64_t)n * sizeof(*e) > end) {
			break;
		}
		if (strncmp((const char *)at, name, 8) == 0) {
			if (n == 0 || cam_regs_used + n > sizeof(cam_regs_pool) / sizeof(cam_regs_pool[0])) {
				return false;
			}
			for (uint32_t i = 0; i < n; i++) {
				if (e[i].address_bytes != 2 || (e[i].data_bytes != 1 && e[i].data_bytes != 2) || e[i].operation != 0 ||
				    (e[i].data_bytes == 1 && e[i].data > 0xff)) {
					cam_log("cam_probe: %s: %s has unsupported write (ab=%u db=%u op=%u)\n",
					    file, name, e[i].address_bytes, e[i].data_bytes, e[i].operation);
					return false;
				}
				cam_regs_pool[cam_regs_used + i] = (struct cam_reg){ e[i].address, e[i].data, e[i].data_bytes, e[i].delay_us };
			}
			*regs = &cam_regs_pool[cam_regs_used];
			*count = n;
			cam_regs_used += n;
			return true;
		}
		at += 12 + n * sizeof(*e);
	}
	cam_log("cam_probe: %s has no %s table\n", file, name);
	return false;
}

/* Another mode's rows after the mode's own writes, which are the last in cam_regs_pool[]: SMIA's window and sizes only (the
 * first and last line, the height made and the height given), not its clock, line or frame length. */
static bool
ctab_rows(const char *file, const uint8_t *at, const uint8_t *end, unsigned index, unsigned *count)
{
	static const uint16_t window[] = { 0x0346, 0x0347, 0x034a, 0x034b, 0x034e, 0x034f, 0x040e, 0x040f };
	const unsigned first = cam_regs_used;
	const struct cam_reg *regs;
	unsigned n, taken = 0;
	char name[8];

	snprintf(name, sizeof(name), "res%u", index);
	if (!ctab_table(file, at, end, name, &regs, &n)) {
		return false;
	}
	for (unsigned i = 0; i < n; i++) {
		for (unsigned k = 0; k < sizeof(window) / sizeof(window[0]); k++) {
			if (regs[i].addr == window[k] && regs[i].data_bytes == 1) {
				cam_regs_pool[first + taken++] = regs[i];
				break;
			}
		}
	}
	cam_regs_used = first + taken;
	*count += taken;
	return taken == sizeof(window) / sizeof(window[0]);
}

static bool
cam_tables_load_sensor(unsigned idx)
{
	const struct hakios_board *b = hakios_board();
	if (idx >= b->cameras.sensor_count || idx >= 4) {
		return false;
	}
	const struct hakios_camera_sensor *w = &b->cameras.sensors[idx];
	bool is_imx789 = strcmp(w->chip, "IMX789") == 0;
	bool is_imx615 = strcmp(w->chip, "IMX615") == 0;
	bool is_s5kjn1 = strcmp(w->chip, "S5KJN1SQ03") == 0;
	bool is_ov08a10 = strcmp(w->chip, "OV08A10") == 0;
	if (!is_imx789 && !is_imx615 && !is_s5kjn1 && !is_ov08a10) {
		return false;
	}
	const char *file = is_imx789 ? "camera-imx789.tab" : is_imx615 ? "camera-imx615.tab" :
	    is_s5kjn1 ? "camera-s5kjn1sq03.tab" : "camera-ov08a10.tab";
	uint32_t mode_idx = is_ov08a10 ? 0u : CAM_TABLES_MODE;
	uint64_t size = 0;
	const struct ctab_head *h = (const struct ctab_head *)hakios_wifi_file(file, &size);
	if (h == NULL || size < sizeof(*h) || memcmp(h->magic, "RWCTAB02", 8) != 0 || h->modes <= mode_idx || h->modes > 64 ||
	    size < sizeof(*h) + h->modes * sizeof(struct ctab_mode)) {
		cam_log("cam_probe: no %s (RWCTAB02) in fw/ of the small image\n", file);
		return false;
	}
	const struct ctab_mode *m = (const struct ctab_mode *)(h + 1) + mode_idx;
	uint32_t line = m->width * 10u / 8u;
	uint32_t stride = (line + 15u) & ~15u;
	uint32_t frame_bytes = stride * m->height;
	if (m->data_type != DT_RAW10 || m->fps_milli == 0 || m->width == 0 || m->height == 0 ||
	    (frame_bytes % 256u) != 0 ||
	    m->frame_length <= STREAM_MARGIN + STREAM_LINES_MIN || m->frame_length > STREAM_FRAME_LINES_MAX ||
	    (is_imx789 && (h->slave != 0x34 || h->id != 0x789 || m->lanes != 3 || m->cphy != 1)) ||
	    (is_imx615 && (h->slave != 0x20 || h->id != 0x615 || m->lanes != 4 || m->cphy != 0)) ||
	    (is_s5kjn1 && (h->slave != 0x20 || h->id != 0x38e1 || m->lanes != 4 || m->cphy != 0)) ||
	    (is_ov08a10 && (h->slave != 0x6c || h->id != 0x841 || m->lanes != 2 || m->cphy != 0))) {
		cam_log("cam_probe: %s mode %u does not match %s (%ux%u, lanes=%u cphy=%u dt=%#x)\n",
		    file, mode_idx, w->chip, m->width, m->height, m->lanes, m->cphy, m->data_type);
		return false;
	}
	const uint8_t *end = (const uint8_t *)h + size;
	const uint8_t *at = (const uint8_t *)((const struct ctab_mode *)(h + 1) + h->modes);
	for (int p = 0; p < 2; p++) {
		if (at + 12 > end) {
			return false;
		}
		at += 12 + *(const uint32_t *)(at + 8) * sizeof(struct ctab_entry);
	}
	if (at + 4 > end) {
		return false;
	}
	struct cam_sensor_tab *t = &sensor_tabs[idx];
	char mode_name[8];
	snprintf(mode_name, sizeof(mode_name), "res%u", mode_idx);
	if (!ctab_table(file, at, end, "init", &t->init_regs, &t->init_count) ||
	    !ctab_table(file, at, end, mode_name, &t->mode_regs, &t->mode_count) ||
	    !ctab_table(file, at, end, "holdon", &t->holdon_regs, &t->holdon_count) ||
	    !ctab_table(file, at, end, "holdoff", &t->holdoff_regs, &t->holdoff_count)) {
		return false;
	}
	(void)ctab_table(file, at, end, "on", &t->on_regs, &t->on_count);
	(void)ctab_table(file, at, end, "off", &t->off_regs, &t->off_count);
	t->file = file;
	t->slave7 = (uint8_t)(h->slave >> 1);
	t->id_addr = (uint16_t)h->id_address;
	t->chip_id = (uint16_t)h->id;
	t->lane_assign = h->lane_assign;
	t->width = m->width;
	t->height = m->height;
	t->stride = stride;
	t->frame_bytes = frame_bytes;
	t->lanes = m->lanes;
	t->cphy = m->cphy;
	t->settle = m->settle;
	t->frame_length = m->frame_length;
	t->fps_milli = m->fps_milli;
	t->modes[0] = (struct cam_mode){ .regs = t->mode_regs, .count = t->mode_count, .index = mode_idx, .width = m->width,
		.height = m->height, .stride = stride, .frame_bytes = frame_bytes, .settle = m->settle,
		.frame_length = m->frame_length, .fps_milli = m->fps_milli, .pixel_clock = m->pixel_clock, .fps = 30, .pitch = 1 };
	t->modes_count = 1;
	t->mode = 0;
	for (unsigned i = 0; i < sizeof(cam_mode_specs) / sizeof(cam_mode_specs[0]) && t->modes_count < CAM_MODES; i++) {
		const struct cam_mode_spec *s = &cam_mode_specs[i];
		struct cam_mode *to = &t->modes[t->modes_count];

		if (strcmp(s->chip, w->chip) != 0 || s->index >= h->modes || s->rows >= h->modes) {
			continue;
		}
		const struct ctab_mode *v = (const struct ctab_mode *)(h + 1) + s->index;
		const struct ctab_mode *rows = s->rows ? (const struct ctab_mode *)(h + 1) + s->rows : v;
		const uint32_t its_stride = (v->width * 10u / 8u + 15u) & ~15u;
		/* (the slots begin on 256 bytes) */
		const uint32_t its_bytes = (its_stride * rows->height + 255u) & ~255u;
		if (v->lanes != m->lanes || v->cphy != m->cphy || v->data_type != DT_RAW10 || v->width == 0 || rows->width != v->width ||
		    its_bytes > frame_bytes || v->frame_length <= STREAM_MARGIN + STREAM_LINES_MIN ||
		    v->frame_length * s->stretch > STREAM_FRAME_LINES_MAX || v->fps_milli + 2000u < s->fps * s->stretch * 1000u) {
			cam_log("cam_probe: %s mode %u is not one for %u fps\n", file, s->index, s->fps);
			continue;
		}
		*to = (struct cam_mode){ .index = s->index, .width = v->width, .height = rows->height, .stride = its_stride,
			.frame_bytes = its_bytes, .settle = v->settle, .frame_length = (s->lines ? s->lines : v->frame_length) * s->stretch,
			.fps_milli = v->fps_milli / s->stretch, .pixel_clock = v->pixel_clock, .fps = s->fps, .pitch = s->pitch,
			.wide = s->wide };
		snprintf(mode_name, sizeof(mode_name), "res%u", s->index);
		if (!ctab_table(file, at, end, mode_name, &to->regs, &to->count) ||
		    (s->rows && !ctab_rows(file, at, end, s->rows, &to->count))) {
			continue;
		}
		cam_log("cam_probe: %s mode %u: %ux%u at %u.%03u fps, %u writes\n", file, s->index, to->width, to->height,
		    to->fps_milli / 1000, to->fps_milli % 1000, to->count);
		t->modes_count++;
	}
	t->gain_scale = is_imx789 ? 16384u : 1024u;
	t->exp_kind = is_s5kjn1 ? EXP_S5K : is_ov08a10 ? EXP_OV16 : EXP_SONY;
	/* CamX V3.5.1 colorFilterArrangement (resolutionData w[5]): IMX615=3 (RGGB), S5KJN1SQ03=1 (GBRG), IMX789/OV08A10=0 (BGGR). */
	t->bayer = is_imx615 ? 0u : is_s5kjn1 ? 2u : 3u;
	if (sensor_turns(idx)) {
		t->bayer = 3u - t->bayer;       /* (read from the other corner) */
	}
	t->mclk_before_reset = is_imx615 || is_ov08a10;
	t->mclk_delay_us = is_s5kjn1 ? 10000u : 1000u;
	t->loaded = true;
	static const char *const bayer_names[4] = { "RGGB", "GRBG", "GBRG", "BGGR" };
	cam_log("cam_probe: %s mode %u (%s %ux%u %s stride %u %u-%s): init %u, mode %u writes, settle %u, frame %u lines at %u.%03u fps\n",
	    file, mode_idx, w->chip, m->width, m->height, bayer_names[t->bayer & 3u], stride, m->lanes, m->cphy ? "C-PHY" : "D-PHY",
	    t->init_count, t->mode_count, m->settle, m->frame_length, m->fps_milli / 1000, m->fps_milli % 1000);
	return true;
}

static bool
cam_select_sensor(unsigned idx)
{
	if (!cam_wiring_sensor(idx)) {
		return false;
	}
	/* (every session chooses it anew -- stream_serve() --: another sensor has the IFE once it was given its lens shading) */
	stream_ife = stream_ife_pref && ife_in_choose() && (idx == hakios_board()->cameras.darwin_sensor || cam_cur->shaded);
	lck_mtx_lock(&stream_lock);
	stream_ask.lines = STREAM_FRAME_LINES > STREAM_MARGIN ? STREAM_FRAME_LINES - STREAM_MARGIN : 2000u;
	stream_ask.gain = STREAM_START_GAIN;
	stream_ask.frame_lines = 0;
	stream_ask.pending = false;
	lck_mtx_unlock(&stream_lock);
	return true;
}

/* "RWIFE001" (components/camera/tools/camife.py) */
static bool
cam_ife_load(void)
{
	uint64_t size = 0;
	const uint8_t *f = hakios_wifi_file(CAM_IFE_FILE, &size);
	const uint64_t head = 8 + 6 * 4 + 64;
	if (f == NULL || size < head || memcmp(f, "RWIFE001", 8) != 0) {
		cam_log("cam_probe: no %s (RWIFE001) in fw/ of the small image\n", CAM_IFE_FILE);
		return false;
	}
	memcpy(&cam_ife, f + 8, 6 * 4);
	memcpy(cam_ife.source, f + 8 + 6 * 4, sizeof(cam_ife.source));
	cam_ife.source[sizeof(cam_ife.source) - 1] = 0;
	uint64_t words = (uint64_t)cam_ife.init_words + cam_ife.cdm_words + cam_ife.fixups;
	if (size != head + 4 * words || cam_ife.cdm_bytes == 0 || cam_ife.cdm_bytes > 4ull * cam_ife.cdm_words ||
	    cam_ife.cdm_bytes > 0x100000) {
		cam_log("cam_probe: %s does not hold together\n", CAM_IFE_FILE);
		return false;
	}
	cam_ife_init = (const uint32_t *)(f + head);
	cam_ife_cdm = cam_ife_init + cam_ife.init_words;
	cam_ife_cdm_fixups = cam_ife_cdm + cam_ife.cdm_words;
	for (uint32_t i = 0; i < cam_ife.fixups; i++) {
		if (cam_ife_cdm_fixups[i] >= cam_ife.cdm_words) {
			cam_log("cam_probe: %s: a fixup outside the CDM words\n", CAM_IFE_FILE);
			return false;
		}
	}
	cam_log("cam_probe: %s: %u register writes and %u DMI tables (%s), CDM %u bytes\n", CAM_IFE_FILE, cam_ife.writes,
	    cam_ife.tables, cam_ife.source, cam_ife.cdm_bytes);
	return true;
}

void
hakios_cam_probe_init(void)
{
	if (!hakios_board_has(HAKIOS_HAS_CAMERA_SM8450)) {
		return;
	}
	uint32_t level = 0, cam = 0, iris = 0, service = 0, icp = 0;
	PE_parse_boot_argn("cam_probe", &level, sizeof(level));
	PE_parse_boot_argn("cam", &cam, sizeof(cam));
	PE_parse_boot_argn("icp_probe", &icp, sizeof(icp));
	if (icp) {
		if (cam || level) {
			loader_log_line("icp_probe: requires cam=0 and cam_probe=0\n");
		} else {
			hakios_icp_probe_init(icp);
		}
		return;
	}
	if (CONFIG_VIDEO_IRIS2 && hakios_board_has(HAKIOS_HAS_VIDEO_IRIS2)) {
		PE_parse_boot_argn("iris_probe", &iris, sizeof(iris));
		PE_parse_boot_argn("iris", &service, sizeof(service));
	}
	if (iris && iris != 7 && !cam && !level) {
		hakios_iris_probe_init(iris);
		return;
	}
	if ((iris == 7 || (!iris && service)) && cam == 5 && !level) {
		hakios_iris_probe_init(7);
	} else if (iris == 7) {
		loader_log_line("iris_probe: level 7 requires cam=5 and cam_probe=0\n");
	} else if (iris) {
		loader_log_line("iris_probe: requires cam=0 and cam_probe=0\n");
	}
	/* icp=1 (CONFIG_ICP): Camera.app's stills through the ISP's BPS and IPE, /dev/hakios-icp */
	uint32_t icp_service = 0;
	PE_parse_boot_argn("icp", &icp_service, sizeof(icp_service));
	if (icp_service && cam == 5 && !level && hakios_cam_rails_ready()) {
		hakios_icp_service_init();
	}
	if (level == 0 && cam == 0) {
		return;
	}
	if (level > 6) {
		cam_log("cam_probe: unsupported level %u (available: 1 chip ID, 2 test pattern, 3 IMX789 frames, "
		    "4 /dev/hakios-camera, 5 IFE0 preview, 6 IFE0 native-size NV12)\n", level);
		return;
	}
	if (level == 0 && cam != 5) {
		cam_log("cam_probe: cam=%u ignored (use cam=5 for /dev/hakios-camera, or cam_probe=1..6 for diagnostics)\n", cam);
		return;
	}
	if (!hakios_cam_rails_ready()) {
		cam_log("cam_probe: %s FAIL (SM8450 RPMh controller unavailable)\n", level ? "level 1" : "cam=5");
		return;
	}
	unsigned back_idx = hakios_board()->cameras.darwin_sensor;
	unsigned sensor_count = hakios_board()->cameras.sensor_count;
	if (!cam_wiring_sensor(back_idx)) {
		return;
	}
	if (level != 1 && level != 2) {
		if (!cam_tables_load_sensor(back_idx)) {
			return;
		}
		for (unsigned i = 0; i < sensor_count && i < 4; i++) {
			if (i != back_idx) {
				(void)cam_tables_load_sensor(i);
			}
		}
	}
	/* Optional cam_sensor=<name> for cam_probe=1..3 hardware testing of any configured sensor. */
	char sensor_arg[16] = "";
	unsigned start_idx = back_idx;
	if (PE_parse_boot_argn("cam_sensor", sensor_arg, sizeof(sensor_arg))) {
		for (unsigned i = 0; i < sensor_count && i < 4; i++) {
			if (strcmp(sensor_arg, hakios_board()->cameras.sensors[i].name) == 0) {
				start_idx = i;
				break;
			}
		}
	}
	uint32_t preview = 0;
	PE_parse_boot_argn("cam_ife_preview", &preview, sizeof(preview));
	stream_ife_pref = level == 0 && (preview == 1 || preview == 2);
	if ((stream_ife_pref || level >= 5) && !cam_ife_load()) {
		stream_ife_pref = false;
		if (level >= 5) {
			return;
		}
		cam_log("cam_probe: cam=5 serves RAW10 only\n");
	}
	if (stream_ife_pref) {
		stream_full_default = ife_full_layout(preview == 2);
		stream_full = stream_full_default;
		stream_target_full_w = stream_full.width;
		stream_target_full_h = stream_full.height;
		stream_target_stride = stream_full.stride;
		stream_full_max_slot_bytes = stream_full.slot_bytes;
	}
	if (!cam_select_sensor(start_idx)) {
		return;
	}
	stream_target_sensor = start_idx;
	if (level == 0 || (level >= 4 && level <= 6)) {
		if (!stream_make_nodes()) {
			cam_log("cam_probe: %s FAIL (cannot make /dev/hakios-camera)\n", level ? "level 4" : "cam=5");
			return;
		}
		cam_probe_cameras[0] = '\0';
		size_t pos = 0;
		for (unsigned i = 0; i < sensor_count && i < 4; i++) {
			if (!sensor_tabs[i].loaded) {
				continue;
			}
			const char *chip = hakios_board()->cameras.sensors[i].chip;
			char lower[16];
			size_t k = 0;
			for (; chip[k] && k < sizeof(lower) - 1; k++) {
				lower[k] = (chip[k] >= 'A' && chip[k] <= 'Z') ? (char)(chip[k] - 'A' + 'a') : chip[k];
			}
			lower[k] = '\0';
			int n = snprintf(cam_probe_cameras + pos, sizeof(cam_probe_cameras) - pos, "%s%u:%s",
			    pos ? "," : "", i + 1u, lower);
			if (n > 0 && (size_t)n < sizeof(cam_probe_cameras) - pos) {
				pos += (size_t)n;
			}
		}
	}
	if (level == 0) {
		cam_log("cam_probe: cam=5 scheduled\n");
	} else {
		cam_log("cam_probe: level %u scheduled\n", level);
	}
	thread_t thread;
	if (kernel_thread_start(cam_probe_thread, (void *)(uintptr_t)level, &thread) != KERN_SUCCESS) {
		cam_log("cam_probe: %s FAIL (cannot start thread)\n", level ? "level 1" : "cam=5");
		return;
	}
	thread_deallocate(thread);
}
