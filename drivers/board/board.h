/*
 * The board this kernel runs on, as data.
 *
 * One kernel serves every board. Which one it is, the loader says (/chosen/darwin-board); what that
 * board has and where, the repository's arch/arm64/boot/dts/NAME/board.dts and soc.dtsi say, and
 * tools/boards.py turns them into the table of board_table.h. A driver asks here instead of
 * carrying its own list of phones:
 *
 *	const struct hakios_board *board = hakios_board();
 *
 *	if (!hakios_board_has(HAKIOS_HAS_CPUFREQ_EPSS)) {
 *		return;                 // this board has no such thing (or is not known at all)
 *	}
 *	base = ml_io_map(board->cpufreq.epss, board->cpufreq.epss_domain_size);
 *
 * A board that is not in the table (a new port's first boots, a loader that names none) gets NULL and
 * no feature: nothing of a phone is touched on a machine that was not described. Adding a device is a
 * directory under arch/arm64/boot/dts/ (Documentation/porting.md), not a change to the drivers.
 *
 * Compiled by the host tests as well (workbench/), so nothing of the kernel's is included here.
 */
#ifndef _HAKIOS_BOARD_H
#define _HAKIOS_BOARD_H

#include <stdbool.h>
#include <stdint.h>

/*
 * What a board can have a driver started for. The names in board.dts's `features` are these in
 * lower case with dashes ("cpufreq-epss"); tools/boards.py reads this list, so a new one is added
 * here and nowhere else.
 */
enum {
	HAKIOS_HAS_CPUFREQ_EPSS = 1ull << 0,      /* CPU frequency through Qualcomm's EPSS (bsd/dev/board/cpufreq.c) */
	HAKIOS_HAS_DDR_RPMH     = 1ull << 1,      /* memory bandwidth votes through RPMh (board/ddr.c) */
	HAKIOS_HAS_BATTERY_UEFI = 1ull << 2,      /* the battery as the firmware reports it to the loader (board/battery.c) */
	HAKIOS_HAS_BUTTONS_PMIC = 1ull << 3,      /* power and volume keys on the PMIC, through the SPMI arbiter (board/buttons.c) */
	HAKIOS_HAS_ADSP         = 1ull << 4,      /* the audio DSP: sound, and the battery manager behind it (board/adsp.c) */
	HAKIOS_HAS_DISPLAY_SCAN = 1ull << 13,     /* a command-mode panel whose readout is followed on the DSI interface's
	                                         * counters, for frames without tearing (board/adreno.c, fb_scan) */
	HAKIOS_HAS_VIRTIO       = 1ull << 15,     /* an emulator's virtio devices on its MMIO transport: network, tablet
	                                         * and keyboard (board/virtio_net.c, board/virtio_input.c) */
	HAKIOS_HAS_GPU_A660     = 1ull << 14,     /* an Adreno of the A660 family behind a GMU; what differs from one to
	                                         * the next is the board's gpu { } (board/adreno.c, gpu=1) */
	HAKIOS_HAS_GPU_A730     = 1ull << 23,     /* an Adreno 730 (gen7) behind a GMU: the same driver, board data and
	                                         * steps, with gen7's own parts; steps 1 to 10 so far (board/adreno.c) */
	HAKIOS_HAS_DISPLAY_FLIP = 1ull << 24,     /* frames shown by pointing the display controller's pipes at one of two
	                                         * buffers in turn while the GPU draws into the other (an SM8450-layout
	                                         * DPU under the firmware's auto-refresh; iokit/MiniIOMobileFramebuffer.cpp,
	                                         * fb_flip) */
	HAKIOS_HAS_GPU_DCVS     = 1ull << 25,     /* the GPU's speed follows its load, by the GMU's busy counter, and is
	                                         * capped by the GPU's own sensors (adreno { } tsens): the board's gpu { }
	                                         * speeds and speed-bus (board/adreno.c, gpu_dcvs) */
	HAKIOS_HAS_GPU_IFPC     = 1ull << 26,     /* the GMU powers a kept A730's 3D core down between frames and up for the
	                                         * next, the command processor writing back what it lost (board/adreno.c,
	                                         * gpu_ifpc) */
	HAKIOS_HAS_GPU_SLUMBER  = 1ull << 27,     /* deeper idle collapse of a kept A730 after 1 s without work: GMU, SMMU
	                                         * and CX off, client allocations and fences kept (board/adreno.c,
	                                         * gpu_slumber) */
	HAKIOS_HAS_DISPLAY_POWER = 1ull << 28,    /* panel sleep/wake (DCS 0x28/0x10 and the Samsung AMB670YF08's
	                                         * on-sequence) and SM8450 MDSS/DSI hardware power-down while the panel
	                                         * sleeps (board/backlight.c, display_power_down) */
	HAKIOS_HAS_CPU_IDLE      = 1ull << 29,    /* idle cores power down (PSCI CPU_SUSPEND), the last one up taking the
	                                         * cluster's L3 and system cache with it; the processors of cpu-idle { }
	                                         * screen-off-cores off while the display is off (arch/arm64/kernel/
	                                         * psci_smp.c, cpu_idle, screen_off_cores) */
	HAKIOS_HAS_SOC_SLEEP     = 1ull << 30,    /* APSS RPMh sleep/wake TCS sets, ARC/MMCX/CX collapse, UFS idle/power-down
	                                         * and USB cable-out parking (drivers/board/soc_sleep.c, ufshc.c, usb_net.c) */
	HAKIOS_HAS_BCL_PMIC5     = 1ull << 40,    /* cores and the GPU held back while the battery is near its limit, by the
	                                         * PMICs' own monitors of its voltage and current, as the board's bcl { }
	                                         * says (board/bcl.c, bcl) */
	/*
	 * Drivers of one part, wired the way one phone has it (the pins, the bus, the chip): a board lists
	 * one only if it has that part wired that way. Asked for on any other board, the driver says so and
	 * does nothing, rather than write to another phone's pins.
	 */
	HAKIOS_HAS_TOUCH_GOODIX    = 1ull << 5,   /* Goodix GT9916 or FocalTech FT3680 on SPI, wired as touch { } says (board/goodix.c) */
	HAKIOS_HAS_TOUCH_FT3658U   = 1ull << 6,   /* FocalTech FT3658U on SPI, wired as touch { } says (board/fts.c) */
	HAKIOS_HAS_SPEAKER_AW88261 = 1ull << 7,   /* two Awinic AW88261 amplifiers on I2C (board/speaker.c, board/sound.c) */
	HAKIOS_HAS_HAPTIC_AW86927  = 1ull << 8,   /* an Awinic AW86927 vibration motor driver (board/haptic.c) */
	HAKIOS_HAS_HAPTIC_PM8350B  = 1ull << 33,  /* ... or the vibration motor on a PM8350B's haptics block, through the
	                                         * SPMI arbiter, as the board's haptic-pmic { } says (board/haptic.c,
	                                         * board/haptic_pmic.h); a board lists one of the two */
	HAKIOS_HAS_TORCH_PM8350C   = 1ull << 9,   /* the flash LED module of a PM8350C (board/torch.c) */
	HAKIOS_HAS_CAMERA_SM7325   = 1ull << 10,  /* cameras on an SM7325's camera blocks, powered by a PM8008, wired as
	                                         * the board's camera { } says (board/camera.c) */
	HAKIOS_HAS_WIFI_WCN6750    = 1ull << 11,  /* a WCN6750 radio on the SoC's own Wi-Fi DSP (board/wifi.c) */
	HAKIOS_HAS_WIFI_QCA6490    = 1ull << 31,  /* a QCA6490 (Linux: WCN6855) radio on the SM8450's first PCIe controller, its
	                                         * enable pins and supplies as the OnePlus 10 Pro has them (board/wifi_pci.c,
	                                         * board/pcie.c; MHI and ath11k's PCI path in kernel/lx) */
	HAKIOS_HAS_MIC_WCD938X     = 1ull << 12,  /* the microphones on a WCD938x codec, through the audio DSP (board/mic.c) */
	HAKIOS_HAS_BLUETOOTH_WCN_UART = 1ull << 17, /* Qualcomm Bluetooth over a GENI UART (board/bt_uart.c) */
	HAKIOS_HAS_MODEM_SM7325    = 1ull << 18,  /* an SM7325's modem, its packet engine and the SIM as this phone has them
	                                         * (board/mpss.c, board/ipa.c, board/nas.c, board/cell.c) */
	HAKIOS_HAS_IMU_LSM6DSO     = 1ull << 19,  /* an ST LSM6DSO accelerometer on I2C, wired and mounted as the board's
	                                         * imu { } says: the phone's orientation (board/imu.c) */
	HAKIOS_HAS_IMU_BMI160      = 1ull << 20,  /* ... or a Bosch BMI160 there instead: the same imu { }, the same driver; a
	                                         * board lists one of the two */
	HAKIOS_HAS_TOUCH_FT5X06    = 1ull << 21,  /* a FocalTech controller of the FT5x06 register family (FT5x06, FT5x46,
	                                         * FT6x36 ...) on I2C, wired as touch-i2c { } says (board/ft5x06.c) */
	HAKIOS_HAS_TOUCH_S3908     = 1ull << 22,  /* a Synaptics S3908 (TouchComm v1) on I2C, wired as touch-i2c { } says
	                                         * (board/s3908.c) */
	HAKIOS_HAS_CPUFREQ_SCMI    = 1ull << 16,  /* CPU performance queries via SCMI */
	HAKIOS_HAS_SPEAKER_TFA9874 = 1ull << 32,  /* two NXP TFA9874 amplifiers on I2C over AudioReach/GPR (board/tfa.c, board/sound.c) */
	HAKIOS_HAS_CAMERA_SM8450   = 1ull << 34,  /* cameras on an SM8450's camera blocks (Titan 680: CSIPHY, CSID, IFE and its
	                                           * CDM, the ICP's BPS and IPE for stills), their supplies RPMh's, wired as
	                                           * camera { } says (board/camera_sm8450.c, board/camera_icp.c) */
	HAKIOS_HAS_VIDEO_IRIS2     = 1ull << 35,  /* the video codec of an SM8450 (Iris2): HEVC still encoding for the camera
	                                           * (board/iris.c) */
	HAKIOS_HAS_BLUETOOTH_WCN6750 = 1ull << 36, /* a WCN6750's Bluetooth on serial engine 7 of the first QUP, BT_EN on pin 85,
	                                           * as redwood has it (board/bt_wcn6750.c, board/bt_host.c) */
	HAKIOS_HAS_MODEM_SM8450    = 1ull << 37,  /* an SM8450's modem, as the SoC file's modem { } places it: started, its
	                                           * file systems, the SIM, the GNSS receiver; no data path (board/mpss.c,
	                                           * board/nas.c, board/loc.c) */
	HAKIOS_HAS_BLUETOOTH_QCA6490 = 1ull << 38, /* a QCA6490's Bluetooth on QUP2 SE5's UART, BT_EN on pin 81, as negroni
	                                            * has it: the shared radio rails, the GENI UART, the controller's
	                                            * firmware and Darwin's side of it (board/bt_qca6490.c, board/bt_host.c) */
	HAKIOS_HAS_SENSORS_SLPI = 1ull << 39,      /* the sensor processor (SLPI): started, FastRPC registry served,
	                                            * SSC sensor hub over QRTR (board/slpi.c, board/fastrpc.c, board/ssc.c) */
};

/* how the panel's light is set (bsd/dev/board/backlight.c) */
enum {
	HAKIOS_BACKLIGHT_NONE = 0,
	HAKIOS_BACKLIGHT_DCS  = 1,              /* MIPI DCS 0x51 through the SoC's DSI controller */
	HAKIOS_BACKLIGHT_SOFT = 2,              /* the display driver darkens the picture */
};

/* how a camera sensor's supply is switched (board: sensor@N { } vana, vdig, vio) */
enum {
	HAKIOS_SUPPLY_NONE = 0,                 /* not switched: always on, or not there */
	HAKIOS_SUPPLY_LDO  = 1,                 /* "ldoN MVmV": a regulator of the sensors' PMIC (a PM8008's LDO1 to LDO7), at a set point */
	HAKIOS_SUPPLY_GPIO = 2,                 /* "gpioN MVmV USus": a fixed regulator that a pin of the SoC switches */
	HAKIOS_SUPPLY_RPMH = 3,                 /* "ldoi3 MVmV [hpm]": a regulator RPMh switches, by its name in the command database */
};

/* which motor moves a camera's lens (board: sensor@N { } focus-motor) */
enum {
	HAKIOS_FOCUS_NONE   = 0,
	HAKIOS_FOCUS_DW9800 = 1,                /* a Dongwoon DW9800 */
	HAKIOS_FOCUS_AK7377 = 2,                /* an AKM AK7377 (I2C address 0x18) */
};

#define HAKIOS_CPU_GROUPS       4               /* groups of cores with a clock of their own, at most */
#define HAKIOS_TSENS_MAX        8               /* TSENS controllers of a SoC, at most (SM8845 has seven) */
#define HAKIOS_BCL_MONITORS     2               /* the PMICs that watch the battery (bcl { }), at most */
#define HAKIOS_CAMERA_CLOCKS    8               /* MCLKs, and CSI receivers, of a SoC's camera, at most */

/* the layouts of the cores' frequency hardware (soc: cpufreq { block }; board/cpufreq_hw.h) */
enum {
	HAKIOS_CPUFREQ_EPSS = 0,                /* "epss" (the default): SM8350, SM7325, SC7280 and every chip after */
	HAKIOS_CPUFREQ_OSM  = 1,                /* "osm": the OSM's firmware of the SDM845 to the SM8250 */
};

/* where the GPU's clocks are in the global and the GPU's clock controllers (soc: adreno { clock-layout }) */
enum {
	HAKIOS_GPU_CLOCKS_SC7280 = 0,           /* "sc7280" (the default): gcc-sc7280.c, gpucc-sc7280.c (SM7325 too) */
	HAKIOS_GPU_CLOCKS_SM8450 = 1,           /* "sm8450": gcc-sm8450.c, gpucc-sm8450.c */
};

struct hakios_board {
	const char *name;                       /* /chosen/darwin-board */
	const char *description;
	const char *soc;
	uint64_t features;                      /* HAKIOS_HAS_* */
	const char *bootargs;                   /* board: boot { bootargs }, one line: what the board runs with (NULL: none) */

	/* the clocks the display block's registers need (soc: clocks { }) */
	struct {
		uint32_t gcc, gcc_disp_ahb_cbcr;
		uint32_t dispcc, dispcc_mdss_gdscr, dispcc_mdss_ahb_cbcr;
		uint32_t dispcc_mdss_pclk0_cbcr, dispcc_mdss_mdp_cbcr;  /* only looked at (display_probe=1); 0: not known */
	} clocks;

	/* the display controller (soc: display { }) */
	struct {
		uint32_t intf;                  /* the interface the panel hangs on (INTF_*): its timing and counters */
		uint32_t mdss;                  /* the display subsystem's registers (its "mdss_mdp" reg): display-flip */
		uint32_t vbif;                  /* the display VBIF (mdss_mdp's "vbif_phys" reg): display-power */
		uint32_t splash_size;           /* board: the firmware's display memory from the panel's on (cont_splash_region) */
		uint64_t splash_base;           /* board: loader { fb-base } (where cont_splash_region starts) */
		uint32_t flip_memory;           /* board: memory of the firmware's below 4 GB nobody else uses, for a third */
		uint32_t flip_memory_size;      /* fb_flip buffer (0: none) */
		uint32_t scanout_memory;        /* board: memory below 4 GB, outside the kernel's, for the window server's frames */
		uint32_t scanout_memory_size;   /* the display controller fetches itself (fb_scanout; 0: none) */
		/* the source pipe the firmware left scanning out its framebuffer (an SSPP: its SRC0_ADDR is where the frame
		 * is fetched from), the control path whose flush makes a new address take at the next refresh (CTL_FLUSH, the
		 * pipe's bit), and the length of the firmware's reservation the framebuffer begins (board: screen
		 * flip-region): room for frames shown by address. 0: not known, frames are written into the one buffer */
		uint32_t scanout_pipe, ctl0;
		uint32_t scanout_flush_bit;
		uint32_t flip_region;
	} display;

	/* the panel's light (board: backlight { }; soc: display { }) */
	struct {
		uint8_t type;                   /* HAKIOS_BACKLIGHT_* */
		uint8_t video_mode;             /* a video-mode panel: commands go between frames */
		uint8_t bytes;                  /* DCS 0x51 takes 1 or 2 bytes */
		uint8_t lsb_first;              /* (2 bytes) least significant first */
		uint32_t dsi;                   /* the DSI controller's registers */
		uint32_t raw_min, raw_max;      /* the panel's numbers for the lowest and highest brightness */
		uint32_t raw_restore;           /* what the panel is left at for the loader */
		/*
		 * The panel's own power, off while the display is (board: backlight { panel-reset, panel-enable,
		 * panel-supplies }; Android's dsi_panel_power_off/on): its reset pin (active low), the pin that lets its
		 * power on (-1: none), its supplies in the order they go on. No supplies: the panel only sleeps.
		 */
		int16_t panel_reset, panel_enable;
		struct {
			char rpmh[8];                   /* its name in the command database ("ldoc12"); "": none */
			uint16_t mv;
			uint8_t mode;                   /* 7 high power, 0xff left as it is */
		} panel_supplies[2];
	} backlight;

	/* the Adreno's blocks (soc: adreno { }); what differs from one phone to the next is gpu { } below */
	struct {
		uint32_t gpu, gmu, gpucc, cx_misc, rscc, smmu, pdc;
		uint32_t qfprom;                /* the fuses, where the speed and gaming bins are */
		uint32_t tsens;                 /* the TSENS controller with the GPU's two sensors; 0: not read */
		uint8_t tsens_sensors[2];       /* their numbers in it; both 0: 1 and 2 (the SC7280's) */
		uint32_t smmu_size;             /* the GPU's SMMU's extent; 0: 0x20000 */
		uint32_t interrupt;             /* completion IRQ as the GIC numbers it, or 0 */
		uint64_t zap_memory;            /* physical base of the reserved zap shader region */
		uint8_t clock_layout;           /* HAKIOS_GPU_CLOCKS_* */
	} adreno;

	/* the GPU (board: gpu { }) */
	struct {
		const char *model;              /* "Adreno 642" */
		const char *firmware;           /* the small image's directory with a660_gmu.bin, a660_sqe.fw, a660_zap.* */
		const char *alt_model;          /* what the parts with the speed bins alt_bins are sold as; NULL: none */
		uint32_t alt_bins[2];
		uint32_t chip_id, gmem_bytes;
		uint32_t primitive_fifo, hang_cycles, uche_cmdq_config, smmu_actlr;     /* register values; 0: left alone */
		uint32_t speed_fuse, gaming_fuse;       /* where in the fuses the speed and gaming bins are */
		uint32_t highest_bank_bit;
		uint32_t gcc_debug_gpucc;       /* the GPU clock controller's place in GCC's debug multiplexer */
		uint8_t zap_must_authenticate;  /* stop when TrustZone does not confirm the zap shader */
		uint8_t speed_count, default_speed;     /* how many of speeds_khz; the one to run at, counted from 1 */
		uint32_t speeds_khz[15], speed_levels[15];      /* the core clock's steps and their supply levels (GMU has 16 slots incl. off) */
		uint8_t speed_bus_count;        /* gpu-dcvs: how many of speed_bus (0, or one for each speed) */
		uint8_t speed_bus[15];          /* ... the GMU's bus vote that goes with each speed (its index in the table) */
		uint32_t acd_levels[15];        /* gpu-acd: qcom,acd-level of each speed; 0: none for it (all 0: no ACD) */
	} gpu;

	/* the PMICs' bus (soc: spmi { }): the blocks of the SPMI arbiter this system reads and writes through */
	struct {
		uint32_t core, cnfg, observer;
		uint32_t channel_map;           /* version 8: the table of channels; 0: versions 5 and 7 (in core) */
		uint32_t channels;              /* writes; 0: not given, and nothing here writes to a PMIC */
		uint32_t intr;                  /* per-EE accumulated IRQ status ("intr"); 0: not given */
		uint32_t ee;                    /* who this system is to the arbiter (the device tree's qcom,ee) */
		uint32_t bus;                   /* version 7: which of the arbiter's two buses (qcom,bus-id); cnfg is that bus's */
		uint16_t pdc_pin, pdc_intid;    /* optional: periph_irq through the PDC (pin, GIC INTID); 0: polled */
	} spmi;

	/* the USB controller the boot loader's UEFI drives (soc: usb { }), for usb_net=1 (board/usb_net.c). 0: none named */
	struct {
		uint32_t dwc3;                  /* the DWC3 core (snps,dwc3: its reg) */
		uint32_t interrupt;             /* its event interrupt as the GIC numbers it (the SPI's number + 32); 0: polled */
		uint32_t hsphy;                 /* the high-speed PHY (usb_phyguard=1); 0: no guard */
		uint32_t clkref;                /* the GCC register that enables the PHY's reference clock (usb_phyguard=1) */
	} usb;

	/* the first PCIe controller (soc: pcie { }), for a radio on PCIe (board/pcie.c, the board's wifi-qca6490). 0: none named */
	struct {
		uint32_t parf;                  /* the controller's PARF registers (the pcie node's reg "parf") */
		uint32_t phy;                   /* its PHY (the qcom,pcie-phy node's reg) */
		uint32_t dbi, config;           /* its DBI (reg "dm_core") and the window of its configuration space (reg "conf") */
		uint32_t bar;                   /* where the endpoint's first BAR is put in the memory window (aligned to its size) */
	} pcie;

	/* the GIC as the SoC file's platform { } names it, for its ITS (board/its.c). 0: not said */
	struct {
		uint64_t dist, redist, redist_size, redist_stride;
		uint64_t its;                   /* the ITS (the arm,gic-v3-its node's reg); 0: none, message-signalled interrupts polled */
	} gic;

	/* the SoC's own pins (soc: pins { }) */
	struct {
		uint32_t tlmm;                  /* where GPIO 0's registers are; GPIO n's are 0x1000 n further */
		uint32_t pdc;                   /* the power domain controller that wakes on pins (qcom,pdc); 0: not said */
		uint32_t pdc_spi_cfg;           /* its "apss-shared-spi-cfg": a bit an SPI, set for a level, clear for an edge; 0: none */
	} pins;

	/* the SMMU that stands between the SoC's devices and memory (soc: smmu { }); the GPU has its own (adreno { }) */
	struct {
		uint32_t apps;
		/* the streams parts' DMA comes in on: ID and mask (the device tree's iommus); 0, 0: not said */
		uint16_t audio_stream[2], wifi_stream[2], camera_stream[2];
	} smmu;

	/* the camera subsystem's blocks (soc: camera { }) */
	struct {
		uint32_t camcc;                 /* its clock controller */
		uint32_t ife, csid;             /* the image front end the sensors' data goes through, and its CSI decoder */
		uint32_t csiphy;                /* the first CSI receiver; the others follow, 0x2000 apart */
		/* where the clock controller has what the driver switches: offsets in camcc, as Linux's
		 * camcc-CODENAME.c has them (a GDSC's register, a PLL's first, an RCG's command register, a branch's) */
		uint32_t top_gdsc, pll0, pll2;
		/* how the PLLs are configured (camcc-CODENAME.c's cam_cc_pllN_config): PLL0's L, CAL_L, alpha, config
		 * (three words), user (three words); PLL2's L, config (three words), user. And which source of an
		 * RCG each output is: PLL0's even and odd ones, PLL2's early one (the parent maps' positions) */
		uint32_t pll0_config[9], pll2_config[5];
		uint8_t pll0_even_source, pll0_odd_source, pll2_source;
		uint8_t mclk_count, csiphy_count;
		uint32_t mclk_rcg[HAKIOS_CAMERA_CLOCKS], mclk_branch[HAKIOS_CAMERA_CLOCKS];
		uint32_t csiphy_branch[HAKIOS_CAMERA_CLOCKS], csiphy_timer_rcg[HAKIOS_CAMERA_CLOCKS],
		    csiphy_timer_branch[HAKIOS_CAMERA_CLOCKS];
		uint32_t slow_ahb_rcg, camnoc_axi_rcg, cphy_rx_rcg, ife_csid_rcg, ife_rcg;
		uint32_t cpas_ahb_branch, camnoc_axi_branch, ife_csid_branch, ife_cphy_rx_branch, ife_branch;
		/* ... and in the global clock controller (clocks { } gcc): the camera's bus and crystal clocks */
		uint32_t gcc_ahb_branch, gcc_xo_branch, gcc_hf_axi_branch, gcc_sf_axi_branch;
		/* (SM8450's Titan 680, for camera-sm8450; 0: not given) its CCI, CPAS, CAMNOC, CSID top (the CSIDs' routing),
		 * test pattern generator, real-time CDM, the ICP's LX7 and the QDSS memory the ICP's firmware traces to;
		 * IFE 0's GDSC (an offset in camcc), and the GIC interrupt of CSID 0 */
		uint32_t cci, cpas, camnoc, csid_top, tpg, cdm, icp, qdss;
		uint32_t ife_gdsc, csid_interrupt;
	} camera;

	/* the video codec's blocks (soc: video { }): its clock controller and its registers */
	struct {
		uint32_t videocc, iris;
	} video;

	/* the low-power audio subsystem's blocks the microphones' path goes through (soc: lpass { }) */
	struct {
		uint32_t tx_macro, va_macro;    /* the codec macros for capture */
		uint32_t tx_swr, tx_swr_hctl;   /* the SoundWire master of the capture side, and its hardware control register */
		uint32_t lpi, lpi_slew;         /* the subsystem's own pins, and their slew rates */
		uint8_t swr_tx_pin_count;
		uint8_t swr_tx_pins[4];         /* the TX SoundWire's pins among them: its clock, then its data lines */
		uint8_t swr_tx_slew[4];         /* ... each one's field (two bits) in the slew register */
		uint8_t dmic_pin_count;
		uint8_t dmic_pins[8];           /* each pair of digital microphones' clock and data pins, from the pair 0/1 on */
	} lpass;

	/* the way to the SoC's other processors (soc: ipc { }) */
	struct {
		uint32_t aoss;                  /* the always-on processor's mailbox (QMP) */
		uint32_t ipcc;                  /* the block the processors ring each other through */
		uint32_t smem, smem_size;       /* the memory they share, as the boot loader laid it out */
		uint32_t smem_lock;             /* the hardware lock that guards its allocations */
	} ipc;

	/* the modem (soc: modem { }, for modem-sm8450; modem-sm7325 keeps mpss.c's own values) */
	struct {
		uint32_t memory, memory_size;   /* the memory reserved for it (its image and what it uses beside) */
		uint32_t pas;                   /* TrustZone's number for its image */
		uint32_t rmtfs_buffer;          /* 2.5 MB below 4 GB, reserved and unused, for its files' transfers */
		uint8_t rmtfs_nav;              /* 1: the navigation side is let into that buffer as well */
	} modem;

#define HAKIOS_OPLUS_SENSOR_WORDS (1 + 12 * 93 + 8 * 21)
	/* the sensor processor (soc: slpi { }, feature "sensors-slpi") */
	struct {
		uint32_t memory, memory_size;   /* its reserved memory (slpi_region) */
		uint32_t pas;                   /* TrustZone's number for its image (12) */
		uint32_t pid;                   /* its processor number in SMEM (3) */
		uint32_t ipcc_client;           /* its IPCC client (4) */
		uint32_t smp2p_in, smp2p_out;   /* SMP2P items: theirs, ours (481, 430) */
		uint32_t crash_item;            /* SMEM crash reason item (424) */
		uint32_t fastrpc_stream;        /* apps SMMU stream for FastRPC (0x541) */
		uint32_t fastrpc_iova;          /* base of FastRPC IOVA pool (0x80000000) */
		const uint32_t *oplus_alsps;    /* optional SMEM 130, 12 physical and 8 algorithm records */
	} slpi;

	/* RPMh (soc: rpmh { }): the command database the firmware left, and this system's sequencer */
	struct {
		uint32_t cmd_db, cmd_db_size;
		uint32_t rsc, tcs_offset;       /* the application processor's "drv-2"; where its slot sets begin */
		uint32_t sleep_stats, cx_monitor; /* AOP sleep stats and CX vote monitor; 0: not given */
		uint32_t camcc_gdsc;            /* camera top GDSCR; 0: not checked before MMCX/CX collapse */
		uint32_t videocc_gdsc[2];       /* video MVS0C/MVS1C GDSCRs; 0: not checked before MMCX/CX collapse */
	} rpmh;

	/* the keys on the PMICs (board: buttons { }); a peripheral is slave << 8 | the high byte of its registers */
	struct {
		uint16_t pon;                   /* the power-on block: power, and volume down on its RESIN_N */
		uint16_t volume_up;             /* the GPIO volume up pulls low */
		const char *pon_name, *volume_up_name;  /* for the log: "GPIO6 of the PM8350" */
		bool resin_volume_up;           /* the other way round: RESIN_N is volume up, the GPIO volume down */
	} buttons;

	/* the PMIC's real-time clock (board: rtc { }); a peripheral as in buttons { }. 0: the board names none, nothing is read */
	struct {
		uint16_t peripheral;            /* its RTC_RW block: the seconds counter and its control register */
		const char *name;               /* for the log: "the PMK8350's RTC" */
	} rtc;

	/* reboot into the boot loader's fastboot (board: reboot { }): PMIC SDAM reboot-reason byte and optional IMEM cookie */
	struct {
		uint16_t sdam;                  /* SPMI slave << 8 | peripheral (PMK8350 sdam@7100: 0x071); 0: none */
		uint8_t offset;                 /* reason register offset in that SDAM (restart@48: 0x48; bits 7:1) */
		uint8_t bootloader;             /* value written to bits 7:1 for bootloader mode (default 2) */
		uint32_t imem;                  /* optional IMEM restart_reason physical address (SM8450: 0x146aa65c); 0: none */
		uint32_t imem_bootloader;       /* 32-bit cookie written there (default 0x77665500) */
	} reboot;

	/* the vibration motor's chip (board: haptic { }): which of the SoC's pins it is on, and this motor's calibration */
	struct {
		uint8_t sda, scl;               /* its I2C bus's two lines */
		uint8_t reset;                  /* high: the chip runs */
		uint8_t interrupt;              /* low when the chip has something to say (only looked at) */
		uint8_t f0_calibration;         /* what Android's driver found for this motor's resonance (its trim register) */
	} haptic;

	/*
	 * ... or the motor on a PMIC's haptics block (board: haptic-pmic { }), from Android's device tree (qcom,hv-haptics):
	 * where the block is, and Android's numbers for this motor.
	 */
	struct {
		uint16_t base;                  /* HAPTICS_CFG: SPMI slave << 8 | peripheral (0x3f0); PATTERN and HBOOST follow it */
		uint16_t sdam;                  /* the SDAM through which PBS is asked for the boost (nvmem hap_cfg_sdam: 0x09d) */
		uint16_t lra_period_us;         /* qcom,lra-period-us: the motor's resonance period */
		uint16_t vmax_mv;               /* qcom,vmax-mv: a vibration's (the constant effect's) VMAX */
		uint16_t effect_period_us;      /* effect 0's qcom,wf-pattern-period-us: a sample's period */
		uint16_t effect_vmax_mv;        /* effect 0's qcom,wf-vmax-mv: a tap's VMAX at full strength */
		uint16_t tap_pattern[8];        /* effect 0's qcom,wf-pattern-data: the eight samples' amplitudes (0..0x1ff) */
		uint8_t brake_pattern[8];       /* qcom,brake-pattern: a vibration's closed-loop brake, zeros after */
	} haptic_pmic;

	/*
	 * The motion sensor (board: imu { }): an ST LSM6DSO or a Bosch BMI160 (the board's feature says which) on two
	 * of the SoC's pins, and how the chip is turned on the board -- Darwin's axis i is the chip's axis axis[i] times
	 * sign[i] (board/sensor_axes_core.h).
	 */
	struct {
		uint8_t sda, scl;               /* its I2C bus's two lines */
		uint8_t interrupt;              /* its INT1 pin (only looked at: the driver polls) */
		uint8_t address;                /* its I2C address: 0x6a or 0x6b, by how an LSM6DSO's SA0 pin is strapped (a BMI160:
		                                 * 0x68 or 0x69, by its SDO pin) */
		uint8_t full_scale;             /* the accelerometer's range, in g: 2, 4, 8 or 16 */
		uint8_t axis[3];                /* each of Darwin's axes x, y, z is the chip's axis 0, 1 or 2 ... */
		int8_t sign[3];                 /* ... with this sign, +1 or -1 */
	} imu;

	/*
	 * The touch controller's wiring (board: touch { }): the serial engine it is on, that engine's clocks in
	 * the clock controller, its pins and its supplies. One driver for a controller, any wiring.
	 */
	struct {
		uint32_t serial_engine;         /* the SPI engine's registers */
		uint32_t m_ahb_clock, s_ahb_clock, se_clock;    /* offsets in the clock controller: the wrapper's two bus clocks, the engine's own
		                                 * (its rate generator's registers follow it) */
		uint32_t vote_register;         /* the clock controller's register the application processor votes in, as an offset */
		uint8_t vote[5];                /* its bits for: core 2x, core, the two bus clocks, the engine */
		uint8_t data_in, data_out, clock, chip_select;  /* the bus's four pins of the SoC */
		uint8_t interrupt, reset;       /* low: the chip has a report; low: in reset */
		int16_t analog_enable;          /* a pin that switches the chip's analog supply on, -1: none */
		int16_t vendor_pin[2];          /* two straps that say which maker's controller is fitted, -1: none */
		const char *io_supply, *analog_supply;  /* regulators by their names in RPMh's command database; NULL: none */
		uint32_t max_x, max_y;          /* the largest coordinates the controller reports; 0: not said */
	} touch;

	/*
	 * A touch controller on I2C (board: touch-i2c { }): two of the SoC's pins for its bus, driven by hand, its
	 * address there, its interrupt and reset, its supplies and what its reports can say. For the feature
	 * "touch-ft5x06" (board/ft5x06.c) and "touch-s3908" (board/s3908.c).
	 */
	struct {
		uint8_t sda, scl;               /* its I2C bus's two lines */
		uint8_t interrupt, reset;       /* low: the chip has a report; low: in reset */
		uint8_t address;                /* its 7-bit I2C address (the family's is 0x38) */
		uint8_t contacts;               /* how many fingers the chip reports at most: 1 to 10 */
		int16_t analog_enable;          /* a pin that switches the chip's analog supply on (high), -1: none */
		const char *io_supply, *analog_supply;  /* regulators by their names in RPMh's command database; NULL: not
		                                 * this driver's to switch (always on, or switched by the pin above) */
		uint16_t analog_mv;             /* what the analog supply is asked for, in millivolts; 0 without one */
		uint32_t max_x, max_y;          /* the largest coordinates the controller reports */
		/* optional, for "touch-s3908": the interrupt line through the PDC (its pin there, the GIC's SPI it raises) */
		uint16_t pdc_pin, pdc_intid;    /* 0: polled */
		/* optional, for "touch-s3908": the bus's own serial engine, fed by the QUP's GPI DMA */
		uint32_t serial_engine;         /* the engine's registers; 0: none, the bus by hand only */
		uint32_t gpii;                  /* the GPI's channel group bound to that engine (its registers) */
		uint16_t gpi_stream, qup_stream;        /* the SMMU streams of the GPI (rings) and of the QUP (the bytes) */
		uint8_t se_index, se_function;  /* the engine's number in its QUP; the pins' function that is the engine's */
		uint32_t clocks[3];             /* GCC offsets: the wrapper's two bus clocks, the engine's own (its RCG 8 on) */
		uint32_t vote_register;         /* the GCC's register the application processor votes in */
		uint8_t votes[5];               /* its bits: the two bus clocks, core, core 2x, the engine */
		const char *bus_votes[3];       /* the BCMs on the QUP's way to memory, by their names in the command database */
	} touch_i2c;

	/* Bluetooth H4 wiring (board: bluetooth { }); GCC offsets are explicit, including the RCG. */
	struct {
		uint32_t serial_engine, wrapper;
		uint32_t clocks[3], clock_source, vote_register;
		uint8_t votes[5], uart_pins[4], uart_function, sw_ctrl;
		uint16_t enable_ppid;
		/* (bluetooth-qca6490: board/bt_qca6490.c) the SoC's own control pins; -1: not given (the old WCN UART wiring
		 * above switches the controller through enable_ppid instead) */
		int16_t enable_gpio, xo_clk, wake_pin;
		/* the UART's GIC INTID; the RX pin's PDC pin and its GIC INTID; 0: not given */
		uint16_t interrupt, wake_pdc, wake_intid;
		uint8_t supply_count;
		const char *supplies[8], *rf_clock;
		uint16_t supply_mv[8];
		/* RPMh BCMs on the QUP's way to memory, by their command database names (at most three) */
		uint8_t bus_vote_count;
		const char *bus_votes[3];
		/* the controller's firmware in the small image: its directory (NULL: "fw"), its patch and its configuration
		 * (NULL: none, the controller runs its ROM) */
		const char *firmware, *rampatch, *nvm, *nvm_prefix;
	} bluetooth;

	/* a WCN6750's Bluetooth wired as redwood's (board: bt-wcn6750 { }, feature "bluetooth-wcn6750"): its UART's serial
	 * engine and that engine's QUP wrapper */
	struct {
		uint32_t serial_engine, wrapper;
	} bt_wcn6750;

	/* the speaker's two amplifiers (board: speaker { }): the I2C bus they share and what tells them apart */
	struct {
		uint8_t sda, scl;               /* the bus's two lines, pins of the SoC */
		uint8_t address[2];             /* each one's I2C address; the first plays the sound's slot 0 */
		uint8_t interrupt[2];           /* each one's interrupt pin (only looked at; speaker-aw88261) */
		uint8_t reset[2];               /* each one's active-high reset pin (speaker-tfa9874) */
		uint8_t has_resets;             /* 1 when resets = <...>; was given */
		uint8_t sound_pin[4];           /* the sound's own pins: bit clock, frame sync, data in, data out */
		uint8_t sound_function;         /* which of those pins' functions is the sound's (the SoC's first MI2S: 1) */
		uint8_t tdm;                    /* which of the SoC's TDM interfaces they are on: 0 the primary ... 4 the quinary */
	} speaker;

	/*
	 * The one partition of the phone's storage a write may reach, the port's own (board: storage { }):
	 * where it begins on the first logical unit, how many blocks of 4096 it has, and the first of them
	 * a write may reach. blocks 0: the board names none, and nothing is ever written. (The loader has
	 * the same from the same file, and the partition's GUIDs besides.)
	 */
	struct {
		uint64_t first_lba, blocks, write_first;
	} storage;

	/* the flashlight's part on the PMIC (board: torch { }); a peripheral as in buttons { } */
	struct {
		uint16_t flash;                 /* the flash LED module */
		uint16_t temp_alarm;            /* that PMIC's temperature alarm, which the driver watches while the light is on */
		uint8_t channels;               /* the rear LED's channels of the module, a mask (0: channel 0 alone) */
		uint16_t ires_ua;               /* their torch current resolution, 5000 or 12500 (0: 12500) */
		uint16_t torch_ma;              /* Android's flashlight current per channel (0: 125) */
		uint16_t flash_ma;              /* Android's photo flash current per channel, at most torch_ma (0: torch_ma) */
	} torch;

	/* the audio DSP (board: adsp { }) */
	struct {
		const char *firmware;           /* the root's directory with the DSP's image (adsp.mdt and its parts) */
		uint32_t memory;                /* where its reserved memory is */
		uint32_t memory_size;           /* how much of it the image may take */
		uint32_t charge_counter_divisor;        /* the battery manager's charge counter, in this many parts of a uAh */
		bool gpr;                       /* the audio services speak AudioReach's GPR (on adsp_apps), not APR */
		uint32_t interrupt;             /* the doorbells' IPCC line (GIC number, level); 0: the link looks every ms */
		bool battery_linux_numbers;     /* the battery properties numbered as Linux's qcom_battmgr (12 TEMP ...) */
		bool current_positive_discharging;      /* the gauge's current is positive while the battery gives charge */
		uint32_t pack_uah;              /* the gauge's charges are not in uAh: the charge from the percentage of this */
		bool oplus_charger;             /* OPLUS's charger firmware: the port set to sink only, the input limit raised */
	} adsp;

	/* the microphones' codec (board: mic { }) */
	struct {
		uint8_t wired;                  /* the board gives the section */
		uint8_t codec_reset;            /* the SoC's pin the codec's reset is on */
		uint8_t dmic_count;             /* digital microphones on the LPASS's own pins; 0: the codec's ADC1 */
		uint8_t dmics[2];               /* ... their numbers (DMIC0..7), in their channels' order */
		uint8_t dmic_bias[2];           /* ... the codec's mic bias (1..4) that powers each */
		uint16_t bias_mv[4];            /* the mic biases' voltages (qcom,cdc-micbias1..4-mv); 0: 2750 mV each */
		uint8_t supply_count;
		const char *supplies[4];        /* the codec's supplies on RPMh (cdc-vdd-*-supply), by command database name */
		uint16_t supply_mv[4];          /* ... each one's voltage */
	} mic;

	/* the Wi-Fi radio (board: wifi { }), for the driver's layer under it (board/lx.c) */
	struct {
		uint32_t radio_model;           /* which radio: 0 a WCN6750 on the SoC's own bus, 1 a WCN6855/QCA6490 on PCIe */
		uint32_t early_pool_mb;         /* memory in one piece kept for the radio's driver from early on; 0: none */
		uint32_t dsp_memory, dsp_memory_size;   /* the Wi-Fi DSP's reserved memory, for a radio on the SoC's own DSP */
		int16_t pin[3];                 /* the radio's enable, Bluetooth's reset and its sw-ctrl; -1: not said */
		char supply[3][8];              /* RPMh's names of the radio's vdd-cx-mx, 1.8 V and 1.3 V; "": not said */
		const char *board_data, *regdb; /* the radio's board data and regulatory database, in fw-wifi/ */
	} wifi;

	/* the cameras as the phone has them wired (board: camera { } and its sensor@N { }) */
	struct {
		uint8_t pmic_sda, pmic_scl;     /* the I2C bus of the PMIC whose regulators feed the sensors (a PM8008) */
		uint16_t pmic_reset;            /* the PMIC GPIO its reset is on: SPMI slave << 8 | the peripheral's high byte */
		uint8_t sensor_count;           /* 0: the board says nothing of its cameras */
		uint8_t test_sensor;            /* which the driver works on by itself (cam=1..4) */
		uint8_t darwin_sensor, darwin_front;  /* Darwin's back camera (cam=5) and its front one (0xff: none) */
		uint32_t icp_memory, icp_memory_size;   /* (camera-sm8450) the carveout the ICP's firmware is loaded into; 0: none */
		struct hakios_camera_sensor {
			const char *name;               /* "macro", "wide", ...: what cam_sensor= picks it by */
			const char *chip;               /* one of the camera driver's chips */
			uint8_t cci, cci_master;        /* the CCI the sensor is on and which of its two masters ... */
			uint8_t sda, scl;               /* ... and that master's pins */
			uint8_t reset;                  /* the sensor's reset pin */
			uint8_t mclk, mclk_pin;         /* which of camcc's MCLKs it runs on, and that clock's pin */
			uint8_t csiphy;                 /* the CSI receiver its lanes go to */
			uint8_t focus_motor;            /* HAKIOS_FOCUS_*: what moves its lens */
			uint8_t upside_down;            /* 1: its pictures are turned half round from the way Darwin has that camera's */
			char focus_supply[8];           /* the motor's supply, by its RPMh name, when it has to be switched on; "": none */
			uint16_t focus_mv;              /* ... and its voltage */
			struct hakios_camera_supply {
				uint8_t kind;           /* HAKIOS_SUPPLY_NONE, _LDO (one of the PMIC's), _GPIO (a pin switches it), _RPMH */
				uint8_t ldo;            /* _LDO: which; _RPMH: the regulator's mode (7 high power), 0xff: left as it is */
				uint16_t mv;            /* the set point (for _GPIO: what the switched regulator gives) */
				uint16_t gpio, ramp_us; /* _GPIO: the pin, active high, and how long the regulator takes */
				char rpmh[8];           /* _RPMH: its name in the command database ("ldoi3") */
			} vana, vdig, vio, vaux;        /* vaux: a further one the module's power-up switches with the others */
		} sensors[4];
	} cameras;

	/* the video codec as the phone has it (board: video { }, for video-iris2) */
	struct {
		const char *firmware;           /* its firmware, in fw/ of the small image */
		uint32_t memory, memory_size;   /* the carveout it is loaded into */
	} video_codec;

	/* CPU frequency (soc: cpufreq { }) */
	struct {
		uint32_t epss, epss_domain_size;        /* the first group's block of registers, and its size: the step to the
		                                         * next group's as well, unless domains says otherwise */
		uint32_t domains[HAKIOS_CPU_GROUPS];    /* each group's block, where they are not one step apart; 0: by the step */
		uint8_t domain_cores[HAKIOS_CPU_GROUPS]; /* how many cores each group has, in the cores' order; 0: no more */
		uint16_t domain_per_mhz[HAKIOS_CPU_GROUPS]; /* what a core of each group does in a MHz, against the others' (the live
		                                         * tree's capacity-dmips-mhz); 0: not given, all alike (board/app_load.c) */
		bool performance_monitors;              /* the firmware lets the kernel use the cores' performance monitors (PMUv3) */
		uint8_t block;                          /* the registers' layout: HAKIOS_CPUFREQ_* (board/cpufreq_hw.h) */
		uint32_t l3, l3_vote;                   /* the L3 cache's clock block (its table at +0x100) and the register its
		                                         * row is asked at; 0: not named */
	} cpufreq;

	/* an emulator's virtio devices on its MMIO transports (soc: virtio { }) */
	struct {
		uint32_t mmio;                  /* the first transport; the others follow, 0x200 bytes apart */
		uint32_t transports;
	} virtio;

	/* CPU performance mailbox (soc: scmi-perf { }). */
	struct {
		uint32_t shmem, mailbox, doorbell;
	} scmi_perf;

	/* temperature (soc: thermal { }; board: thermal { }) */
	struct {
		uint32_t tsens[HAKIOS_TSENS_MAX];       /* the TSENS controllers' readings, 0: none */
		uint32_t floor_mhz[HAKIOS_CPU_GROUPS];  /* the slowest each group of cores is held back to */
	} thermal;

	/*
	 * the battery's current limiter (board: bcl { }): the PMICs' monitors, SPMI slave << 8 | peripheral, the first the one
	 * that sees the battery's current; and what each of the three levels holds back (board/bcl.c)
	 */
	struct {
		uint16_t monitors[HAKIOS_BCL_MONITORS]; /* 0: none */
		uint32_t current_ma[2];         /* the current at which levels 0 and 1 trip */
		uint32_t pause_cores[3];        /* the cores not to be used, a bit each by the chip's numbers */
		uint8_t gpu_down[3];            /* how many speeds below its fastest the GPU stays */
	} bcl;

	/*
	 * the cores' idle states (soc: cpu-idle { }; board: cpu-idle { }): PSCI CPU_SUSPEND parameters, as the device tree's
	 * idle-states have them, and the least time in each worth its way down and back (arch/arm64/kernel/psci_smp.c)
	 */
	struct {
		uint32_t core;                  /* a core's power-down (0: the cores only wait in WFI) */
		uint32_t core_us[2];            /* its least residency on the small cores, on the others */
		uint32_t l3[2], llcc[2];        /* the cluster's states, parameter and least residency (0: none) */
		uint32_t screen_off_cores;      /* board: the processors switched off while the display is off */
		uint32_t soc_cores;             /* soc: platform { cores }: fewer in the kernel, one is the loader's (no cluster state) */
	} cpu_idle;
};

/* The board this kernel runs on; NULL when the loader named none, or one the table has not got. */
const struct hakios_board *hakios_board(void);

/* Has this board the feature (one HAKIOS_HAS_*)? Never, on a board that is not known. */
bool hakios_board_has(uint64_t feature);

/* The board's own boot arguments (boot { bootargs }): PE_parse_boot_argn's fallback for an argument the command line
 * does not name (pexpert/gen/bootargs.c); NULL before the device tree is there or on a board not known. */
const char *hakios_board_bootargs(void);

/* LINE (the command line, of SIZE bytes) with the board's arguments it does not name added at its end, for the sysctl
 * kern.bootargs: what the kernel takes as given is what user space reads. */
void hakios_board_bootargs_complete(char *line, size_t size);

/* display-flip's data (MDSS, the panel's interface, the firmware's display memory); false without the feature */
bool hakios_display_flip_data(uint64_t *mdss, uint64_t *intf, uint64_t *splash_size);
bool hakios_display_flip_memory(uint64_t *base, uint64_t *size);
bool hakios_display_scanout_memory(uint64_t *base, uint64_t *size);

/*
 * The groups of cores with a clock of their own (soc: cpufreq { } domain_cores): how many there are, and
 * which one a core is in, by its number among the cores (0 up; -1 when the board does not say).
 */
unsigned hakios_board_cpu_groups(void);
int hakios_board_cpu_group_of(unsigned core);

/* The table itself (board_table.h), for who wants to list it. */
extern const struct hakios_board hakios_boards[];
extern const unsigned hakios_board_count;
extern const char *const hakios_feature_names[];        /* by bit: "cpufreq-epss", ... */
extern const unsigned hakios_feature_count;

/* Says in the log which board this is and what it has; called once while the system starts. */
void hakios_board_init(void);

#endif /* _HAKIOS_BOARD_H */
