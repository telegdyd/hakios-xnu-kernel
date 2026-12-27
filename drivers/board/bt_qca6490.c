/*
 * Bluetooth: the QCA6490's Bluetooth on the SM8450's QUP2 SE5 GENI UART, powered through the shared radio module,
 * given the phone's firmware and handed to Darwin's bluetoothd (board/bt_host.c carries the packets), with in-band
 * sleep (IBS), interrupt-driven RX/TX, a PDC wake path and runtime power/reset callbacks.
 *
 * Hardware (the phone's Android device tree, FACTS.md R1/R2/R7, iOSPlus10 patches 0330-0338):
 *   the UART        QUP2 serial engine 5 (qupv3_se20_4uart, hsuart0) at 0x00894000 (registers 0x4000 long), its
 *                   wrapper qupv3_2 at 0x008c0000 (0x2000); GIC SPI 0x24b = INTID 619; the RX line GPIO 79 is also
 *                   the wake line (PDC pin 74 -> GIC INTID 586); pins CTS 76, RTS 77, TX 78, RX 79, function qup20
 *                   (selector 1), 2 mA: active pulls none, down, up, none; the sleep state muxes RX back to a GPIO
 *   the clocks      GCC APCS vote word 0x62010 (bits core 0, s_ahb 1, m_ahb 2, core_2x 3, s5 9), the QUP2 wrapper's
 *                   M_AHB/S_AHB CBCRs at 0x2e004/0x2e008, SE5's CBCR and RCG at 0x2e610/0x2e618 (the RCG is DFS
 *                   capable), and wrap2 core/core_2x CBCRs at 0x33280/0x3328c; RPMh BCM "QUP2" (the qup-core path
 *                   qup2_core_master -> qup2_core_slave, keepalive, vote_scale 1, buswidth 4, one channel) voted
 *                   5000 kB/s before the engine is touched
 *   the radio       BT_EN GPIO 81, SW_CTRL GPIO 82, XO_CLK GPIO 204 and the four shared RPMh rails: board/radio.c,
 *                   through hakios_radio_up/down(HAKIOS_RADIO_BT); this driver never drives BT_EN or the XO clock
 *   the firmware    the small image's fw/ (board: bluetooth { }): hpbtfw%02x.tlv, the TLV patch, and hpnv%02x[g]
 *                   .bXX / .bin, the NVM chosen by the controller's board ID and GF family; the NVM is made fit
 *                   (board/bt_qca6490_qca.h): address tag 2, UART speed in tag 17, in-band sleep in tags 17/27, and
 *                   the Wi-Fi 5 GHz coexistence bit in tag 161
 *
 * The protocol (Linux drivers/bluetooth/hci_qca.c and btqca.c, and the negroni reference sources 0330-0338):
 *   ROM at 115200: HCI_Reset (may not answer), EDL_PATCH_GETVER (0xfc00/0x19), speed change 0xfc48 with QCA baud
 *   code 0x0e (3.0 Mbaud; the SM8450's S5 clock has a level for it, not for 3.2), then the rampatch in 243-byte
 *   0xfc00/0x1e segments (download mode 3: only the last is acknowledged), board ID (0xfc00/0x23), the NVM (every
 *   segment acknowledged), logging off (0xfc17/0x14 0), HCI_Reset, firmware build label (0xfc00/0x20),
 *   HCI_Read_BD_ADDR, EDL write BD address (0xfc14, the /chosen address in display order), HCI_Read_BD_ADDR again
 *   in reverse. The address comes only from /chosen/mac-address-bluetooth0; a missing or invalid one stops the
 *   bring-up rather than leaving the controller on the NVM's placeholder. No address byte or NVM tag 2 value is
 *   ever logged.
 *
 * In-band sleep (IBS): the NVM enables it (tag 17 byte 0 bit 7, tag 27 bit 0). The controller's SLEEP_IND (0xfe)
 * and WAKE_IND (0xfd) are consumed at H4 packet boundaries and answered (WAKE_ACK 0xfc); after 2000 ms without
 * host TX the host sends SLEEP_IND and, once both directions are asleep, the GCC vote bits THIS driver added are
 * cleared. Clocks are gated only when the PDC wake path is armed and verified (otherwise the controller's wake
 * byte could never be received). Meanwhile RTS is held at "ready", or the controller could not send that byte: it waited
 * awake for as long as it had something to say, SW_CTRL high the whole time (2026-12-27). The byte is taken by a falling
 * edge, as Android's and Linux's UART drivers do: it pulls the line low for a third of a microsecond at a time. A
 * controller WAKE_IND through the PDC unmasks the wake interrupt, restores the UART clock, pin and RX command, and
 * sends WAKE_ACK. A host packet wakes the controller with WAKE_IND (three
 * 100 ms tries) and WAKE_ACK before it goes out. The controller is still on: IBS sleep is not power-off.
 *
 * Interrupts: the UART's GIC SPI is attached and masked; the driver unmasks it only while its thread waits (the
 * handler masks it and wakes the thread). TX waits for command completion on the same interrupt after bring-up,
 * polling otherwise. The wake SPI is unmasked only while IBS sleep has the clocks gated.
 *
 * Boot arguments:
 *   bt=N        -1 reads and logs only; 0 leaves Bluetooth off; 1 powers up, identifies the controller and powers
 *               it down (kern.hakios.bt_state 3); 2 (the default) brings it up and hands it to Darwin
 *   bt_baud=N   115200 or 3000000 (the default); anything else is refused
 *   bt_fw=0     do not send the rampatch/NVM; hand over the ROM (no IBS)
 *   bt_nvm=NAME the NVM file to send instead of the one the controller's board ID selects (a plain file name)
 *   bt_to=MS    every wait, 50 to 30000 ms (default 2000)
 *   bt_noflow=1 ignore the CTS line (the version request also tries once without it on no answer)
 *
 * Runtime (/dev/btpoweroff, /dev/btreset, /dev/btwake through board/bt_host.c): power_off lowers only the BT half
 * of the shared radio (hakios_radio_down(HAKIOS_RADIO_BT)) and keeps the mappings and the Darwin-facing service;
 * power_on brings the UART back to 115200 and reruns the whole ROM/baud/patch/NVM/address sequence with the same
 * /chosen address; reset is power_off followed by power_on.
 *
 * System sleep (psci_idle.c): hakios_bt_qca6490_soc_suspend() asks the controller to sleep, waits briefly for its
 * SLEEP_IND, and arms the PDC wake pin and gates the clocks when safe; hakios_bt_qca6490_soc_resume() restores
 * the UART and acknowledges a controller wake. Both run in thread context and may sleep.
 * Loader/panic handoff (loader_return.c): hakios_bt_qca6490_quiesce() stops the UART without locks or sleeps,
 * restores the pins/clocks and calls hakios_radio_panic_quiesce().
 *
 * Exports: hakios_bt_qca6490_init() (called by board/drivers.c), hakios_bt_qca6490_quiesce() (loader_return.c),
 * hakios_bt_qca6490_soc_suspend() and hakios_bt_qca6490_soc_resume() (psci_idle.c).
 *
 * Register layouts: Linux drivers/tty/serial/qcom_geni_serial.c, drivers/soc/qcom/qcom-geni-se.c and
 * drivers/pinctrl/qcom/pinctrl-msm.c. The reference sources are iOSPlus10's negroni_bt*.c (patches 0330-0338)
 * and FACTS.md (R1, R2, R4, R7) for this phone.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/bt.h>
#include <sys/board/input.h>
#include <sys/board/radio.h>

#define HAKIOS_MMIO_SYNC        /* (each write reaches the device before the next line runs) */
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"
#include "cmd_db.h"
#include "rpmh.h"
#include "qcom_icc.h"

/* (board/soc_sleep.c) the RPMh votes shared by the drivers: active, wake and sleep sets */
extern bool hakios_rpmh_bw(enum hakios_rpmh_client client, const char *bcm, uint32_t vote_a, uint32_t vote_b)
    __attribute__((weak));
#include "bt_hci.h"
#include "bt_qca6490_qca.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_detach(uint32_t intid);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern void hakios_sleep_wake_source(uint32_t intid) __attribute__((weak));   /* psci_idle.c */
extern void gic_v3_spi_clear_pending(uint32_t intid);                           /* gic_v3_irq.c */
extern uint32_t gic_v3_spi_bits(uint32_t intid);
extern uint64_t gic_v3_spi_count(uint32_t intid);
/* (bt_wcn6750.c defines it; include/board/bt.h declares it too) */
extern int hakios_bt_state;

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

/* ---- where things are ---------------------------------------------------------------------------------------- */

#define SE_SIZE                 0x4000UL
#define QUP_SIZE                0x2000UL
#define TLMM_MAP_SIZE           0x100000UL
#define RSC_SIZE                0x10000UL
#define PDC_SIZE                0x2000UL
#define PDC_SPI_CFG_SIZE        0x64UL          /* a bit an SPI: set for a level, clear for an edge */
#define GCC_QUP_WIN             0x2c000UL
#define GCC_QUP_WIN_SIZE        0x8000UL          /* 0x2c000..0x33fff: wrap2 branches, SE5 CBCR/RCG, core/core_2x */
#define GCC_VOTE_WIN            0x60000UL
#define GCC_VOTE_WIN_SIZE       0x4000UL          /* 0x60000..0x63fff: the APCS vote word */
#define GCC_CORE_CBCR           0x33280UL         /* wrap2 core branch (gcc-sm8450.c; in the QUP2 window) */
#define GCC_CORE2X_CBCR         0x3328cUL         /* wrap2 core_2x branch */
#define PDC_VERSION             0x1000
#define PDC_V3_2                0x30200u
#define PDC_EDGE_FALLING        2u
#define PDC_BANK(pin)           (0x10u + 4u * ((pin) / 32u))
#define PDC_BIT(pin)            (1u << ((pin) % 32u))
#define PDC_CFG(pin)            (0x110u + 4u * (pin))

/* the serial engine (qcom_geni_serial.c, qcom-geni-se.c) */
#define GENI_FORCE_DEFAULT      0x020
#define GENI_OUTPUT_CTRL        0x024
#define GENI_CGC_CTRL           0x028
#define SE_GENI_STATUS          0x040
#define GENI_SER_M_CLK_CFG      0x048
#define GENI_SER_S_CLK_CFG      0x04c
#define GENI_CLK_CTRL_RO        0x060
#define GENI_IF_DISABLE_RO      0x064
#define GENI_FW_REVISION_RO     0x068
#define GENI_FW_S_REVISION_RO   0x06c
#define SE_GENI_CLK_SEL         0x07c
#define SE_UART_LOOPBACK_CFG    0x22c
#define SE_GENI_BYTE_GRAN       0x254
#define SE_GENI_DMA_MODE_EN     0x258
#define SE_UART_TX_TRANS_CFG    0x25c           /* bit 1: CTS ignored */
#define SE_GENI_TX_PACKING_CFG0 0x260
#define SE_GENI_TX_PACKING_CFG1 0x264
#define SE_UART_TX_WORD_LEN     0x268
#define SE_UART_TX_STOP_BIT_LEN 0x26c
#define SE_UART_TX_TRANS_LEN    0x270
#define SE_UART_RX_TRANS_CFG    0x280
#define SE_GENI_RX_PACKING_CFG0 0x284
#define SE_GENI_RX_PACKING_CFG1 0x288
#define SE_UART_RX_WORD_LEN     0x28c
#define SE_UART_RX_STALE_CNT    0x294
#define SE_UART_TX_PARITY_CFG   0x2a4
#define SE_UART_RX_PARITY_CFG   0x2a8
#define SE_UART_MANUAL_RFR      0x2ac
#define SE_GENI_M_CMD0          0x600
#define SE_GENI_M_CMD_CTRL      0x604           /* bit 2 cancel, bit 1 abort */
#define SE_GENI_M_IRQ_STATUS    0x610
#define SE_GENI_M_IRQ_EN        0x614
#define SE_GENI_M_IRQ_CLEAR     0x618
#define SE_GENI_S_CMD0          0x630
#define SE_GENI_S_CMD_CTRL      0x634
#define SE_GENI_S_IRQ_STATUS    0x640
#define SE_GENI_S_IRQ_EN        0x644
#define SE_GENI_S_IRQ_CLEAR     0x648
#define SE_GENI_TX_FIFO         0x700
#define SE_GENI_RX_FIFO         0x780
#define SE_GENI_TX_FIFO_STATUS  0x800           /* [27:0] words in it */
#define SE_GENI_RX_FIFO_STATUS  0x804           /* [24:0] words; bit 31 last word partial, [30:28] its bytes */
#define SE_GENI_TX_WATERMARK    0x80c
#define SE_GENI_RX_WATERMARK    0x810
#define SE_GENI_RX_RFR_WATERMARK 0x814
#define SE_DMA_TX_IRQ_CLR       0xc44
#define SE_DMA_RX_IRQ_CLR       0xd44
#define SE_GSI_EVENT_EN         0xe18
#define SE_IRQ_EN               0xe1c
#define SE_HW_PARAM_0           0xe24           /* TX FIFO: [21:16] depth in words, [29:24] width in bits */
#define SE_HW_PARAM_1           0xe28           /* RX FIFO, the same */
#define SE_DMA_GENERAL_CFG      0xe30
#define QUP_HW_VER              0x004           /* of the wrapper */

#define UART_START              (1u << 27)      /* UART_START_TX in M_CMD0, UART_START_READ in S_CMD0 */
#define M_CMD_DONE              (1u << 0)
#define M_CMD_CANCEL            (1u << 4)
#define M_CMD_ABORT             (1u << 5)
#define S_CMD_CANCEL            (1u << 4)
#define S_CMD_ABORT             (1u << 5)
#define CMD_CTRL_ABORT          (1u << 1)
#define CMD_CTRL_CANCEL         (1u << 2)
#define S_GENI_CMD_ACTIVE       (1u << 12)
#define GENI_ERRORS             0x3300002eu     /* command failure, overrun, illegal command, abort */
#define UART_RX_WM              2               /* words in the RX FIFO that interrupt */
#define UART_CTS_MASK           2u
#define SE_MANUAL_RFR_EN        (1u << 31)
#define SE_RFR_NOT_READY        (1u << 1)
#define SE_RFR_READY            (1u << 0)
#define M_IRQ_EN_BITS           (0x7fc0007fu & ~(1u << 30))
#define S_IRQ_EN_BITS           0x7fc0007fu

/* the clocks (gcc-sm8450.c / gcc-waipio.c) */
#define CBCR_OFF                (1u << 31)
#define CBCR_HW_CTL             (1u << 1)
#define RCG_CMD_UPDATE          (1u << 0)
#define RCG_CFG                 0x04
#define RCG_M                   0x08
#define RCG_N                   0x0c
#define RCG_D                   0x10
#define RCG_DFSR                0x14            /* bit 0 DFS enable */
#define RCG_PERF_DFSR(l)        (0x1cu + 4u * (l))
#define RCG_PERF_M_DFSR(l)      (0x5cu + 4u * (l))
#define RCG_PERF_N_DFSR(l)      (0x9cu + 4u * (l))
#define RCG_LEVELS              8u
#define QUP_CORE_KBPS           5000u           /* qcom-geni-se.h CORE_2X_100_MHZ, the qup-core icc vote */
#define XO_HZ                   19200000u

/* TLMM pin configuration bits */
#define TLMM_EGPIO_PRESENT      (1u << 11)
#define TLMM_EGPIO_ENABLE       (1u << 12)
#define INTR_ENABLE             (1u << 0)
#define INTR_NOTE_FALLS         ((1u << 4) | (2u << 2) | (1u << 1))     /* raw status, falling edge, polarity; not enabled */
#define Q_INTR_CFG(pin)         (GPIO_CFG(pin) + 8)
#define Q_INTR_STATUS(pin)      (GPIO_CFG(pin) + 0xc)

/* IBS (hci_qca.c) */
#define IBS_SLEEP_IND           0xfe
#define IBS_WAKE_IND            0xfd
#define IBS_WAKE_ACK            0xfc
#define IBS_TX_IDLE_MS          2000u           /* host TX idle before SLEEP_IND */
#define IBS_WAKE_RETRANS_MS     100u            /* WAKE_ACK wait per try */
#define IBS_WAKE_TRIES          3u

#define RX_RING                 16384u
#define RX_RING_MASK            (RX_RING - 1u)
#define BOOT_EVENT_MOST         258u            /* 3 + an event's 255 bytes */
#define FW_PATCH_MOST           (512u << 10)
#define FW_NVM_MOST             16384u
#define NAME_MOST               96u

/* registers of the mapped blocks; the GCC windows are relative to their bases */
static vm_offset_t se, qup, gcc_qup, gcc_vote, tlmm, cmd_db, rsc, pdc, pdc_spi_cfg;
static uint32_t cmd_db_size;
static uint8_t q_nvm[FW_NVM_MOST];

#define SE(r)                   (se + (r))
#define QUP(r)                  (qup + (r))
#define QSE(r)                  (se + (r))
#define QGUP(r)                 (qup + (r))
#define GCC_QUP_BASE(off)       (gcc_qup + ((off) - GCC_QUP_WIN))
#define GCC_VOTE_BASE(off)      (gcc_vote + ((off) - GCC_VOTE_WIN))

#define HAKIOS_TLMM tlmm
#include "tlmm.h"

static inline uint32_t
gcc_qup_rd(uint32_t off)
{
	return rd(GCC_QUP_BASE(off));
}

static inline void
gcc_qup_wr(uint32_t off, uint32_t value)
{
	wr(GCC_QUP_BASE(off), value);
}

static inline uint32_t
gcc_vote_rd(uint32_t off)
{
	return rd(GCC_VOTE_BASE(off));
}

static inline void
gcc_vote_wr(uint32_t off, uint32_t value)
{
	wr(GCC_VOTE_BASE(off), value);
}

static uint32_t
pdc_rd(uint32_t off)
{
	return rd(pdc + off);
}

static void
pdc_wr(uint32_t off, uint32_t value)
{
	wr(pdc + off, value);
}

static LCK_GRP_DECLARE(bt_qca_group, "bt-qca6490");
static LCK_MTX_DECLARE(bt_qca_lock, &bt_qca_group);

static struct {
	int level;                      /* bt=: -1 look, 1 identify, 2 full */
	uint32_t target_baud, to_ms;
	bool noflow, fw_wanted;
	char nvm_override[64];
	bool nvm_override_set;

	uint32_t clock_source, vote_register, clocks[3], votes_want;
	uint32_t votes_added;
	bool votes_computed;
	uint8_t pins[4], uart_function, sw_ctrl;
	uint32_t uart_intid, wake_intid, wake_pin, wake_pdc;

	uint32_t qup_ver, sampling, tx_depth, rx_depth;
	uint32_t baud, clock_select, levels;
	uint64_t source_hz, level_hz[RCG_LEVELS];
	bool dfs, clocks_up, rcg_saved, rcg_active, clk_sel_saved;
	uint32_t saved_rcg[5], saved_clk_sel;
	bool pins_saved, uart_active;
	uint32_t saved_pins[4];

	bool uart_irq_attached, wake_irq_attached;
	bool wake_ready, wake_failed, pdc_saved, wake_intr_saved;
	uint32_t pdc_version, saved_pdc_cfg, saved_pdc_bank, saved_wake_intr;
	bool bcm_voted;
	bool radio_owned, radio_attempted;
	bool prepared;

	bool powered, ibs_enabled, host_awake, ctrl_awake, clocks_gated, suspended;
	bool boot_mode, tx_active, rx_partial, tx_lost;
	volatile bool kicked, wake_rang;
	bool wake_acked_pending;
	uint64_t last_host_tx_us;

	uint8_t ring[RX_RING];
	uint32_t ring_head, ring_tail, ring_count, rx_dropped;
	uint32_t ibs_sleeps, ibs_wakes, ibs_host_sleeps, ibs_tries, ibs_timeouts, gate_count, gate_wakes, pin_falls;
	uint32_t garbage, boot_log_packets, boot_other_packets, boot_garbage, boot_events;
	bool no_gate_said;

	/* boot arguments for the lookup */
	bool look_done;
} q;

/* kern.hakios.bt_ibs: the serial link's sleep, as it is now and counted */
static int
sysctl_bt_ibs SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	char line[260];

	snprintf(line, sizeof(line), "powered %u ibs %u; awake: host %u controller %u; UART clocks gated %u (%u times, %u ended by the controller, its line fell in %u, interrupts %llu); sleeps %u, wakes %u, "
	    "host wakes %u, no answer %u", q.powered, q.ibs_enabled, q.host_awake, q.ctrl_awake, q.clocks_gated, q.gate_count, q.gate_wakes,
	    q.pin_falls, (unsigned long long)gic_v3_spi_count(q.wake_intid),
	    q.ibs_sleeps, q.ibs_wakes, q.ibs_host_sleeps, q.ibs_timeouts);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, bt_ibs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_bt_ibs, "A",
    "Bluetooth: the serial link's in-band sleep, now and counted (sleeps: SLEEP_INDs either way)");

static char q_event;                    /* the thread wait event: UART IRQ, wake IRQ and kick wake it */
static char sleep_event;
static bool leaving;                    /* on the way back to the loader: no sleeping, no locks */

/* forward declarations for the sections below */
static int select_baud_locked(uint32_t rate);
static bool rcg_program_locked(unsigned entry);
static void rcg_restore_locked(void);
static void m_cancel_locked(void);
static void s_stop_command_locked(void);
static void uart_restart_rx_locked(void);
static void rx_drain_locked(void);
static int uart_transmit_locked(const uint8_t *bytes, unsigned length);
static void uart_flow_apply_locked(bool hold);
static void pins_program_active(void);
static void pins_restore_baseline(void);
static void wake_pin_program_sleep(void);
static void wake_pin_program_active(void);
static bool pdc_set_wake_locked(bool on);
static bool wake_setup_locked(void);
static bool ibs_handle_locked(uint8_t byte);
static bool maybe_gate_locked(void);
static void exit_gate_locked(bool controller_woke);
static int host_wake_for_tx_locked(void);
static bool wait_wake_ack_locked(uint32_t ms);
static void maybe_host_sleep_locked(void);
static int hci_boot_locked(void);
static int do_power_off_locked(void);
static int do_power_on_locked(void);
static void final_cleanup_locked(void);
static void look_locked(void);

/* ---- small helpers ------------------------------------------------------------------------------------------- */

static void
bt_sleep_ms(uint32_t ms)
{
	if (leaving) {
		delay_for_interval(ms, NSEC_PER_MSEC);
		return;
	}
	assert_wait_timeout((event_t)&sleep_event, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

static uint64_t
bcm_div(uint64_t n, uint64_t base)
{
	if (n == 0 || base == 0) {
		return 0;
	}
	return n < base ? 1 : n / base;
}

/* ---- ring buffer of received UART bytes ---------------------------------------------------------------------- */

static void
ring_put_locked(uint8_t byte)
{
	if (q.ring_count >= RX_RING) {
		q.rx_dropped++;
		return;
	}
	q.ring[q.ring_head] = byte;
	q.ring_head = (q.ring_head + 1u) & RX_RING_MASK;
	q.ring_count++;
}

static uint8_t
ring_get_locked(void)
{
	uint8_t byte = q.ring[q.ring_tail];

	q.ring_tail = (q.ring_tail + 1u) & RX_RING_MASK;
	q.ring_count--;
	return byte;
}

static uint8_t
ring_peek_locked(uint32_t at)
{
	return q.ring[(q.ring_tail + at) & RX_RING_MASK];
}

static void
ring_reset_locked(void)
{
	q.ring_head = q.ring_tail = q.ring_count = 0;
}

/* ---- pins (TLMM, pinctrl-msm.c) ------------------------------------------------------------------------------ */

static void
pin_cfg_bits(uint32_t pin, uint32_t value)
{
	uint32_t old = rd(GPIO_CFG(pin));

	if (old & TLMM_EGPIO_PRESENT) {
		value |= TLMM_EGPIO_ENABLE;     /* (eGPIO: bit 12 gives the pin to the TLMM) */
	}
	wr(GPIO_CFG(pin), value);
}

static void
pins_save_baseline(void)
{
	if (q.pins_saved) {
		return;
	}
	for (unsigned i = 0; i < 4; i++) {
		q.saved_pins[i] = rd(GPIO_CFG(q.pins[i]));
	}
	q.pins_saved = true;
}

static void
pins_program_active(void)
{
	uint32_t f = CFG_FUNCTION(q.uart_function);

	pins_save_baseline();
	pin_cfg_bits(q.pins[0], f | PULL_NONE | CFG_DRIVE_MA(2));      /* CTS */
	pin_cfg_bits(q.pins[1], f | PULL_DOWN | CFG_DRIVE_MA(2));      /* RTS */
	pin_cfg_bits(q.pins[2], f | PULL_UP | CFG_DRIVE_MA(2));        /* TX */
	pin_cfg_bits(q.pins[3], f | PULL_NONE | CFG_DRIVE_MA(2));      /* RX */
}

static void
pins_restore_baseline(void)
{
	if (!q.pins_saved) {
		return;
	}
	for (unsigned i = 0; i < 4; i++) {
		wr(GPIO_CFG(q.pins[i]), q.saved_pins[i]);
	}
}

static void
wake_pin_program_sleep(void)
{
	/* the DTS sleep state: RX as a plain GPIO input, no pull, 2 mA (pinctrl@f100000 "sleep") */
	pin_cfg_bits(q.wake_pin, PULL_NONE | CFG_DRIVE_MA(2));
}

static void
wake_pin_program_active(void)
{
	pin_cfg_bits(q.wake_pin, CFG_FUNCTION(q.uart_function) | PULL_NONE | CFG_DRIVE_MA(2));
}

/* ---- clocks -------------------------------------------------------------------------------------------------- */

static uint64_t
rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	static const uint32_t parent[8] = { XO_HZ, 600000000u, 0, 0, 0, 0, 300000000u, 0 };
	uint64_t hz = parent[(cfg >> 8) & 7u];
	uint32_t divider = cfg & 0x1fu, mode = (cfg >> 12) & 3u;

	if (divider) {
		hz = hz * 2u / (divider + 1u);
	}
	if (mode) {
		uint32_t n = (~not_n_minus_m & 0xffffu) + (m & 0xffffu);

		if (n) {
			hz = hz * (m & 0xffffu) / n;
		}
	}
	return hz;
}

/*
 * A branch running: its CBCR's CLK_OFF bit clear -- or, where the branch is hardware gated (bit 1 HW_CTL; the
 * wrapper's AHB branches), that bit says nothing while it is idle (clk-branch.c skips the halt check then).
 */
static bool
branch_ready(uint32_t cbcr, bool allow_hw, unsigned us)
{
	for (unsigned t = 0; t <= us; t += 10) {
		uint32_t v = gcc_qup_rd(cbcr);

		if (!(v & CBCR_OFF)) {
			return true;
		}
		if (allow_hw && (v & CBCR_HW_CTL)) {
			return true;
		}
		sleep_us(10);
	}
	return false;
}

/* gcc-waipio.c ftbl_gcc_qupv3_wrap0_s0_clk_src: rate, src, pre_div, m, n (DFS off) */
static const struct q_ftbl_entry {
	uint32_t hz, src, div, m, n;
} q_ftbl[] = {
	{ 7372800, 6, 1, 384, 15625 }, { 14745600, 6, 1, 768, 15625 }, { 19200000, 0, 1, 0, 0 },
	{ 29491200, 6, 1, 1536, 15625 }, { 32000000, 6, 1, 8, 75 }, { 48000000, 6, 1, 4, 25 },
	{ 64000000, 6, 1, 16, 75 }, { 75000000, 6, 4, 0, 0 }, { 80000000, 6, 1, 4, 15 },
	{ 96000000, 6, 1, 8, 25 }, { 100000000, 1, 6, 0, 0 },
};

static bool
rcg_program_locked(unsigned entry)
{
	const struct q_ftbl_entry *e = &q_ftbl[entry];
	uint32_t cfg;

	if (q.clock_source == 0) {
		return false;
	}
	cfg = gcc_qup_rd(q.clock_source + RCG_CFG) & ~(0x1fu | (7u << 8) | (3u << 12));
	cfg |= e->src << 8;
	if (e->div > 1) {
		cfg |= (2u * e->div - 1u) & 0x1fu;
	}
	if (e->n) {
		gcc_qup_wr(q.clock_source + RCG_M, e->m);
		gcc_qup_wr(q.clock_source + RCG_N, ~(e->n - e->m) & 0xffffu);
		gcc_qup_wr(q.clock_source + RCG_D, ~e->n & 0xffffu);
		cfg |= 2u << 12;                /* dual edge: the M/N counter is on */
	}
	gcc_qup_wr(q.clock_source + RCG_CFG, cfg);
	gcc_qup_wr(q.clock_source, gcc_qup_rd(q.clock_source) | RCG_CMD_UPDATE);
	for (unsigned us = 0; us < 1000; us += 10) {
		if (!(gcc_qup_rd(q.clock_source) & RCG_CMD_UPDATE)) {
			return true;
		}
		sleep_us(10);
	}
	return false;
}

static void
rcg_restore_locked(void)
{
	if (!q.rcg_active || !q.rcg_saved || q.clock_source == 0) {
		return;
	}
	for (unsigned i = 1; i < 5; i++) {
		gcc_qup_wr(q.clock_source + 4u * i, q.saved_rcg[i]);
	}
	gcc_qup_wr(q.clock_source, q.saved_rcg[0] | RCG_CMD_UPDATE);
	for (unsigned us = 0; us < 500; us += 10) {
		if (!(gcc_qup_rd(q.clock_source) & RCG_CMD_UPDATE)) {
			break;
		}
		sleep_us(10);
	}
	q.rcg_active = false;
}

/*
 * The SE5 clock for RATE * SAMPLING samples a bit: the DFS level or the table entry with the smallest divider whose
 * rate is within 2 % (reference 0334 / geni_se_clk_freq_match, exact=false); divider at most 0xfff. In DFS mode the
 * level is selected through SE_GENI_CLK_SEL; otherwise the RCG is programmed from the table and CLK_SEL is 0.
 */
static int
select_baud_locked(uint32_t rate)
{
	uint64_t want = (uint64_t)rate * q.sampling, best_delta = ~0ull, best_hz = 0;
	uint32_t best = 0, count = q.dfs ? q.levels : (uint32_t)(sizeof(q_ftbl) / sizeof(q_ftbl[0]));
	uint32_t div, ser;

	if (rate == 0 || q.sampling == 0) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint64_t hz = q.dfs ? q.level_hz[i] : q_ftbl[i].hz;
		uint64_t d, got, delta;

		if (!hz) {
			continue;
		}
		d = (hz + want - 1u) / want;
		if (d == 0) {
			d = 1;
		}
		got = hz / d;
		delta = want > got ? want - got : got - want;
		if (d <= 0xfffu && delta < best_delta) {
			best_delta = delta;
			best = i;
			best_hz = hz;
		}
	}
	if (best_hz == 0 || best_delta * 50u > want) {
		say("bt-qca6490: uart: baud %u: no clock level within 2 %% (best %llu Hz)\n", rate,
		    (unsigned long long)best_hz);
		return ERANGE;
	}
	div = (uint32_t)((best_hz + want - 1u) / want);
	if (q.dfs) {
		if (!q.clk_sel_saved) {
			q.saved_clk_sel = rd(QSE(SE_GENI_CLK_SEL));
			q.clk_sel_saved = true;
		}
		wr(QSE(SE_GENI_CLK_SEL), best & 7u);
	} else {
		if (!q.rcg_saved) {
			for (unsigned i = 0; i < 5; i++) {
				q.saved_rcg[i] = gcc_qup_rd(q.clock_source + 4u * i);
			}
			q.rcg_saved = true;
		}
		if (!q.clk_sel_saved) {
			q.saved_clk_sel = rd(QSE(SE_GENI_CLK_SEL));
			q.clk_sel_saved = true;
		}
		q.rcg_active = true;            /* (registers may already be partially written) */
		if (!rcg_program_locked(best)) {
			say("bt-qca6490: uart: baud %u: the S5 RCG update did not complete\n", rate);
			return ETIMEDOUT;
		}
		wr(QSE(SE_GENI_CLK_SEL), 0);
	}
	ser = 1u | div << 4;                    /* SER_CLK_EN | CLK_DIV */
	wr(QSE(GENI_SER_M_CLK_CFG), ser);
	wr(QSE(GENI_SER_S_CLK_CFG), ser);
	q.baud = rate;
	q.source_hz = best_hz;
	q.clock_select = best;
	say("bt-qca6490: uart: baud %u: %s %u = %llu Hz / %u / %u (error %llu Hz)\n", rate,
	    q.dfs ? "DFS level" : "table entry", best, (unsigned long long)best_hz, div, q.sampling,
	    (unsigned long long)(best_delta / q.sampling));
	return 0;
}

/* RPMh BCM votes of the QUP's way to memory: the reference 0334 arithmetic (vote_scale 1, buswidth 4, 1 channel) */
static bool
bcm_vote_all_locked(void)
{
	const struct hakios_board *board = hakios_board();
	unsigned count = board->bluetooth.bus_vote_count;
	bool all = true;

	if (cmd_db == 0 || rsc == 0) {
		return false;
	}
	if (count == 0 || count > 3) {
		count = 0;
	}
	for (unsigned i = 0; i < count; i++) {
		const char *name = board->bluetooth.bus_votes[i];
		struct hakios_icc_bcm bcm;
		struct hakios_icc_bcm *list[1];
		const char *problem;
		uint64_t x, y;

		if (name == NULL || name[0] == 0) {
			continue;
		}
		memset(&bcm, 0, sizeof(bcm));
		if (!hakios_icc_find(&bcm, (const struct cmd_db_header *)cmd_db, cmd_db_size, name, 0)) {
			all = false;
			continue;
		}
		x = bcm_div(bcm_div((uint64_t)QUP_CORE_KBPS * bcm.width, 4u * 1u) * 1u, bcm.unit);
		y = bcm_div(bcm_div((uint64_t)QUP_CORE_KBPS * bcm.width, 4u) * 1u, bcm.unit);
		if (x == 0 && y == 0) {
			x = y = 1;              /* keepalive */
		}
		if (x > 0x3fffu) {
			x = 0x3fffu;
		}
		if (y > 0x3fffu) {
			y = 0x3fffu;
		}
		/*
		 * Through the shared votes where the board sleeps: there the vote is in the active and wake sets and not in
		 * the sleep set, so a system sleep lets the QUP core clocks stop (a QUP BCM runs all three wrappers' core
		 * clocks; held through sleep, CX never collapsed). Sent alone where there are none (or rpmh_sleep=0).
		 */
		if (hakios_board_has(HAKIOS_HAS_SOC_SLEEP) && hakios_rpmh_bw != NULL &&
		    hakios_rpmh_bw(HAKIOS_RPMH_BT, name, (uint32_t)x, (uint32_t)y)) {
			say("bt-qca6490: bcm: %s (avg = peak %u kB/s) x %u y %u ok, awake only\n", name, QUP_CORE_KBPS,
			    (unsigned)x, (unsigned)y);
			continue;
		}
		bcm.keepalive = true;
		hakios_icc_raw(&bcm, (uint32_t)x, (uint32_t)y);
		list[0] = &bcm;
		hakios_rpmh_lock();
		problem = hakios_icc_send(rsc, board->rpmh.tcs_offset, list, 1);
		hakios_rpmh_unlock();
		if (problem != NULL) {
			say("bt-qca6490: bcm: %s (avg = peak %u kB/s) FAILED: %s\n", name, QUP_CORE_KBPS, problem);
			all = false;
		} else {
			say("bt-qca6490: bcm: %s (avg = peak %u kB/s) x %u y %u ok\n", name, QUP_CORE_KBPS,
			    (unsigned)x, (unsigned)y);
		}
	}
	return all;
}

/* ---- the GENI UART ------------------------------------------------------------------------------------------- */

static bool
geni_check_locked(void)
{
	uint32_t p0 = rd(QSE(SE_HW_PARAM_0)), p1 = rd(QSE(SE_HW_PARAM_1));
	uint32_t fw = rd(QSE(GENI_FW_REVISION_RO)), ifd = rd(QSE(GENI_IF_DISABLE_RO));
	bool big = q.qup_ver >= 0x30010000u;    /* QUP >= 3.10: FIFO depth in bits 23:16 */

	q.tx_depth = (p0 >> 16) & (big ? 0xffu : 0x3fu);
	q.rx_depth = (p1 >> 16) & (big ? 0xffu : 0x3fu);
	say("bt-qca6490: uart: QUP2 HW version %#x (oversampling %u); SE5 FW revision %#x (protocol %u, version %#x), "
	    "S %#x, IF_DISABLE %#x, status %#x, CLK_CTRL %#x\n", q.qup_ver, q.sampling, fw, (fw >> 8) & 0xffu,
	    fw & 0xffu, rd(QSE(GENI_FW_S_REVISION_RO)), ifd, rd(QSE(SE_GENI_STATUS)), rd(QSE(GENI_CLK_CTRL_RO)));
	say("bt-qca6490: uart: HW_PARAM_0 %#x (TX FIFO %u words of %u bits), HW_PARAM_1 %#x (RX FIFO %u words), "
	    "DMA_MODE_EN %#x\n", p0, q.tx_depth, (p0 >> 24) & 0x3fu, p1, q.rx_depth, rd(QSE(SE_GENI_DMA_MODE_EN)));
	if (fw == 0xffffffffu || ((fw >> 8) & 0xffu) != 2) {
		say("bt-qca6490: uart: SE5 has no UART firmware (protocol %u): FAILED\n", (fw >> 8) & 0xffu);
		return false;
	}
	if (ifd & 1u) {
		say("bt-qca6490: uart: SE5's FIFO interface is disabled (GSI only): FAILED\n");
		return false;
	}
	if (q.tx_depth < 4 || q.rx_depth < 4 || ((p0 >> 24) & 0x3fu) != 32) {
		say("bt-qca6490: uart: unexpected FIFOs %u/%u words, %u bits wide: FAILED\n", q.tx_depth, q.rx_depth,
		    (p0 >> 24) & 0x3fu);
		return false;
	}
	return true;
}

static void
uart_flow_apply_locked(bool hold)
{
	uint32_t tx = rd(QSE(SE_UART_TX_TRANS_CFG)) & ~UART_CTS_MASK;

	if (hold) {
		wr(QSE(SE_UART_MANUAL_RFR), SE_MANUAL_RFR_EN | SE_RFR_NOT_READY);        /* RFR not ready */
		tx |= UART_CTS_MASK;            /* (and CTS ignored while the speed changes) */
	} else {
		wr(QSE(SE_UART_MANUAL_RFR), 0); /* RFR follows the RX FIFO */
		if (q.noflow) {
			tx |= UART_CTS_MASK;
		}
	}
	wr(QSE(SE_UART_TX_TRANS_CFG), tx);
}

static void
m_cancel_locked(void)
{
	uint32_t status;

	wr(QSE(SE_GENI_M_CMD_CTRL), CMD_CTRL_CANCEL);
	for (unsigned i = 0; i < 200; i++) {
		if (rd(QSE(SE_GENI_M_IRQ_STATUS)) & M_CMD_CANCEL) {
			break;
		}
		sleep_us(10);
	}
	if (!(rd(QSE(SE_GENI_M_IRQ_STATUS)) & M_CMD_CANCEL)) {
		wr(QSE(SE_GENI_M_CMD_CTRL), CMD_CTRL_ABORT);
		for (unsigned i = 0; i < 200; i++) {
			if (rd(QSE(SE_GENI_M_IRQ_STATUS)) & M_CMD_ABORT) {
				break;
			}
			sleep_us(10);
		}
	}
	status = rd(QSE(SE_GENI_STATUS));
	if (status & 1u) {
		say("bt-qca6490: uart: the TX command stays active after cancel and abort (status %#x)\n", status);
	}
	wr(QSE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
}

/* Stop the S (read) command: cancel, abort if it stays active, waited for a bounded time (qcom_geni_serial.c) */
static void
s_stop_command_locked(void)
{
	if (!(rd(QSE(SE_GENI_STATUS)) & S_GENI_CMD_ACTIVE)) {
		return;
	}
	wr(QSE(SE_GENI_S_CMD_CTRL), CMD_CTRL_CANCEL);
	for (unsigned i = 0; i < 200; i++) {
		if (rd(QSE(SE_GENI_S_IRQ_STATUS)) & S_CMD_CANCEL) {
			break;
		}
		sleep_us(10);
	}
	if (rd(QSE(SE_GENI_STATUS)) & S_GENI_CMD_ACTIVE) {
		wr(QSE(SE_GENI_S_CMD_CTRL), CMD_CTRL_ABORT);
		for (unsigned i = 0; i < 200; i++) {
			if (rd(QSE(SE_GENI_S_IRQ_STATUS)) & S_CMD_ABORT) {
				break;
			}
			sleep_us(10);
		}
	}
}

static void
uart_restart_rx_locked(void)
{
	s_stop_command_locked();
	for (unsigned i = 0; i < 256 && (rd(QSE(SE_GENI_RX_FIFO_STATUS)) & 0x1ffffffu); i++) {
		(void)rd(QSE(SE_GENI_RX_FIFO));
	}
	wr(QSE(SE_GENI_S_IRQ_CLEAR), 0xffffffff);
	ring_reset_locked();
	if (rd(QSE(SE_GENI_STATUS)) & S_GENI_CMD_ACTIVE) {
		say("bt-qca6490: uart: the read stays active after cancel and abort (status %#x)\n",
		    rd(QSE(SE_GENI_STATUS)));
	}
	wr(QSE(SE_GENI_S_CMD0), UART_START);
}

static void
rx_drain_locked(void)
{
	uint32_t s;

	if (!q.clocks_up || q.clocks_gated) {
		return;
	}
	for (;;) {
		uint32_t status, words, word;
		unsigned nb;

		if (q.ring_count > RX_RING - 6u) {
			break;                  /* (a word stays in the FIFO until four bytes fit: RFR then pauses the controller) */
		}
		status = rd(QSE(SE_GENI_RX_FIFO_STATUS));
		words = status & 0x1ffffffu;
		if (words == 0) {
			break;
		}
		word = rd(QSE(SE_GENI_RX_FIFO));
		nb = 4;
		if (words == 1u && (status & (1u << 31))) {
			unsigned valid = (status >> 28) & 7u;

			if (valid > 4) {
				continue;       /* (taken out all the same: left, it stops every read after it) */
			}
			nb = valid ? valid : 4;
		}
		for (unsigned b = 0; b < nb; b++) {
			ring_put_locked((uint8_t)(word >> (8u * b)));
		}
	}
	s = rd(QSE(SE_GENI_S_IRQ_STATUS));
	if (s) {
		if (s & GENI_ERRORS) {
			if (q.garbage++ < 4) {
				say("bt-qca6490: uart: RX error %#x\n", s);
			}
		}
		wr(QSE(SE_GENI_S_IRQ_CLEAR), s);
	}
	if (!(rd(QSE(SE_GENI_STATUS)) & S_GENI_CMD_ACTIVE)) {
		wr(QSE(SE_GENI_S_CMD0), UART_START);    /* the read ended (break, error): start it again */
	}
}

/*
 * LENGTH bytes out in one M command, a word at a time as the FIFO has room, done when the engine says so. The
 * wait for command completion is on the UART interrupt after bring-up (q_lock is dropped while the thread blocks;
 * callers hold it); during boot and with no interrupt it polls. Bounded by the wire time plus 100 ms for CTS.
 */
static int
uart_transmit_locked(const uint8_t *bytes, unsigned length)
{
	uint64_t limit;
	uint32_t depth;

	if (length == 0) {
		return 0;
	}
	if (!q.powered && !q.boot_mode) {
		q.tx_lost = true;
		return EIO;
	}
	limit = (uint64_t)length * 10u * 1000000u / (q.baud ? q.baud : 115200u) + 100000u;
	limit += now_us();
	depth = q.tx_depth ? q.tx_depth : 4;
	if (rd(QSE(SE_GENI_STATUS)) & 1u) {
		m_cancel_locked();
	}
	wr(QSE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
	wr(QSE(SE_UART_TX_TRANS_LEN), length);
	q.tx_active = true;
	wr(QSE(SE_GENI_M_CMD0), UART_START);
	for (unsigned i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (unsigned b = 0; b < 4 && i + b < length; b++) {
			word |= (uint32_t)bytes[i + b] << (8u * b);
		}
		for (;;) {
			if (now_us() >= limit) {
				say("bt-qca6490: uart: TX stalled at byte %u of %u (TX FIFO %#x)\n", i, length,
				    rd(QSE(SE_GENI_TX_FIFO_STATUS)));
				q.tx_active = false;
				q.tx_lost = true;
				m_cancel_locked();
				return ETIMEDOUT;
			}
			if ((rd(QSE(SE_GENI_TX_FIFO_STATUS)) & 0xfffffff) < depth) {
				break;
			}
			rx_drain_locked();      /* keep RX moving while TX waits for CTS */
			sleep_us(2);
		}
		wr(QSE(SE_GENI_TX_FIFO), word);
	}
	for (;;) {
		uint32_t status;
		uint64_t now;

		rx_drain_locked();              /* (also keeps an RX watermark from re-pending the SPI) */
		status = rd(QSE(SE_GENI_M_IRQ_STATUS));
		if (status & GENI_ERRORS) {
			say("bt-qca6490: uart: TX error %#x\n", status);
			q.tx_active = false;
			q.tx_lost = true;
			m_cancel_locked();
			return EIO;
		}
		if (status & M_CMD_DONE) {
			wr(QSE(SE_GENI_M_IRQ_CLEAR), status);
			q.tx_active = false;
			return 0;
		}
		now = now_us();
		if (now >= limit) {
			say("bt-qca6490: uart: TX of %u bytes did not complete (TX FIFO %#x)\n", length,
			    rd(QSE(SE_GENI_TX_FIFO_STATUS)));
			q.tx_active = false;
			q.tx_lost = true;
			m_cancel_locked();
			return ETIMEDOUT;
		}
		if (!q.boot_mode && q.uart_irq_attached && !leaving && !q.clocks_gated) {
			uint64_t at;

			nanoseconds_to_absolutetime((limit - now) * 1000ull, &at);
			assert_wait_deadline((event_t)&q_event, THREAD_UNINT, mach_absolute_time() + at);
			gic_v3_spi_unmask(q.uart_intid);
			if ((rd(QSE(SE_GENI_M_IRQ_STATUS)) & (M_CMD_DONE | GENI_ERRORS)) || q.boot_mode ||
			    q.clocks_gated) {
				gic_v3_spi_mask(q.uart_intid);
				clear_wait(current_thread(), THREAD_AWAKENED);
				continue;
			}
			lck_mtx_unlock(&bt_qca_lock);
			thread_block(THREAD_CONTINUE_NULL);
			lck_mtx_lock(&bt_qca_lock);
			gic_v3_spi_mask(q.uart_intid);
			continue;
		}
		rx_drain_locked();
		sleep_us(2);
	}
}

static int
uart_program_locked(uint32_t rate)
{
	uint32_t p0 = rd(QSE(SE_HW_PARAM_0));
	int error;

	if (q.tx_depth < 4 || q.rx_depth < 4 || ((p0 >> 24) & 0x3fu) != 32) {
		say("bt-qca6490: uart: unexpected FIFOs %#x %#x\n", p0, rd(QSE(SE_HW_PARAM_1)));
		return ENODEV;
	}
	pins_program_active();
	if (rd(QSE(SE_GENI_STATUS)) & 1u) {
		m_cancel_locked();
	}
	s_stop_command_locked();
	/* geni_se_init(): FIFO mode, every interrupt cleared, the engine's defaults */
	wr(QSE(SE_GSI_EVENT_EN), 0);
	wr(QSE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
	wr(QSE(SE_GENI_S_IRQ_CLEAR), 0xffffffff);
	wr(QSE(SE_DMA_TX_IRQ_CLR), 0xffffffff);
	wr(QSE(SE_DMA_RX_IRQ_CLR), 0xffffffff);
	wr(QSE(GENI_CGC_CTRL), rd(QSE(GENI_CGC_CTRL)) | 0x7fu);
	wr(QSE(SE_DMA_GENERAL_CFG), rd(QSE(SE_DMA_GENERAL_CFG)) | 0xfu);
	wr(QSE(GENI_OUTPUT_CTRL), 0x7fu);
	wr(QSE(GENI_FORCE_DEFAULT), 1);
	wr(QSE(SE_IRQ_EN), 0xfu);
	wr(QSE(SE_GENI_DMA_MODE_EN), rd(QSE(SE_GENI_DMA_MODE_EN)) & ~1u);
	wr(QSE(SE_GENI_RX_WATERMARK), UART_RX_WM);
	wr(QSE(SE_GENI_RX_RFR_WATERMARK), q.rx_depth - 2u);
	wr(QSE(SE_GENI_TX_WATERMARK), 0);               /* (0: no TX watermark interrupt) */
	wr(QSE(SE_GENI_M_IRQ_EN), M_IRQ_EN_BITS);
	wr(QSE(SE_GENI_S_IRQ_EN), S_IRQ_EN_BITS);
	/* 8N1, flow controlled by CTS and RFR, a read ended after 16 characters' silence (qcom_geni_serial.c) */
	wr(QSE(SE_UART_LOOPBACK_CFG), 0);
	wr(QSE(SE_UART_TX_TRANS_CFG), q.noflow ? UART_CTS_MASK : 0);
	wr(QSE(SE_UART_TX_WORD_LEN), 8);
	wr(QSE(SE_UART_TX_STOP_BIT_LEN), 0);
	wr(QSE(SE_UART_RX_TRANS_CFG), 0);
	wr(QSE(SE_UART_RX_WORD_LEN), 8);
	wr(QSE(SE_UART_RX_STALE_CNT), 10u * 16u);
	wr(QSE(SE_UART_TX_PARITY_CFG), 0);
	wr(QSE(SE_UART_RX_PARITY_CFG), 0);
	wr(QSE(SE_UART_MANUAL_RFR), 0);
	/* geni_se_config_packing(8 bits, 4 a word, least significant first) */
	wr(QSE(SE_GENI_TX_PACKING_CFG0), 0x4380e);
	wr(QSE(SE_GENI_TX_PACKING_CFG1), 0xc3e0e);
	wr(QSE(SE_GENI_RX_PACKING_CFG0), 0x4380e);
	wr(QSE(SE_GENI_RX_PACKING_CFG1), 0xc3e0e);
	wr(QSE(SE_GENI_BYTE_GRAN), 0);
	error = select_baud_locked(rate);
	if (error) {
		return error;
	}
	ring_reset_locked();
	q.kicked = false;
	wr(QSE(SE_GENI_S_CMD0), UART_START);            /* reading from here on */
	say("bt-qca6490: uart: %u 8N1, %s, FIFOs %u and %u words, reading\n", rate,
	    q.noflow ? "no flow control" : "RTS/CTS", q.tx_depth, q.rx_depth);
	return 0;
}

static unsigned
drain_idle_locked(uint32_t ms)
{
	unsigned dropped = 0;

	for (uint32_t elapsed = 0; elapsed < ms; elapsed += 10) {
		rx_drain_locked();
		while (q.ring_count > 0) {
			(void)ring_get_locked();
			dropped++;
		}
		bt_sleep_ms(10);
	}
	ring_reset_locked();
	return dropped;
}

/* ---- HCI boot over the same UART (polled until the handover) -------------------------------------------------- */

static bool
chosen_address(uint8_t address[6])
{
	static const uint8_t firmware_placeholder[6] = { 0x64, 0x90, 0x00, 0x00, 0x5a, 0xad };
	DTEntry chosen;
	const void *value;
	unsigned int size = 0;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "mac-address-bluetooth0", &value, &size) != kSuccess || value == NULL ||
	    size < 6) {
		return false;
	}
	memcpy(address, value, 6);
	if ((address[0] | address[1] | address[2] | address[3] | address[4] | address[5]) == 0) {
		return false;
	}
	if (memcmp(address, firmware_placeholder, 6) == 0) {
		return false;                   /* the NVM/firmware tag-2 placeholder, never an identity */
	}
	if (address[0] & 1u) {
		return false;                   /* multicast/broadcast: not a controller address */
	}
	return true;
}

static bool
addr_wire_matches(const uint8_t wire[6], const uint8_t display[6])
{
	for (unsigned i = 0; i < 6; i++) {
		if (wire[i] != display[5 - i]) {
			return false;
		}
	}
	return true;
}

static bool
boot_get_byte_locked(uint8_t *byte, uint64_t deadline)
{
	for (;;) {
		if (leaving) {
			return false;
		}
		rx_drain_locked();
		if (q.ring_count > 0) {
			*byte = ring_get_locked();
			return true;
		}
		if (now_us() >= deadline) {
			return false;
		}
		bt_sleep_ms(1);
	}
}

static void
boot_ibs_locked(uint8_t byte)
{
	if (byte == IBS_WAKE_IND) {
		uint8_t ack = IBS_WAKE_ACK;

		q.ctrl_awake = true;
		q.ibs_wakes++;
		if (uart_transmit_locked(&ack, 1) != 0) {
			say("bt-qca6490: ibs: the WAKE_ACK to the controller's WAKE_IND did not go out\n");
		}
	} else if (byte == IBS_SLEEP_IND) {
		q.ctrl_awake = false;
		q.ibs_sleeps++;
	} else {
		q.ctrl_awake = true;
	}
}

/*
 * One event packet into EVENT (BOOT_EVENT_MOST bytes), or 0 at the deadline. Non-event packets (above all the
 * controller's own debug log, ACL packets on handle 0x2edc) and IBS bytes at packet boundaries are passed over.
 * Packets are never dumped in the log: an event may carry the controller's address.
 */
static int
boot_next_event_locked(uint8_t *event, unsigned room, uint64_t deadline)
{
	for (;;) {
		uint8_t type, hdr[5];
		unsigned header, need;

		if (now_us() >= deadline) {
			return 0;
		}
		if (!boot_get_byte_locked(&type, deadline)) {
			return 0;
		}
		if (type == IBS_SLEEP_IND || type == IBS_WAKE_IND || type == IBS_WAKE_ACK) {
			boot_ibs_locked(type);
			continue;
		}
		if (type != BT_H4_EVENT && type != BT_H4_ACL && type != BT_H4_SCO && type != BT_H4_ISO) {
			if (q.boot_garbage++ < 4) {
				say("bt-qca6490: rom: byte %#x from the controller where a packet was to begin\n", type);
			}
			continue;
		}
		header = type == BT_H4_EVENT ? 3u : type == BT_H4_SCO ? 4u : 5u;
		hdr[0] = type;
		for (unsigned i = 1; i < header; i++) {
			if (!boot_get_byte_locked(&hdr[i], deadline)) {
				return 0;
			}
		}
		need = bt_h4_length(hdr, header);
		if (need < header) {
			q.boot_garbage++;
			continue;
		}
		if (type != BT_H4_EVENT) {
			if (type == BT_H4_ACL && hdr[1] == 0xdc && hdr[2] == 0x2e) {
				q.boot_log_packets++;
			} else {
				q.boot_other_packets++;
			}
			for (unsigned i = header; i < need; i++) {
				uint8_t drop;

				if (!boot_get_byte_locked(&drop, deadline)) {
					return 0;
				}
			}
			continue;
		}
		if (need > room) {
			for (unsigned i = header; i < need; i++) {
				uint8_t drop;

				if (!boot_get_byte_locked(&drop, deadline)) {
					return 0;
				}
			}
			continue;
		}
		memcpy(event, hdr, header);
		for (unsigned i = header; i < need; i++) {
			if (!boot_get_byte_locked(&event[i], deadline)) {
				return 0;
			}
		}
		q.boot_events++;
		return (int)need;
	}
}

/* Consume and drop every complete packet already in the ring (the patch's non-acknowledged segments' logs). */
static void
boot_discard_rx_locked(void)
{
	for (;;) {
		uint8_t type, hdr[5];
		unsigned header, need;

		rx_drain_locked();
		if (q.ring_count == 0) {
			return;
		}
		type = ring_peek_locked(0);
		if (type == IBS_SLEEP_IND || type == IBS_WAKE_IND || type == IBS_WAKE_ACK) {
			(void)ring_get_locked();
			boot_ibs_locked(type);
			continue;
		}
		if (type != BT_H4_EVENT && type != BT_H4_ACL && type != BT_H4_SCO && type != BT_H4_ISO) {
			(void)ring_get_locked();
			continue;
		}
		header = type == BT_H4_EVENT ? 3u : type == BT_H4_SCO ? 4u : 5u;
		if (q.ring_count < header) {
			return;
		}
		for (unsigned i = 0; i < header; i++) {
			hdr[i] = ring_peek_locked(i);
		}
		need = bt_h4_length(hdr, header);
		if (need < header) {
			(void)ring_get_locked();
			continue;
		}
		if (q.ring_count < need) {
			return;
		}
		if (type == BT_H4_ACL && hdr[1] == 0xdc && hdr[2] == 0x2e) {
			q.boot_log_packets++;
		} else if (type != BT_H4_EVENT) {
			q.boot_other_packets++;
		}
		for (unsigned i = 0; i < need; i++) {
			(void)ring_get_locked();
		}
	}
}

static int
boot_send_command_locked(uint16_t opcode, const uint8_t *params, unsigned length)
{
	uint8_t command[260];
	unsigned n = bt_qca_command(command, sizeof(command), opcode, params, length);

	if (n == 0) {
		return EINVAL;
	}
	return uart_transmit_locked(command, n);
}

static int
boot_wait_cc_locked(uint16_t opcode, uint32_t wait_ms, uint8_t *status)
{
	uint64_t deadline = now_us() + (uint64_t)wait_ms * 1000ull;

	for (;;) {
		uint8_t event[BOOT_EVENT_MOST];
		int n = boot_next_event_locked(event, sizeof(event), deadline);

		if (n <= 0) {
			return ETIMEDOUT;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] >= 3 &&
		    (uint16_t)(event[4] | event[5] << 8) == opcode) {
			if (event[2] < 4) {
				return EIO;
			}
			if (status != NULL) {
				*status = event[6];
			}
			return 0;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0f && event[2] >= 4 &&
		    (uint16_t)(event[5] | event[6] << 8) == opcode && event[3] != 0) {
			say("bt-qca6490: rom: command 0x%04x refused: status %#x\n", opcode, event[3]);
			return EIO;
		}
	}
}

/*
 * EDL_WRITE_BD_ADDR (0xfc14) is answered with a vendor event (0xff) by the Qualcomm firmware; Linux's
 * __hci_cmd_sync_ev waits for that event rather than a Command Complete. Accept either form so a controller that
 * answers with Command Complete still works, and ignore unrelated events (the caller is in polled boot mode).
 */
static int
boot_wait_write_addr_locked(uint16_t opcode, uint32_t wait_ms, uint8_t *status)
{
	uint64_t deadline = now_us() + (uint64_t)wait_ms * 1000ull;

	for (;;) {
		uint8_t event[BOOT_EVENT_MOST];
		int n = boot_next_event_locked(event, sizeof(event), deadline);

		if (n <= 0) {
			return ETIMEDOUT;
		}
		if (n >= 4 && event[0] == BT_H4_EVENT && event[1] == 0xff && event[2] >= 1) {
			if (status != NULL) {
				*status = 0;
			}
			return 0;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] >= 3 &&
		    (uint16_t)(event[4] | event[5] << 8) == opcode) {
			if (event[2] < 4) {
				return EIO;
			}
			if (status != NULL) {
				*status = event[6];
			}
			return 0;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0f && event[2] >= 4 &&
		    (uint16_t)(event[5] | event[6] << 8) == opcode && event[3] != 0) {
			say("bt-qca6490: addr: command 0x%04x refused: status %#x\n", opcode, event[3]);
			return EIO;
		}
	}
}

static int
boot_version_locked(uint32_t wait_ms, struct bt_qca_version *v)
{
	const uint8_t sub = BT_QCA_VERSION_REQUEST;
	uint64_t deadline;
	int error;

	error = boot_send_command_locked(BT_QCA_OPCODE, &sub, 1);
	if (error) {
		return error;
	}
	deadline = now_us() + (uint64_t)wait_ms * 1000ull;
	for (;;) {
		uint8_t event[BOOT_EVENT_MOST];
		int n = boot_next_event_locked(event, sizeof(event), deadline);

		if (n <= 0) {
			return ETIMEDOUT;
		}
		if (bt_qca_version_answer(event, (unsigned)n, v)) {
			return 0;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] >= 4 &&
		    (uint16_t)(event[4] | event[5] << 8) == BT_QCA_OPCODE && event[6] != 0) {
			say("bt-qca6490: rom: version request refused: status %#x\n", event[6]);
			return EIO;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0f && event[2] >= 4 &&
		    (uint16_t)(event[5] | event[6] << 8) == BT_QCA_OPCODE && event[3] != 0) {
			return EIO;
		}
	}
}

static int
boot_reset_locked(void)
{
	uint8_t status = 0xff;
	int error;

	error = boot_send_command_locked(BT_QCA_HCI_RESET, NULL, 0);
	if (error) {
		return error;
	}
	error = boot_wait_cc_locked(BT_QCA_HCI_RESET, q.to_ms, &status);
	if (error) {
		return error;
	}
	return status == 0 ? 0 : EIO;
}

static int
boot_change_baud_locked(uint32_t rate)
{
	int code = bt_qca6490_baud_code(rate);
	uint8_t param;
	struct bt_qca_version v;
	int error;

	if (code < 0) {
		say("bt-qca6490: baud: %u is not a QCA baud code\n", rate);
		return EINVAL;
	}
	param = (uint8_t)code;
	uart_flow_apply_locked(true);           /* RFR not ready while the rate changes */
	error = boot_send_command_locked(BT_QCA_BAUD_OPCODE, &param, 1);
	if (error) {
		uart_flow_apply_locked(false);
		return error;
	}
	bt_sleep_ms(10);                        /* usleep_range(1000, 10000), hci_qca.c */
	error = select_baud_locked(rate);
	if (error) {
		uart_flow_apply_locked(false);
		return error;
	}
	uart_restart_rx_locked();
	uart_flow_apply_locked(false);
	say("bt-qca6490: baud: host and controller at %u (code %#x); the version is asked again\n", rate, code);
	memset(&v, 0, sizeof(v));
	error = boot_version_locked(q.to_ms, &v);
	if (error) {
		say("bt-qca6490: baud: no version answer at %u (%d)\n", rate, error);
		return error;
	}
	say("bt-qca6490: baud: %u ok\n", rate);
	return 0;
}

static int
boot_segment_ack_locked(uint32_t wait_ms)
{
	uint64_t deadline = now_us() + (uint64_t)wait_ms * 1000ull;

	for (;;) {
		uint8_t event[BOOT_EVENT_MOST];
		int n = boot_next_event_locked(event, sizeof(event), deadline);
		int answer;

		if (n <= 0) {
			return ETIMEDOUT;
		}
		answer = bt_qca_segment_answer(event, (unsigned)n);
		if (answer != 0) {
			if (answer < 0) {
				say("bt-qca6490: fw: a segment was refused\n");
				return EIO;
			}
			return 0;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] >= 4 &&
		    (uint16_t)(event[4] | event[5] << 8) == BT_QCA_OPCODE && event[6] != 0) {
			say("bt-qca6490: fw: segment status %#x\n", event[6]);
			return EIO;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0f && event[2] >= 4 &&
		    (uint16_t)(event[5] | event[6] << 8) == BT_QCA_OPCODE && event[3] != 0) {
			return EIO;
		}
	}
}

/* The whole file in 243-byte EDL_TLV_REQ segments; answered per bt_qca_answered(mode) (all_acked: every one). */
static int
download_tlv_locked(const char *name, const uint8_t *data, uint32_t size, uint8_t mode, bool all_acked)
{
	static uint8_t segment[BT_QCA_COMMAND_MOST];
	uint32_t count = bt_qca_segments(size), acks = 0;
	uint64_t began = now_us();

	for (uint32_t i = 0; i < count; i++) {
		bool answered = all_acked || bt_qca_answered(mode, size, i);
		unsigned n;
		int error;

		if (!answered) {
			boot_discard_rx_locked();       /* the controller's log packets, before this segment */
		}
		n = bt_qca_segment(segment, sizeof(segment), data, size, i);
		if (n == 0) {
			say("bt-qca6490: fw: segment %u of %s not made\n", i, name);
			return EINVAL;
		}
		error = uart_transmit_locked(segment, n);
		if (error) {
			say("bt-qca6490: fw: segment %u of %s not sent (%d)\n", i, name, error);
			return error;
		}
		if (answered) {
			error = boot_segment_ack_locked(q.to_ms);
			if (error) {
				say("bt-qca6490: fw: segment %u of %s (%u of %u) not answered (%d)\n", i, name, i + 1, count,
				    error);
				return error;
			}
			acks++;
		}
	}
	say("bt-qca6490: fw: %s: %u bytes in %u segments, %u acks, %llu ms, at %u baud\n", name, size, count, acks,
	    (unsigned long long)(now_us() - began) / 1000ull, q.baud);
	return 0;
}

static int
boot_read_board_id_locked(uint16_t *board_id)
{
	const uint8_t sub = BT_QCA_BOARD_ID_REQUEST;
	uint64_t deadline;
	int error;

	*board_id = 0;
	error = boot_send_command_locked(BT_QCA_OPCODE, &sub, 1);
	if (error) {
		return error;
	}
	deadline = now_us() + (uint64_t)q.to_ms * 1000ull;
	for (;;) {
		uint8_t event[BOOT_EVENT_MOST];
		int n = boot_next_event_locked(event, sizeof(event), deadline);

		if (n <= 0) {
			return ETIMEDOUT;
		}
		if (bt_qca6490_board_id_answer(event, (unsigned)n, board_id)) {
			return 0;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] >= 4 &&
		    (uint16_t)(event[4] | event[5] << 8) == BT_QCA_OPCODE && event[6] != 0) {
			return EIO;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0f && event[2] >= 4 &&
		    (uint16_t)(event[5] | event[6] << 8) == BT_QCA_OPCODE && event[3] != 0) {
			return EIO;
		}
	}
}

static int
boot_read_build_label_locked(char *label, unsigned room)
{
	const uint8_t sub = BT_QCA_BUILD_INFO_REQUEST;
	uint64_t deadline;
	int error;

	label[0] = 0;
	error = boot_send_command_locked(BT_QCA_OPCODE, &sub, 1);
	if (error) {
		return error;
	}
	deadline = now_us() + (uint64_t)q.to_ms * 1000ull;
	for (;;) {
		uint8_t event[BOOT_EVENT_MOST];
		int n = boot_next_event_locked(event, sizeof(event), deadline);

		if (n <= 0) {
			return ETIMEDOUT;
		}
		if (bt_qca6490_build_label_answer(event, (unsigned)n, label, room, NULL)) {
			return 0;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] >= 4 &&
		    (uint16_t)(event[4] | event[5] << 8) == BT_QCA_OPCODE && event[6] != 0) {
			return EIO;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0f && event[2] >= 4 &&
		    (uint16_t)(event[5] | event[6] << 8) == BT_QCA_OPCODE && event[3] != 0) {
			return EIO;
		}
	}
}

static int
boot_read_bdaddr_locked(uint8_t wire[6])
{
	uint64_t deadline;
	int error;

	error = boot_send_command_locked(BT_QCA_HCI_READ_BD_ADDR, NULL, 0);
	if (error) {
		return error;
	}
	deadline = now_us() + (uint64_t)q.to_ms * 1000ull;
	for (;;) {
		uint8_t event[BOOT_EVENT_MOST];
		int n = boot_next_event_locked(event, sizeof(event), deadline);

		if (n <= 0) {
			return ETIMEDOUT;
		}
		if (n >= 13 && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] >= 10 &&
		    (uint16_t)(event[4] | event[5] << 8) == BT_QCA_HCI_READ_BD_ADDR) {
			if (event[6] != 0) {
				say("bt-qca6490: addr: HCI_Read_BD_ADDR status %#x\n", event[6]);
				return EIO;
			}
			for (unsigned i = 0; i < 6; i++) {
				wire[i] = event[7 + i];
			}
			return 0;
		}
		if (n >= 7 && event[0] == BT_H4_EVENT && event[1] == 0x0f && event[2] >= 4 &&
		    (uint16_t)(event[5] | event[6] << 8) == BT_QCA_HCI_READ_BD_ADDR && event[3] != 0) {
			return EIO;
		}
	}
}

static int
boot_write_bdaddr_locked(const uint8_t address[6])
{
	uint8_t status = 0xff;
	int error;

	error = boot_send_command_locked(BT_QCA_WRITE_BD_ADDR_OPCODE, address, 6);
	if (error) {
		return error;
	}
	error = boot_wait_write_addr_locked(BT_QCA_WRITE_BD_ADDR_OPCODE, q.to_ms, &status);
	if (error) {
		return error;
	}
	if (status != 0) {
		say("bt-qca6490: addr: EDL write BD address refused: status %#x\n", status);
		return EIO;
	}
	return 0;
}

static int
firmware_download_locked(const struct bt_qca_version *v)
{
	const struct hakios_board *board = hakios_board();
	const char *dir = (board->bluetooth.firmware != NULL && board->bluetooth.firmware[0] != 0) ?
	    board->bluetooth.firmware : "fw";
	const char *prefix = (board->bluetooth.nvm_prefix != NULL && board->bluetooth.nvm_prefix[0] != 0) ?
	    board->bluetooth.nvm_prefix : "hpnv";
	uint8_t digits = bt_qca6490_rom_digits(v);
	bool gf = bt_qca6490_is_gf(v->soc_id);
	uint8_t address[6];
	char name[NAME_MOST], said[256];
	const uint8_t *data;
	uint64_t size = 0;
	struct bt_qca_file file;
	uint16_t board_id = 0;
	int error;

	if (!chosen_address(address)) {
		say("bt-qca6490: addr: /chosen/mac-address-bluetooth0 is missing or invalid; FAILED\n");
		return ENOENT;
	}
	if (board->bluetooth.rampatch != NULL && board->bluetooth.rampatch[0] != 0) {
		strlcpy(name, board->bluetooth.rampatch, sizeof(name));
	} else if (bt_qca6490_rampatch_name(name, sizeof(name), digits) < 0) {
		say("bt-qca6490: patch: the rampatch name does not fit\n");
		return EINVAL;
	}
	data = hakios_image_file(dir, name, &size, NULL);
	if (data == NULL || size == 0 || size > FW_PATCH_MOST) {
		say("bt-qca6490: patch: %s/%s is missing or larger than %u bytes; FAILED\n", dir, name, FW_PATCH_MOST);
		return ENOENT;
	}
	file = bt_qca_identify(data, (uint32_t)size);
	if (file.kind != BT_QCA_PATCH) {
		say("bt-qca6490: patch: %s is not a TLV type 1 patch; FAILED\n", name);
		return EINVAL;
	}
	if (file.product != v->product || file.rom_build != v->rom) {
		say("bt-qca6490: patch: %s header product %#x ROM %#x differs from the controller's %#x/%#x; FAILED\n",
		    name, file.product, file.rom_build, v->product, v->rom);
		return EILSEQ;
	}
	say("bt-qca6490: patch: %s, %u bytes, product %#x, ROM build %#x, patch %#x, download mode %u\n", name,
	    (unsigned)size, (unsigned)file.product, (unsigned)file.rom_build, (unsigned)file.patch_version,
	    (unsigned)file.mode);
	error = download_tlv_locked(name, data, (uint32_t)size, file.mode, false);
	if (error) {
		say("bt-qca6490: patch: FAILED (%d)\n", error);
		return error;
	}
	bt_sleep_ms(10);                        /* btqca.c: time to be ready for the NVM */

	error = boot_read_board_id_locked(&board_id);
	if (error) {
		say("bt-qca6490: nvm: board id not answered (%d); the default NVM follows\n", error);
		board_id = 0;
	} else {
		say("bt-qca6490: nvm: board id %#x\n", (unsigned)board_id);
	}
	if (q.nvm_override_set) {
		strlcpy(name, q.nvm_override, sizeof(name));
		data = hakios_image_file(dir, name, &size, NULL);
		if (data == NULL) {
			say("bt-qca6490: nvm: bt_nvm=%s not in %s/; FAILED\n", name, dir);
			return ENOENT;
		}
	} else {
		if (bt_qca6490_nvm_name(name, sizeof(name), prefix, digits, gf, board_id) < 0) {
			say("bt-qca6490: nvm: the NVM name does not fit\n");
			return EINVAL;
		}
		data = hakios_image_file(dir, name, &size, NULL);
		if (data == NULL && board_id != 0 && board_id != 0xffffu) {
			char alternate[NAME_MOST];

			if (bt_qca6490_nvm_name(alternate, sizeof(alternate), prefix, digits, gf, 0) >= 0) {
				const uint8_t *other = hakios_image_file(dir, alternate, &size, NULL);

				if (other != NULL) {
					say("bt-qca6490: nvm: %s missing, falling back to %s\n", name, alternate);
					strlcpy(name, alternate, sizeof(name));
					data = other;
				}
			}
		}
		if (data == NULL) {
			say("bt-qca6490: nvm: %s not in %s/; FAILED\n", name, dir);
			return ENOENT;
		}
	}
	if (size == 0 || size > sizeof(q_nvm)) {
		say("bt-qca6490: nvm: %s is %llu bytes (limit %u); FAILED\n", name, (unsigned long long)size,
		    (unsigned)sizeof(q_nvm));
		return ERANGE;
	}
	memcpy(q_nvm, data, (size_t)size);
	file = bt_qca_identify(q_nvm, (uint32_t)size);
	if (file.kind != BT_QCA_NVM) {
		say("bt-qca6490: nvm: %s is not a TLV configuration; FAILED\n", name);
		return EINVAL;
	}
	{
		int code = bt_qca6490_baud_code(q.baud);
		int changed;

		if (code < 0) {
			return EINVAL;
		}
		changed = bt_qca6490_nvm_fit(q_nvm, (uint32_t)size, (uint8_t)code, address, true, true, said,
		    sizeof(said));
		if (changed < 0) {
			say("bt-qca6490: nvm: %s is not an NVM this driver understands; FAILED\n", name);
			return EILSEQ;
		}
		say("bt-qca6490: nvm: %s made fit: %d tags changed: %s\n", name, changed, said);
	}
	error = download_tlv_locked(name, q_nvm, (uint32_t)size, BT_QCA_ANSWERS_ALL, true);
	if (error) {
		say("bt-qca6490: nvm: FAILED (%d)\n", error);
		return error;
	}

	/* logging off (0xfc17, 0x14 0); btqca.c stops if it fails, this driver goes on */
	{
		const uint8_t off[2] = { BT_QCA_LOGGING_SUB_OP, 0x00 };
		uint8_t status = 0xff;

		error = boot_send_command_locked(BT_QCA_LOGGING_OPCODE, off, sizeof(off));
		if (error == 0) {
			error = boot_wait_cc_locked(BT_QCA_LOGGING_OPCODE, q.to_ms, &status);
		}
		if (error != 0 || status != 0) {
			say("bt-qca6490: fw: controller logging not turned off (%d, status %#x); going on\n", error,
			    status);
		}
	}
	error = boot_reset_locked();
	if (error) {
		say("bt-qca6490: fw: HCI_Reset after the firmware FAILED (%d)\n", error);
		return error;
	}
	{
		char label[80];

		error = boot_read_build_label_locked(label, sizeof(label));
		if (error) {
			say("bt-qca6490: fw: build label not answered (%d); going on\n", error);
			error = 0;
		} else {
			say("bt-qca6490: fw: HCI_Reset ok, build label \"%s\"\n", label);
		}
	}
	{
		uint8_t wire[6];

		error = boot_read_bdaddr_locked(wire);
		if (error) {
			say("bt-qca6490: addr: HCI_Read_BD_ADDR before the write FAILED (%d)\n", error);
			return error;
		}
		say("bt-qca6490: addr: controller address before the write %s the chosen one\n",
		    addr_wire_matches(wire, address) ? "equals" : "differs from");
	}
	error = boot_write_bdaddr_locked(address);
	if (error) {
		say("bt-qca6490: addr: EDL write BD address FAILED (%d)\n", error);
		return error;
	}
	{
		uint8_t wire[6];

		error = boot_read_bdaddr_locked(wire);
		if (error) {
			say("bt-qca6490: addr: HCI_Read_BD_ADDR after the write FAILED (%d)\n", error);
			return error;
		}
		if (!addr_wire_matches(wire, address)) {
			say("bt-qca6490: addr: the readback does NOT match /chosen; FAILED\n");
			return EILSEQ;
		}
		say("bt-qca6490: addr: source /chosen/mac-address-bluetooth0; readback matches\n");
	}
	return 0;
}

static int
hci_boot_locked(void)
{
	struct bt_qca_version v;
	int error;
	uint8_t status = 0;

	memset(&v, 0, sizeof(v));
	q.boot_log_packets = q.boot_other_packets = q.boot_garbage = q.boot_events = 0;
	error = boot_send_command_locked(BT_QCA_HCI_RESET, NULL, 0);
	if (error == 0) {
		error = boot_wait_cc_locked(BT_QCA_HCI_RESET, q.to_ms, &status);
	}
	if (error != 0 || status != 0) {
		say("bt-qca6490: rom: HCI_Reset not answered or refused (%d, status %#x); the version request decides\n",
		    error, status);
	} else {
		say("bt-qca6490: rom: HCI_Reset ok at 115200\n");
	}
	error = boot_version_locked(q.to_ms, &v);
	if (error != 0 && !q.noflow) {
		say("bt-qca6490: rom: no version answer with flow control (%d); once more without CTS\n", error);
		q.noflow = true;
		uart_flow_apply_locked(false);
		uart_restart_rx_locked();
		error = boot_version_locked(q.to_ms, &v);
	}
	if (error != 0) {
		say("bt-qca6490: rom: version request FAILED (%d)\n", error);
		return error;
	}
	if (v.soc_id == 0 || v.rom == 0) {
		say("bt-qca6490: rom: the version answer has no SoC or ROM; FAILED\n");
		return EILSEQ;
	}
	say("bt-qca6490: rom: product %#x, SoC %#x, ROM %#x, patch %#x; firmware files %02x%s\n", (unsigned)v.product,
	    (unsigned)v.soc_id, (unsigned)v.rom, (unsigned)v.patch, (unsigned)bt_qca6490_rom_digits(&v),
	    bt_qca6490_is_gf(v.soc_id) ? " GF" : "");
	if (q.target_baud != q.baud) {
		error = boot_change_baud_locked(q.target_baud);
		if (error) {
			say("bt-qca6490: baud: FAILED (%d)\n", error);
			return error;
		}
	} else {
		say("bt-qca6490: baud: staying at %u\n", q.baud);
	}
	if (q.level < 2) {
		return 0;                       /* identify only: the caller powers it down */
	}
	{
		uint8_t address[6];

		if (!chosen_address(address)) {
			say("bt-qca6490: addr: /chosen/mac-address-bluetooth0 is missing or invalid; FAILED\n");
			return ENOENT;
		}
	}
	if (!q.fw_wanted) {
		error = boot_reset_locked();
		if (error) {
			say("bt-qca6490: fw: HCI_Reset FAILED (%d)\n", error);
			return error;
		}
		q.ibs_enabled = false;
		say("bt-qca6490: fw: ROM only (bt_fw=0)\n");
		return 0;
	}
	error = firmware_download_locked(&v);
	if (error) {
		return error;
	}
	q.ibs_enabled = true;
	say("bt-qca6490: fw: ok; passed over %u debug packets, %u other packets and %u non-H4 bytes\n",
	    q.boot_log_packets, q.boot_other_packets, q.boot_garbage);
	return 0;
}

/* ---- interrupts ---------------------------------------------------------------------------------------------- */

static void
uart_interrupt(__unused void *context, uint32_t intid)
{
	gic_v3_spi_mask(intid);         /* (level-triggered: quiet until the thread has emptied the FIFO) */
	thread_wakeup((event_t)&q_event);
}

static void
wake_interrupt(__unused void *context, uint32_t intid)
{
	gic_v3_spi_mask(intid);
	q.wake_rang = true;
	thread_wakeup((event_t)&q_event);
}

static void
controller_kick(void)
{
	q.kicked = true;
	thread_wakeup((event_t)&q_event);
}

/* ---- IBS: host sleep, the PDC wake path, and the transitions -------------------------------------------------- */

static bool
wake_setup_locked(void)
{
	if (q.wake_ready) {
		return true;
	}
	if (q.wake_failed) {
		return false;
	}
	if (pdc == 0 || q.wake_pdc == 0 || q.wake_pdc >= 256 || q.wake_intid < 32 || q.wake_intid >= 1020 ||
	    q.wake_pin >= 256) {
		say("bt-qca6490: wake: no PDC pin / wake interrupt wired; IBS clocks will not be gated\n");
		q.wake_failed = true;
		return false;
	}
	if (!q.pdc_saved) {
		q.pdc_version = pdc_rd(PDC_VERSION);
		q.saved_pdc_cfg = pdc_rd(PDC_CFG(q.wake_pdc));
		q.saved_pdc_bank = pdc_rd(PDC_BANK(q.wake_pdc));
		q.saved_wake_intr = rd(Q_INTR_CFG(q.wake_pin));
		q.pdc_saved = true;
		q.wake_intr_saved = true;
	}
	/* (the pin's TLMM summary interrupt is off for as long as this driver owns it; restored when done) */
	wr(Q_INTR_CFG(q.wake_pin), q.saved_wake_intr & ~INTR_ENABLE);
	wr(Q_INTR_STATUS(q.wake_pin), 0);
	if (!pdc_set_wake_locked(false)) {      /* while the UART owns the pin, the PDC must not watch it */
		say("bt-qca6490: wake: the PDC did not take its pin as disabled; IBS clocks will not be gated\n");
		q.wake_failed = true;
		return false;
	}
	/* the wake's SPI is an edge between the PDC and the GIC too (Android's qcom-pdc.c: spi_configure_type()) */
	if (pdc_spi_cfg != 0 && (q.wake_intid - 32) / 8 < PDC_SPI_CFG_SIZE) {
		volatile uint32_t *word = (volatile uint32_t *)pdc_spi_cfg + (q.wake_intid - 32) / 32;
		uint32_t bit = 1u << ((q.wake_intid - 32) % 32), found = *word;

		*word = found & ~bit;
		say("bt-qca6490: wake: the PDC's SPI configuration %#x -> %#x (bit %#x: %s)\n", found, *word, bit,
		    found & bit ? "was a level" : "an edge already");
	}
	if (!q.wake_irq_attached) {
		if (gic_v3_spi_attach(q.wake_intid, true, wake_interrupt, NULL) != KERN_SUCCESS) {
			say("bt-qca6490: wake: GIC %u cannot be taken; IBS clocks will not be gated\n", q.wake_intid);
			q.wake_failed = true;
			return false;
		}
		q.wake_irq_attached = true;
	}
	gic_v3_spi_mask(q.wake_intid);
	if (hakios_sleep_wake_source != NULL) {
		hakios_sleep_wake_source(q.wake_intid);
	}
	q.wake_ready = true;
	say("bt-qca6490: wake: GPIO %u -> PDC pin %u (version %#x) -> GIC %u\n", q.wake_pin, q.wake_pdc,
	    q.pdc_version, q.wake_intid);
	return true;
}

static bool
pdc_set_wake_locked(bool on)
{
	uint32_t level = PDC_EDGE_FALLING;      /* (the PDC gives the GIC a rising edge for it) */

	if (pdc == 0 || !q.pdc_saved) {
		return false;
	}
	if (on && q.pdc_version >= PDC_V3_2) {
		level |= 8u;
	}
	pdc_wr(PDC_CFG(q.wake_pdc), level);
	if (q.pdc_version < PDC_V3_2) {
		uint32_t bank = pdc_rd(PDC_BANK(q.wake_pdc));
		uint32_t bit = PDC_BIT(q.wake_pdc);

		if (on) {
			bank |= bit;
		} else {
			bank &= ~bit;
		}
		pdc_wr(PDC_BANK(q.wake_pdc), bank);
	}
	if ((pdc_rd(PDC_CFG(q.wake_pdc)) & 0xfu) != level) {
		return false;
	}
	if (q.pdc_version < PDC_V3_2) {
		bool bit = (pdc_rd(PDC_BANK(q.wake_pdc)) & PDC_BIT(q.wake_pdc)) != 0;

		if (bit != on) {
			return false;
		}
	}
	return true;
}

static void
wake_pin_intr_off_locked(void)
{
	if (!q.wake_intr_saved) {
		return;
	}
	wr(Q_INTR_CFG(q.wake_pin), q.saved_wake_intr & ~INTR_ENABLE);
	wr(Q_INTR_STATUS(q.wake_pin), 0);
}

static void
wake_pin_intr_restore_locked(void)
{
	if (!q.wake_intr_saved) {
		return;
	}
	wr(Q_INTR_CFG(q.wake_pin), q.saved_wake_intr);
	wr(Q_INTR_STATUS(q.wake_pin), 0);
}

/*
 * Both directions asleep and every condition satisfied: arm the PDC pin for the wake byte's falling edge and verify it,
 * stop the RX command, mux RX to a GPIO input, then clear only the GCC vote bits this driver added. If any step of the
 * wake path fails, nothing is gated and the clocks stay on.
 */
static bool
maybe_gate_locked(void)
{
	if (!q.powered || !q.ibs_enabled || q.clocks_gated) {
		return false;
	}
	if (q.host_awake || q.ctrl_awake || q.rx_partial || q.tx_active || q.ring_count != 0) {
		return false;
	}
	if (q.votes_added == 0) {
		if (!q.no_gate_said) {
			say("bt-qca6490: ibs: the GCC vote bits were the boot chain's; clocks left on\n");
			q.no_gate_said = true;
		}
		return false;
	}
	if (!q.wake_ready && !wake_setup_locked()) {
		return false;
	}
	if (!q.wake_irq_attached) {
		return false;
	}
	/* listen for the controller's wake first: one that comes from here on is kept by the GIC, whatever happens to its byte */
	wake_pin_intr_off_locked();
	if (!pdc_set_wake_locked(true)) {
		if (!q.wake_failed) {
			say("bt-qca6490: ibs: the PDC did not take its wake pin; UART clocks left on\n");
		}
		q.wake_failed = true;
		q.wake_ready = false;
		return false;
	}
	gic_v3_spi_clear_pending(q.wake_intid);
	/* (for kern.hakios.bt_ibs: the pin controller notes whether the line falls while the clocks are off, no interrupt from it) */
	wr(Q_INTR_CFG(q.wake_pin), INTR_NOTE_FALLS | (7u << 5));
	wr(Q_INTR_STATUS(q.wake_pin), 0);
	sleep_us(10);                           /* (a byte that was on its way: 3.3 us at 3 Mbaud) */
	if (rd(QSE(SE_GENI_RX_FIFO_STATUS)) & 0x1ffffffu) {
		(void)pdc_set_wake_locked(false);
		return false;                   /* taken as any other byte */
	}
	/*
	 * The controller may send while the clocks are off (Android's msm_geni_serial.c, for in-band sleep): with no read running the
	 * engine says "not ready" on RTS, and a controller with something to report then waits, awake, unable to send its WAKE_IND.
	 */
	wr(QSE(SE_UART_MANUAL_RFR), SE_MANUAL_RFR_EN | SE_RFR_READY);
	/* stop the read, drop what is left in the FIFO */
	s_stop_command_locked();
	for (unsigned i = 0; i < 256 && (rd(QSE(SE_GENI_RX_FIFO_STATUS)) & 0x1ffffffu); i++) {
		(void)rd(QSE(SE_GENI_RX_FIFO));
	}
	wr(QSE(SE_GENI_S_IRQ_CLEAR), 0xffffffff);
	ring_reset_locked();
	wake_pin_program_sleep();
	gcc_vote_wr(q.vote_register, gcc_vote_rd(q.vote_register) & ~q.votes_added);
	if (q.uart_irq_attached) {
		gic_v3_spi_mask(q.uart_intid);
	}
	q.wake_rang = false;
	gic_v3_spi_unmask(q.wake_intid);
	q.clocks_gated = true;
	q.gate_count++;
	if (q.gate_count <= 4) {
		say("bt-qca6490: ibs: both sides asleep; UART clocks gated (votes %#x cleared), wake GIC %u\n",
		    q.votes_added, q.wake_intid);
	}
	return true;
}

static void
exit_gate_locked(bool controller_woke)
{
	if (!q.clocks_gated) {
		q.wake_rang = false;
		return;
	}
	if (q.wake_irq_attached) {
		gic_v3_spi_mask(q.wake_intid);
		/* (a wake whose interrupt nobody has taken yet: after a system sleep, or at the moment the host itself sends) */
		if (gic_v3_spi_bits(q.wake_intid) & 2u) {
			controller_woke = true;
		}
	}
	gcc_vote_wr(q.vote_register, gcc_vote_rd(q.vote_register) | q.votes_added);
	(void)branch_ready(GCC_CORE_CBCR, false, 500);
	(void)branch_ready(GCC_CORE2X_CBCR, false, 500);
	(void)branch_ready(q.clocks[0], true, 500);
	(void)branch_ready(q.clocks[1], true, 500);
	(void)branch_ready(q.clocks[2], false, 500);
	(void)pdc_set_wake_locked(false);
	gic_v3_spi_clear_pending(q.wake_intid);
	if (rd(Q_INTR_STATUS(q.wake_pin)) & 1u) {
		q.pin_falls++;
	}
	wake_pin_program_active();
	wake_pin_intr_off_locked();
	if (controller_woke) {
		sleep_us(300);          /* let the controller's in-flight WAKE_IND finish before RX restarts */
	}
	uart_restart_rx_locked();
	wr(QSE(SE_UART_MANUAL_RFR), 0);         /* RTS follows the read and its FIFO again */
	q.clocks_gated = false;
	q.wake_acked_pending = false;
	if (controller_woke) {
		uint8_t ack = IBS_WAKE_ACK;

		q.ctrl_awake = true;
		q.wake_rang = false;
		q.ibs_wakes++;
		if (q.gate_wakes++ < 4) {
			say("bt-qca6490: ibs: controller woke the system; UART restored, WAKE_ACK sent\n");
		}
		if (uart_transmit_locked(&ack, 1) != 0) {
			say("bt-qca6490: ibs: the WAKE_ACK did not go out\n");
		}
	} else {
		q.wake_rang = false;
		if (q.gate_count <= 4) {
			say("bt-qca6490: ibs: UART restored\n");
		}
	}
}

static bool
ibs_handle_locked(uint8_t byte)
{
	switch (byte) {
	case IBS_SLEEP_IND:
		q.ctrl_awake = false;
		q.ibs_sleeps++;
		if (q.ibs_sleeps <= 4) {
			say("bt-qca6490: ibs: controller SLEEP_IND\n");
		}
		return true;
	case IBS_WAKE_IND:
		if (q.clocks_gated) {
			exit_gate_locked(true);
			return true;
		}
		q.ctrl_awake = true;
		q.ibs_wakes++;
		{
			uint8_t ack = IBS_WAKE_ACK;

			if (uart_transmit_locked(&ack, 1) != 0) {
				say("bt-qca6490: ibs: the WAKE_ACK to the controller's WAKE_IND did not go out\n");
			}
		}
		if (q.ibs_wakes <= 4) {
			say("bt-qca6490: ibs: controller WAKE_IND answered\n");
		}
		return true;
	case IBS_WAKE_ACK:
		q.ctrl_awake = true;
		return true;
	default:
		return false;
	}
}

static bool
wait_wake_ack_locked(uint32_t ms)
{
	uint64_t deadline = now_us() + (uint64_t)ms * 1000ull;

	for (;;) {
		rx_drain_locked();
		while (q.ring_count > 0) {
			uint8_t byte = q.ring[q.ring_tail];

			if (byte == IBS_WAKE_ACK) {
				(void)ring_get_locked();
				q.ctrl_awake = true;
				return true;
			}
			if (byte == IBS_WAKE_IND) {
				uint8_t ack = IBS_WAKE_ACK;

				(void)ring_get_locked();
				q.ctrl_awake = true;
				(void)uart_transmit_locked(&ack, 1);
				continue;
			}
			if (byte == IBS_SLEEP_IND) {
				(void)ring_get_locked();
				q.ctrl_awake = false;
				continue;
			}
			break;                  /* an H4 packet: leave it for receive */
		}
		if (now_us() >= deadline) {
			return false;
		}
		bt_sleep_ms(1);
	}
}

/* Host TX while either direction is asleep: restore the UART if gated, WAKE_IND, WAKE_ACK (3 x 100 ms). */
static int
host_wake_for_tx_locked(void)
{
	int error;

	if (q.clocks_gated) {
		bool woke = q.wake_rang;

		exit_gate_locked(woke);
		if (!q.powered) {
			return EIO;
		}
	}
	if (q.host_awake && q.ctrl_awake) {
		return 0;
	}
	for (unsigned tries = 0; tries < IBS_WAKE_TRIES; tries++) {
		uint8_t wake = IBS_WAKE_IND;

		error = uart_transmit_locked(&wake, 1);
		if (error) {
			if (tries + 1 == IBS_WAKE_TRIES) {
				return error;
			}
			continue;
		}
		q.ibs_tries++;
		if (wait_wake_ack_locked(IBS_WAKE_RETRANS_MS)) {
			q.host_awake = true;
			q.ctrl_awake = true;
			q.last_host_tx_us = now_us();
			q.ibs_host_sleeps++;
			if (q.ibs_host_sleeps <= 4) {
				say("bt-qca6490: ibs: host wake (WAKE_IND -> WAKE_ACK) ok\n");
			}
			return 0;
		}
	}
	if (q.ibs_timeouts++ < 4) {
		say("bt-qca6490: ibs: no WAKE_ACK after %u x %u ms; the packet goes out anyway\n", IBS_WAKE_TRIES,
		    IBS_WAKE_RETRANS_MS);
	}
	q.host_awake = true;
	q.ctrl_awake = true;
	q.last_host_tx_us = now_us();
	return 0;
}

static void
maybe_host_sleep_locked(void)
{
	uint8_t sleep = IBS_SLEEP_IND;

	if (!q.powered || !q.ibs_enabled || q.clocks_gated || q.tx_active) {
		return;
	}
	if (!q.host_awake) {
		return;
	}
	if (now_us() - q.last_host_tx_us < (uint64_t)IBS_TX_IDLE_MS * 1000ull) {
		return;
	}
	if (uart_transmit_locked(&sleep, 1) != 0) {
		return;
	}
	q.host_awake = false;
	q.last_host_tx_us = now_us();
	q.ibs_sleeps++;
	if (q.ibs_sleeps <= 4) {
		say("bt-qca6490: ibs: host SLEEP_IND after %u ms of TX idle\n", IBS_TX_IDLE_MS);
	}
	if (!q.ctrl_awake) {
		(void)maybe_gate_locked();
	}
}

static bool
wait_for_ctrl_sleep_locked(uint32_t ms)
{
	uint64_t deadline = now_us() + (uint64_t)ms * 1000ull;

	for (;;) {
		rx_drain_locked();
		while (q.ring_count > 0) {
			uint8_t byte = q.ring[q.ring_tail];

			if (byte != IBS_SLEEP_IND && byte != IBS_WAKE_IND && byte != IBS_WAKE_ACK) {
				return false;           /* an H4 packet: the controller is awake */
			}
			(void)ring_get_locked();
			(void)ibs_handle_locked(byte);
			if (byte == IBS_SLEEP_IND && !q.ctrl_awake) {
				return true;
			}
		}
		if (!q.ctrl_awake) {
			return true;
		}
		if (now_us() >= deadline) {
			return false;
		}
		bt_sleep_ms(1);
	}
}

/* A byte from the controller at a packet boundary: from the ring, else waits (interrupt-driven after bring-up). */
static bool
rx_get_byte_locked(uint8_t *byte, uint64_t deadline, bool first)
{
	for (;;) {
		if (!q.powered || q.suspended) {
			return false;
		}
		if (q.clocks_gated) {
			if (q.wake_rang) {
				exit_gate_locked(true);
				continue;
			}
			if (first && q.kicked) {
				return false;
			}
		} else {
			rx_drain_locked();
			if (q.ring_count > 0) {
				*byte = ring_get_locked();
				return true;
			}
			if (first && q.kicked) {
				return false;
			}
			if (first && maybe_gate_locked()) {
				continue;
			}
		}
		{
			uint64_t now = now_us();
			uint64_t at;
			bool gated;

			if (now >= deadline) {
				return false;
			}
			if (!q.uart_irq_attached || leaving) {
				sleep_us(100);
				continue;
			}
			nanoseconds_to_absolutetime((deadline - now) * 1000ull, &at);
			assert_wait_deadline((event_t)&q_event, THREAD_UNINT, mach_absolute_time() + at);
			gated = q.clocks_gated;
			if (gated) {
				gic_v3_spi_unmask(q.wake_intid);
			} else {
				gic_v3_spi_unmask(q.uart_intid);
			}
			if (!q.powered || q.suspended || (gated != q.clocks_gated) ||
			    (!gated && q.ring_count > 0) || (gated && q.wake_rang) ||
			    (first && q.kicked)) {
				if (gated) {
					gic_v3_spi_mask(q.wake_intid);
				} else {
					gic_v3_spi_mask(q.uart_intid);
				}
				clear_wait(current_thread(), THREAD_AWAKENED);
				continue;
			}
			lck_mtx_unlock(&bt_qca_lock);
			thread_block(THREAD_CONTINUE_NULL);
			lck_mtx_lock(&bt_qca_lock);
			if (gated) {
				gic_v3_spi_mask(q.wake_intid);
			} else {
				gic_v3_spi_mask(q.uart_intid);
			}
		}
	}
}

static int
out_of_step_locked(void)
{
	q.rx_partial = false;
	say("bt-qca6490: h4: out of step with the controller; RX restarted\n");
	if (q.powered && !q.clocks_gated) {
		uart_restart_rx_locked();
	}
	q.kicked = false;
	lck_mtx_unlock(&bt_qca_lock);
	return -1;
}

static int
controller_send(const uint8_t *h4, unsigned length)
{
	unsigned header;
	uint8_t type;
	int error;

	lck_mtx_lock(&bt_qca_lock);
	if (!q.powered || leaving) {
		lck_mtx_unlock(&bt_qca_lock);
		return EIO;
	}
	if (q.tx_lost) {
		lck_mtx_unlock(&bt_qca_lock);
		return EIO;
	}
	if (length < 4 || length > BT_H4_MOST) {
		lck_mtx_unlock(&bt_qca_lock);
		return EINVAL;
	}
	type = h4[0];
	switch (type) {
	case BT_H4_COMMAND:
	case BT_H4_SCO:
		header = 4;
		break;
	case BT_H4_ACL:
	case BT_H4_ISO:
		header = 5;
		break;
	default:
		lck_mtx_unlock(&bt_qca_lock);
		return EINVAL;
	}
	if (length < header || bt_h4_length(h4, header) != length) {
		lck_mtx_unlock(&bt_qca_lock);
		return EINVAL;
	}
	if (q.clocks_gated || !q.host_awake || !q.ctrl_awake) {
		error = host_wake_for_tx_locked();
		if (error) {
			q.tx_lost = true;
			lck_mtx_unlock(&bt_qca_lock);
			return EIO;
		}
	}
	error = uart_transmit_locked(h4, length);
	if (error) {
		q.tx_lost = true;
		say("bt-qca6490: h4: a packet of %u bytes went out in part or not at all: sending nothing more\n", length);
		lck_mtx_unlock(&bt_qca_lock);
		return EIO;
	}
	q.last_host_tx_us = now_us();
	lck_mtx_unlock(&bt_qca_lock);
	return 0;
}

static int
controller_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t deadline;
	unsigned have, length = 0, header;

	if (room < 5) {
		return 0;
	}
	lck_mtx_lock(&bt_qca_lock);
	if (!q.powered) {
		lck_mtx_unlock(&bt_qca_lock);
		return 0;
	}
	deadline = now_us() + (uint64_t)wait_ms * 1000ull;
	for (;;) {
		if (!q.powered) {
			lck_mtx_unlock(&bt_qca_lock);
			return 0;
		}
		if (q.suspended) {
			lck_mtx_unlock(&bt_qca_lock);
			return 0;
		}
		if (!rx_get_byte_locked(&h4[0], deadline, true)) {
			bool was_kicked = q.kicked;

			q.kicked = false;
			if (!was_kicked && wait_ms != 0 && now_us() >= deadline) {
				maybe_host_sleep_locked();
			}
			lck_mtx_unlock(&bt_qca_lock);
			return 0;
		}
		if (ibs_handle_locked(h4[0])) {
			continue;
		}
		break;
	}
	have = 1;
	header = h4[0] == BT_H4_EVENT ? 3u : h4[0] == BT_H4_SCO ? 4u :
	    (h4[0] == BT_H4_ACL || h4[0] == BT_H4_ISO) ? 5u : 0u;
	if (header == 0) {
		if (q.garbage++ < 4) {
			say("bt-qca6490: h4: byte %#x from the controller where a packet was to begin\n", h4[0]);
		}
		return out_of_step_locked();
	}
	q.rx_partial = true;
	deadline = now_us() + 200000ull;
	while (have < header || have < (length = bt_h4_length(h4, have))) {
		if (length > room) {
			say("bt-qca6490: h4: a packet of %u bytes from the controller, room for %u\n", length, room);
			return out_of_step_locked();
		}
		if (!rx_get_byte_locked(&h4[have], deadline, false)) {
			q.rx_partial = false;
			if (!q.powered || q.suspended) {
				lck_mtx_unlock(&bt_qca_lock);
				return 0;
			}
			say("bt-qca6490: h4: a packet from the controller cut short after %u bytes\n", have);
			return out_of_step_locked();
		}
		have++;
	}
	q.rx_partial = false;
	lck_mtx_unlock(&bt_qca_lock);
	return (int)have;
}

/* ---- power: the radio, the UART, the boot, and the runtime callbacks ------------------------------------------ */

static int
link_bring_up_locked(bool identify_only)
{
	const struct hakios_board *board = hakios_board();
	int error;
	unsigned dropped;

	q.ibs_enabled = false;
	q.host_awake = true;
	q.ctrl_awake = true;
	q.clocks_gated = false;
	q.tx_lost = false;
	q.rx_partial = false;
	q.tx_active = false;
	q.kicked = false;
	q.boot_mode = false;
	q.uart_active = false;
	q.radio_attempted = false;
	q.radio_owned = false;
	q.wake_rang = false;
	q.wake_acked_pending = false;
	ring_reset_locked();
	if (q.uart_irq_attached) {
		gic_v3_spi_mask(q.uart_intid);
	}
	if (q.wake_irq_attached) {
		gic_v3_spi_mask(q.wake_intid);
	}

	if (!q.bcm_voted) {
		if (bcm_vote_all_locked()) {
			q.bcm_voted = true;
		}
	}
	if (!q.votes_computed) {
		uint32_t before = gcc_vote_rd(q.vote_register);

		q.votes_added = q.votes_want & ~before;
		q.votes_computed = true;
		say("bt-qca6490: clocks: GCC vote %#x -> %#x (bits added %#x)\n", before, before | q.votes_want,
		    q.votes_added);
	}
	gcc_vote_wr(q.vote_register, gcc_vote_rd(q.vote_register) | q.votes_added);
	if (!branch_ready(GCC_CORE_CBCR, false, 500) || !branch_ready(GCC_CORE2X_CBCR, false, 500) ||
	    !branch_ready(q.clocks[0], true, 500) || !branch_ready(q.clocks[1], true, 500)) {
		say("bt-qca6490: clocks: QUP2 core/AHB clocks do not run (core %#x core_2x %#x m_ahb %#x s_ahb %#x) "
		    "FAILED\n", gcc_qup_rd(GCC_CORE_CBCR), gcc_qup_rd(GCC_CORE2X_CBCR), gcc_qup_rd(q.clocks[0]),
		    gcc_qup_rd(q.clocks[1]));
		return EIO;
	}
	q.clocks_up = true;
	q.qup_ver = rd(QGUP(QUP_HW_VER));
	q.sampling = q.qup_ver >= 0x20050000u ? 16u : 32u;
	q.dfs = (gcc_qup_rd(q.clock_source + RCG_DFSR) & 1u) != 0;
	q.levels = 0;
	if (q.dfs) {
		for (uint32_t l = 0; l < RCG_LEVELS; l++) {
			uint32_t cfg = gcc_qup_rd(q.clock_source + RCG_PERF_DFSR(l));

			q.level_hz[l] = rcg_rate(cfg, gcc_qup_rd(q.clock_source + RCG_PERF_M_DFSR(l)),
			    gcc_qup_rd(q.clock_source + RCG_PERF_N_DFSR(l)));
			q.levels++;
		}
	}
	if (!geni_check_locked()) {
		return ENODEV;
	}
	error = select_baud_locked(115200);
	if (error) {
		return error;
	}
	if (!branch_ready(q.clocks[2], false, 500)) {
		say("bt-qca6490: clocks: the S5 branch stays off (%#x) FAILED\n", gcc_qup_rd(q.clocks[2]));
		return EIO;
	}
	say("bt-qca6490: clocks: GCC vote %#x, branches ok, %s, SE5 at %llu Hz\n", gcc_vote_rd(q.vote_register),
	    q.dfs ? "DFS on" : "DFS off", (unsigned long long)q.source_hz);

	/* Pins and FIFO UART are set up while the controller is still off, as btpower/0330 do: RX can then catch
	 * the power-up break and the drain after BT_EN rises clears it before the first HCI command. */
	q.uart_active = true;                   /* (cleanup aborts the SE even if programming stops halfway) */
	error = uart_program_locked(115200);
	if (error) {
		say("bt-qca6490: uart: FAILED (%d)\n", error);
		return error;
	}
	q.radio_attempted = true;
	error = hakios_radio_up(HAKIOS_RADIO_BT);
	if (error) {
		say("bt-qca6490: power: BT up via the shared radio FAILED (%d)\n", error);
		return error;
	}
	q.radio_owned = true;
	say("bt-qca6490: power: BT enabled through the shared radio (SW_CTRL %u)\n",
	    (unsigned)(rd(GPIO_IO(board->bluetooth.sw_ctrl)) & 1u));

	dropped = drain_idle_locked(50);
	say("bt-qca6490: uart: %u stray bytes drained after BT_EN, RX restarted cleanly\n", dropped);
	uart_restart_rx_locked();
	q.boot_mode = true;
	error = hci_boot_locked();
	q.boot_mode = false;
	if (error) {
		say("bt-qca6490: hci: FAILED (%d)\n", error);
		return error;
	}
	if (identify_only) {
		return 0;
	}
	return 0;
}

static int
do_power_off_locked(void)
{
	int error, result = 0;

	if (!q.prepared) {
		return 0;
	}
	q.powered = false;                      /* (what is being powered down is not to be woken by the suspend hook) */
	hakios_bt_state = 0;
	if (q.clocks_gated) {
		exit_gate_locked(false);
	}
	if (q.uart_irq_attached) {
		gic_v3_spi_mask(q.uart_intid);
	}
	if (q.wake_irq_attached) {
		gic_v3_spi_mask(q.wake_intid);
	}
	if (q.clocks_up && q.uart_active) {
		wr(QSE(SE_GENI_M_CMD_CTRL), CMD_CTRL_ABORT);
		wr(QSE(SE_GENI_S_CMD_CTRL), CMD_CTRL_ABORT);
		for (unsigned i = 0; i < 1000 && (rd(QSE(SE_GENI_STATUS)) & 0x1001u); i++) {
			sleep_us(10);
		}
		wr(QSE(SE_GENI_M_IRQ_EN), 0);
		wr(QSE(SE_GENI_S_IRQ_EN), 0);
		wr(QSE(SE_IRQ_EN), 0);
		wr(QSE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
		wr(QSE(SE_GENI_S_IRQ_CLEAR), 0xffffffff);
		q.uart_active = false;
	}
	if (pdc != 0 && q.pdc_saved) {
		(void)pdc_set_wake_locked(false);       /* left disabled while BT is off */
	}
	if (q.wake_intr_saved) {
		wake_pin_intr_off_locked();
	}
	pins_restore_baseline();
	if (q.clocks_up) {
		if (q.clk_sel_saved) {
			wr(QSE(SE_GENI_CLK_SEL), q.saved_clk_sel);
		}
		rcg_restore_locked();
	}
	if (q.votes_computed && q.votes_added != 0) {
		gcc_vote_wr(q.vote_register, gcc_vote_rd(q.vote_register) & ~q.votes_added);
	}
	q.clocks_up = false;
	if (q.bcm_voted && hakios_board_has(HAKIOS_HAS_SOC_SLEEP) && hakios_rpmh_bw != NULL) {
		/* the QUP core vote given back with the radio (where it was sent alone, it stays as before) */
		const struct hakios_board *bb = hakios_board();

		for (unsigned i = 0; i < bb->bluetooth.bus_vote_count && i < 3; i++) {
			if (bb->bluetooth.bus_votes[i] != NULL && bb->bluetooth.bus_votes[i][0] != 0) {
				(void)hakios_rpmh_bw(HAKIOS_RPMH_BT, bb->bluetooth.bus_votes[i], 0, 0);
			}
		}
		q.bcm_voted = false;
	}
	if (q.radio_owned || q.radio_attempted) {
		error = hakios_radio_down(HAKIOS_RADIO_BT);
		if (error) {
			say("bt-qca6490: power: radio down reported %d\n", error);
			result = error;
		}
	}
	q.radio_owned = false;
	q.radio_attempted = false;
	q.ibs_enabled = false;
	q.clocks_gated = false;
	q.host_awake = true;
	q.ctrl_awake = true;
	q.tx_lost = false;
	q.kicked = false;
	q.rx_partial = false;
	q.tx_active = false;
	q.boot_mode = false;
	q.suspended = false;
	q.wake_rang = false;
	q.wake_acked_pending = false;
	ring_reset_locked();
	return result;
}

/* The driver is done for this boot: put back the PDC pin and the wake pin's interrupt as found, and detach. */
static void
final_cleanup_locked(void)
{
	do_power_off_locked();
	if (q.uart_irq_attached) {
		gic_v3_spi_detach(q.uart_intid);
		q.uart_irq_attached = false;
	}
	if (q.wake_irq_attached) {
		gic_v3_spi_detach(q.wake_intid);
		q.wake_irq_attached = false;
	}
	if (pdc != 0 && q.pdc_saved) {
		pdc_wr(PDC_CFG(q.wake_pdc), q.saved_pdc_cfg);
		if (q.pdc_version < PDC_V3_2) {
			uint32_t bank = pdc_rd(PDC_BANK(q.wake_pdc));
			uint32_t bit = PDC_BIT(q.wake_pdc);

			if (q.saved_pdc_bank & bit) {
				bank |= bit;
			} else {
				bank &= ~bit;
			}
			pdc_wr(PDC_BANK(q.wake_pdc), bank);
		}
	}
	if (q.wake_intr_saved) {
		wake_pin_intr_restore_locked();
	}
	q.pdc_saved = false;
	q.wake_intr_saved = false;
	q.wake_ready = false;
	q.wake_failed = false;
}

static int
do_power_on_locked(void)
{
	int error;

	hakios_bt_state = 1;
	q.wake_failed = false;
	error = link_bring_up_locked(false);
	if (error) {
		say("bt-qca6490: bring-up FAILED (%d); BT powered down\n", error);
		do_power_off_locked();
		hakios_bt_state = -1;
		return error;
	}
	if (!q.uart_irq_attached) {
		if (gic_v3_spi_attach(q.uart_intid, false, uart_interrupt, NULL) != KERN_SUCCESS) {
			say("bt-qca6490: h4: the UART interrupt (%u) could not be had; FAILED\n", q.uart_intid);
			do_power_off_locked();
			hakios_bt_state = -1;
			return EIO;
		}
		q.uart_irq_attached = true;
	}
	gic_v3_spi_mask(q.uart_intid);
	(void)wake_setup_locked();
	if (q.wake_irq_attached) {
		gic_v3_spi_mask(q.wake_intid);
	} else {
		q.wake_ready = false;
	}
	q.powered = true;
	q.host_awake = true;
	q.ctrl_awake = true;
	q.last_host_tx_us = now_us();
	q.tx_lost = false;
	q.kicked = false;
	q.rx_partial = false;
	q.tx_active = false;
	q.boot_mode = false;
	q.suspended = false;
	q.wake_rang = false;
	q.wake_acked_pending = false;
	hakios_bt_state = 2;
	say("bt-qca6490: h4: ready at %u baud\n", q.baud);
	return 0;
}

static int
controller_power_off(void)
{
	int error;

	lck_mtx_lock(&bt_qca_lock);
	error = do_power_off_locked();
	hakios_bt_state = 0;
	lck_mtx_unlock(&bt_qca_lock);
	return error;
}

static int
controller_power_on(void)
{
	int error;

	lck_mtx_lock(&bt_qca_lock);
	if (q.powered) {
		lck_mtx_unlock(&bt_qca_lock);
		return 0;
	}
	error = do_power_on_locked();
	lck_mtx_unlock(&bt_qca_lock);
	return error;
}

static int
controller_reset(void)
{
	int error;

	lck_mtx_lock(&bt_qca_lock);
	do_power_off_locked();
	error = do_power_on_locked();
	lck_mtx_unlock(&bt_qca_lock);
	return error;
}

static void
controller_wake(void)
{
	lck_mtx_lock(&bt_qca_lock);
	if (q.powered && (q.clocks_gated || !q.host_awake || !q.ctrl_awake)) {
		(void)host_wake_for_tx_locked();
	}
	lck_mtx_unlock(&bt_qca_lock);
}

static bool
controller_asleep(void)
{
	bool asleep;

	lck_mtx_lock(&bt_qca_lock);
	asleep = q.powered && q.ibs_enabled && !q.host_awake && !q.ctrl_awake;
	lck_mtx_unlock(&bt_qca_lock);
	return asleep;
}

static const struct board_bt_controller qca6490 = {
	.name = "the QCA6490's Bluetooth",
	.send = controller_send,
	.receive = controller_receive,
	.kick = controller_kick,
	.power_off = controller_power_off,
	.power_on = controller_power_on,
	.reset = controller_reset,
	.wake = controller_wake,
	.asleep = controller_asleep,
};

/* ---- bring-up thread, init, system sleep and quiesce ---------------------------------------------------------- */

static int
map_blocks_locked(void)
{
	const struct hakios_board *board = hakios_board();
	const struct hakios_board *b = board;

	if (!hakios_board_has(HAKIOS_HAS_BLUETOOTH_QCA6490)) {
		return ENOENT;
	}
	if (b->bluetooth.serial_engine == 0 || b->bluetooth.wrapper == 0 || b->clocks.gcc == 0 || b->pins.tlmm == 0 ||
	    b->rpmh.cmd_db == 0 || b->rpmh.rsc == 0) {
		say("bt-qca6490: the SoC file names no UART engine, wrapper, GCC, TLMM, command database or RPMh sequencer\n");
		return ENODEV;
	}
	q.clock_source = b->bluetooth.clock_source;
	q.vote_register = b->bluetooth.vote_register;
	for (unsigned i = 0; i < 3; i++) {
		q.clocks[i] = b->bluetooth.clocks[i];
	}
	q.votes_want = 0;
	for (unsigned i = 0; i < 5; i++) {
		unsigned bit = b->bluetooth.votes[i];

		if (bit > 31) {
			return EINVAL;
		}
		q.votes_want |= 1u << bit;
	}
	for (unsigned i = 0; i < 4; i++) {
		q.pins[i] = b->bluetooth.uart_pins[i];
	}
	q.uart_function = b->bluetooth.uart_function;
	q.sw_ctrl = b->bluetooth.sw_ctrl;
	q.uart_intid = b->bluetooth.interrupt;
	q.wake_intid = b->bluetooth.wake_intid;
	q.wake_pin = (uint32_t)(int32_t)b->bluetooth.wake_pin;
	q.wake_pdc = b->bluetooth.wake_pdc;
	if (q.clock_source < GCC_QUP_WIN || (uint64_t)q.clock_source + 0xc0u > (uint64_t)GCC_QUP_WIN + GCC_QUP_WIN_SIZE ||
	    q.clocks[0] < GCC_QUP_WIN || q.clocks[0] >= GCC_QUP_WIN + GCC_QUP_WIN_SIZE ||
	    q.clocks[1] < GCC_QUP_WIN || q.clocks[1] >= GCC_QUP_WIN + GCC_QUP_WIN_SIZE ||
	    q.clocks[2] < GCC_QUP_WIN || q.clocks[2] >= GCC_QUP_WIN + GCC_QUP_WIN_SIZE ||
	    q.vote_register < GCC_VOTE_WIN || q.vote_register >= GCC_VOTE_WIN + GCC_VOTE_WIN_SIZE ||
	    q.uart_intid < 32 || q.uart_intid >= 1020) {
		say("bt-qca6490: the board's bluetooth { } offsets are outside the mapped GCC windows or its INTID is bad\n");
		return EINVAL;
	}
	se = ml_io_map(b->bluetooth.serial_engine, SE_SIZE);
	qup = ml_io_map(b->bluetooth.wrapper, QUP_SIZE);
	gcc_qup = ml_io_map(b->clocks.gcc + GCC_QUP_WIN, GCC_QUP_WIN_SIZE);
	gcc_vote = ml_io_map(b->clocks.gcc + GCC_VOTE_WIN, GCC_VOTE_WIN_SIZE);
	tlmm = ml_io_map(b->pins.tlmm, TLMM_MAP_SIZE);
	cmd_db_size = b->rpmh.cmd_db_size ? b->rpmh.cmd_db_size : 0x20000u;
	cmd_db = ml_io_map_wcomb(b->rpmh.cmd_db, cmd_db_size);
	rsc = ml_io_map(b->rpmh.rsc, RSC_SIZE);
	if (b->pins.pdc != 0 && b->bluetooth.wake_pdc != 0 && b->bluetooth.wake_intid != 0) {
		pdc = ml_io_map(b->pins.pdc, PDC_SIZE);
		if (b->pins.pdc_spi_cfg != 0) {
			pdc_spi_cfg = ml_io_map(b->pins.pdc_spi_cfg, PDC_SPI_CFG_SIZE);
		}
	}
	if (se == 0 || qup == 0 || gcc_qup == 0 || gcc_vote == 0 || tlmm == 0 || cmd_db == 0 || rsc == 0) {
		say("bt-qca6490: a block could not be mapped\n");
		return ENOMEM;
	}
	q.prepared = true;
	return 0;
}

/* bt=-1: what is there now, nothing written. */
static void
look_locked(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t vote = gcc_vote_rd(q.vote_register);

	say("bt-qca6490: look: board's bluetooth { } SE %#x, wrapper %#x, GCC vote %#x (want %#x), clocks %#x %#x %#x, "
	    "RCG %#x, pins %u %u %u %u (function %u), interrupt %u, wake pin %u PDC %u INTID %u\n",
	    board->bluetooth.serial_engine, board->bluetooth.wrapper, q.vote_register, q.votes_want, q.clocks[0],
	    q.clocks[1], q.clocks[2], q.clock_source, (unsigned)q.pins[0], (unsigned)q.pins[1], (unsigned)q.pins[2],
	    (unsigned)q.pins[3], (unsigned)q.uart_function,
	    q.uart_intid, q.wake_pin, q.wake_pdc, q.wake_intid);
	for (unsigned i = 0; i < 4; i++) {
		uint32_t cfg = rd(GPIO_CFG(q.pins[i]));

		say("bt-qca6490: look: gpio%u cfg %#x (function %u, pull %u, %u mA, %s), level %u\n", (unsigned)q.pins[i], cfg,
		    (cfg >> 2) & 15u, cfg & 3u, (((cfg >> 6) & 7u) + 1u) * 2u,
		    (cfg & (1u << 9)) ? "output" : "input", rd(GPIO_IO(q.pins[i])) & 1u);
	}
	{
		unsigned enable_pin = board->bluetooth.enable_gpio >= 0 ? (unsigned)board->bluetooth.enable_gpio : 0u;
		unsigned enable_level = board->bluetooth.enable_gpio >= 0 ? (rd(GPIO_IO(enable_pin)) & 1u) : 0u;

		say("bt-qca6490: look: SW_CTRL gpio%u level %u, BT_EN gpio%u level %u\n",
		    (unsigned)board->bluetooth.sw_ctrl, rd(GPIO_IO(board->bluetooth.sw_ctrl)) & 1u, enable_pin,
		    enable_level);
	}
	say("bt-qca6490: look: GCC vote %#x; core %#x core_2x %#x m_ahb %#x s_ahb %#x s5 %#x; RCG cmd %#x cfg %#x m %#x "
	    "n %#x d %#x DFSR %#x\n", vote, gcc_qup_rd(GCC_CORE_CBCR), gcc_qup_rd(GCC_CORE2X_CBCR),
	    gcc_qup_rd(q.clocks[0]), gcc_qup_rd(q.clocks[1]), gcc_qup_rd(q.clocks[2]),
	    gcc_qup_rd(q.clock_source), gcc_qup_rd(q.clock_source + RCG_CFG),
	    gcc_qup_rd(q.clock_source + RCG_M), gcc_qup_rd(q.clock_source + RCG_N),
	    gcc_qup_rd(q.clock_source + RCG_D), gcc_qup_rd(q.clock_source + RCG_DFSR));
	if (gcc_qup_rd(q.clock_source + RCG_DFSR) & 1u) {
		for (uint32_t l = 0; l < RCG_LEVELS; l++) {
			uint32_t cfg = gcc_qup_rd(q.clock_source + RCG_PERF_DFSR(l));
			uint64_t hz = rcg_rate(cfg, gcc_qup_rd(q.clock_source + RCG_PERF_M_DFSR(l)),
			    gcc_qup_rd(q.clock_source + RCG_PERF_N_DFSR(l)));

			say("bt-qca6490: look: DFS level %u: %llu Hz (cfg %#x)\n", l, (unsigned long long)hz, cfg);
		}
	}
	{
		unsigned count = board->bluetooth.bus_vote_count;

		if (count > 3) {
			count = 3;
		}
		for (unsigned i = 0; i < count; i++) {
			const char *name = board->bluetooth.bus_votes[i];
			const struct cmd_db_entry *entry = name != NULL ?
			    hakios_cmd_db_find((const struct cmd_db_header *)cmd_db, cmd_db_size, name, CMD_DB_BCM, NULL) :
			    NULL;

			say("bt-qca6490: look: BCM %s: %s\n", name != NULL ? name : "(none)",
			    entry != NULL ? "in the command database" : "not found");
		}
	}
	if (branch_ready(GCC_CORE_CBCR, false, 0) && branch_ready(q.clocks[0], true, 0) &&
	    branch_ready(q.clocks[1], true, 0)) {
		say("bt-qca6490: look: QUP2 HW version %#x, SE5 FW revision %#x, status %#x\n", rd(QGUP(QUP_HW_VER)),
		    rd(QSE(GENI_FW_REVISION_RO)), rd(QSE(SE_GENI_STATUS)));
	} else {
		say("bt-qca6490: look: the QUP2 clocks are off; the SE5 registers are read once they are on\n");
	}
	say("bt-qca6490: look: firmware dir %s, rampatch %s, NVM prefix %s\n",
	    board->bluetooth.firmware != NULL ? board->bluetooth.firmware : "fw",
	    board->bluetooth.rampatch != NULL ? board->bluetooth.rampatch : "(derived)",
	    board->bluetooth.nvm_prefix != NULL ? board->bluetooth.nvm_prefix : "hpnv");
}

static void
bt_thread(__unused void *argument, __unused wait_result_t result)
{
	int error = 0;

	if (map_blocks_locked() != 0) {
		say("bt-qca6490: map FAILED\n");
		hakios_bt_state = -1;
		thread_terminate(current_thread());
		return;
	}
	if (q.level == -1) {
		look_locked();
		hakios_bt_state = 0;
		thread_terminate(current_thread());
		return;
	}
	error = link_bring_up_locked(q.level < 2);
	if (error) {
		say("bt-qca6490: bring-up FAILED (%d); BT powered down\n", error);
		final_cleanup_locked();
		hakios_bt_state = -1;
		thread_terminate(current_thread());
		return;
	}
	if (q.level < 2) {
		say("bt-qca6490: rom: identified (bt=1); powered down\n");
		final_cleanup_locked();
		hakios_bt_state = 3;
		thread_terminate(current_thread());
		return;
	}
	if (!q.uart_irq_attached) {
		if (gic_v3_spi_attach(q.uart_intid, false, uart_interrupt, NULL) != KERN_SUCCESS) {
			say("bt-qca6490: h4: the UART interrupt (%u) could not be had; FAILED\n", q.uart_intid);
			error = EIO;
			goto failed;
		}
		q.uart_irq_attached = true;
	}
	gic_v3_spi_mask(q.uart_intid);
	if (wake_setup_locked() && q.wake_irq_attached) {
		gic_v3_spi_mask(q.wake_intid);
	}
	q.powered = true;
	q.host_awake = true;
	q.ctrl_awake = true;
	q.last_host_tx_us = now_us();
	q.tx_lost = false;
	q.kicked = false;
	q.rx_partial = false;
	q.tx_active = false;
	q.boot_mode = false;
	q.suspended = false;
	q.wake_rang = false;
	q.wake_acked_pending = false;
	error = board_bt_start(&qca6490);
	if (error != 0) {
		say("bt-qca6490: h4: not handed to Darwin (%d); FAILED\n", error);
		goto failed;
	}
	hakios_bt_state = 2;
	say("bt-qca6490: h4: the controller is Darwin's at %u baud\n", q.baud);
	thread_terminate(current_thread());
	return;
failed:
	q.powered = false;
	final_cleanup_locked();
	hakios_bt_state = -1;
	thread_terminate(current_thread());
}

void
hakios_bt_qca6490_init(void)
{
	static bool started;
	thread_t thread;
	int bt_arg = 0;
	uint32_t value = 0;
	char nvm_arg[128];

	if (started) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_BLUETOOTH_QCA6490)) {
		return;
	}
	started = true;
	if (PE_parse_boot_argn("bt", &bt_arg, sizeof(bt_arg))) {
		if (bt_arg != -1 && bt_arg != 0 && bt_arg != 1 && bt_arg != 2) {
			say("bt-qca6490: bt=%d is not -1, 0, 1 or 2: nothing done\n", bt_arg);
			return;
		}
	} else {
		bt_arg = 2;                     /* (on by itself) */
	}
	if (bt_arg == 0) {
		say("bt-qca6490: bt=0: Bluetooth left off\n");
		return;
	}
	q.level = bt_arg;
	q.target_baud = 3000000;
	if (PE_parse_boot_argn("bt_baud", &value, sizeof(value))) {
		q.target_baud = value;
	}
	if (q.target_baud != 115200 && q.target_baud != 3000000) {
		say("bt-qca6490: bt_baud=%u is not supported (115200 or 3000000); FAILED\n", q.target_baud);
		hakios_bt_state = -1;
		return;
	}
	q.to_ms = 2000;
	value = 0;
	if (PE_parse_boot_argn("bt_to", &value, sizeof(value))) {
		q.to_ms = value;
	}
	if (q.to_ms < 50) {
		q.to_ms = 50;
	} else if (q.to_ms > 30000) {
		q.to_ms = 30000;
	}
	q.fw_wanted = true;
	value = 0;
	if (PE_parse_boot_argn("bt_fw", &value, sizeof(value))) {
		q.fw_wanted = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("bt_noflow", &value, sizeof(value))) {
		q.noflow = value != 0;
	}
	if (PE_parse_boot_arg_str("bt_nvm", nvm_arg, sizeof(nvm_arg)) && nvm_arg[0] != 0) {
		size_t length = strlen(nvm_arg);
		bool bad = length == 0 || length > 63;

		for (size_t i = 0; i < length && !bad; i++) {
			char c = nvm_arg[i];

			if (c == '/' || c == '\\') {
				bad = true;
			}
			if (c == '.' && i + 1 < length && nvm_arg[i + 1] == '.') {
				bad = true;
			}
		}
		if (bad) {
			say("bt-qca6490: bt_nvm is not a plain file name of the firmware directory; FAILED\n");
			hakios_bt_state = -1;
			return;
		}
		strlcpy(q.nvm_override, nvm_arg, sizeof(q.nvm_override));
		q.nvm_override_set = true;
	}
	say("bt-qca6490: init: bt=%d, bt_baud=%u, bt_fw=%u, bt_to=%u%s%s\n", q.level, q.target_baud, q.fw_wanted ? 1u : 0u,
	    q.to_ms, q.noflow ? ", no CTS" : "", q.nvm_override_set ? ", bt_nvm override" : "");
	hakios_bt_state = 1;
	if (kernel_thread_start(bt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		say("bt-qca6490: the bring-up thread could not start; FAILED\n");
		hakios_bt_state = -1;
	}
}

/*
 * One look of the suspend's, the UART free: the controller asked to sleep and the clocks gated. False, with nothing said
 * and the UART in use again, when the controller is awake still (a packet of its to be taken first) and there is time left.
 */
#define SUSPEND_WAIT_MS         500u
static bool
soc_suspend_locked(bool last)
{
	bool was_boot = q.boot_mode, done = true;

	q.boot_mode = true;             /* (polled: no interrupt waits while the system goes to sleep) */
	q.suspended = true;
	if (q.clocks_gated) {
		if (hakios_sleep_wake_source != NULL) {
			hakios_sleep_wake_source(q.wake_intid);
		}
		say("bt-qca6490: suspend: UART already gated\n");
	} else if (!q.ibs_enabled) {
		say("bt-qca6490: suspend: IBS is not enabled; UART left as it is\n");
	} else {
		if (q.host_awake) {
			uint8_t sleep = IBS_SLEEP_IND;

			if (uart_transmit_locked(&sleep, 1) == 0) {
				q.host_awake = false;
				q.last_host_tx_us = now_us();
			}
		}
		if (q.ctrl_awake) {
			(void)wait_for_ctrl_sleep_locked(200);
		}
		if (!q.host_awake && !q.ctrl_awake) {
			if (!q.wake_ready) {
				(void)wake_setup_locked();
			}
			if (maybe_gate_locked()) {
				if (q.uart_irq_attached) {
					gic_v3_spi_mask(q.uart_intid);
				}
				if (hakios_sleep_wake_source != NULL) {
					hakios_sleep_wake_source(q.wake_intid);
				}
				say("bt-qca6490: suspend: IBS asleep; UART clocks gated, wake GIC %u armed\n", q.wake_intid);
			} else {
				say("bt-qca6490: suspend: IBS asleep, UART clocks left on (no wake path)\n");
			}
		} else if (last) {
			say("bt-qca6490: suspend: the controller is awake; UART left as it is\n");
		} else {
			q.suspended = false;
			done = false;
		}
	}
	q.boot_mode = was_boot;
	return done;
}

/*
 * System sleep, in thread context on the boot processor with the other processors stopped, before the GIC is
 * masked (psci_idle.c's hakios_sleep_wait()). May sleep briefly. Asks the controller to sleep, waits for its
 * SLEEP_IND, and gates the UART clocks only when the PDC wake path is armed and safe.
 */
void
hakios_bt_qca6490_soc_suspend(void)
{
	uint64_t began, until, waited;

	if (!q.prepared || q.level <= 0 || !q.powered) {
		return;
	}
	board_bt_quiet(true);           /* (no advertising report wakes the phone: bt_host.c) */
	began = now_us();
	until = began + SUSPEND_WAIT_MS * 1000ull;
	/* If this sleep leaves the UART active (awake controller, transfer in progress, IBS disabled, or clocks not
	 * gated), its SPI must be a GIC wake source: gic_v3_sleep_mask() masks every SPI not returned by the wake
	 * predicate, which would stall Bluetooth for the whole sleep. The gated path also adds the PDC wake below. */
	if (q.uart_irq_attached) {
		if (hakios_sleep_wake_source != NULL) {
			hakios_sleep_wake_source(q.uart_intid);
		}
		gic_v3_spi_unmask(q.uart_intid);
	}
	/*
	 * Whoever uses the UART at this moment (a command of bluetoothd's for the sleep, its answer, a wake's exchange) is done
	 * in some ms, and runs while this thread waits. Left as it is, the UART holds its QUP clocks, and those the SoC out of
	 * CX collapse, for the whole sleep: a busy lock was given up at the first look, twice in 7 sleeps (2026-12-27).
	 */
	for (;;) {
		bool late = now_us() >= until;

		if (lck_mtx_try_lock(&bt_qca_lock)) {
			if (!q.powered || q.suspended) {
				lck_mtx_unlock(&bt_qca_lock);
				return;
			}
			if (!q.tx_active && !q.rx_partial) {
				if (soc_suspend_locked(late)) {
					waited = now_us() - began;
					lck_mtx_unlock(&bt_qca_lock);
					if (waited >= 1000) {
						say("bt-qca6490: suspend: after %llu ms of the UART's use\n", waited / 1000);
					}
					return;
				}
			} else if (late) {
				say("bt-qca6490: suspend: a transfer is in progress; UART left as it is\n");
				lck_mtx_unlock(&bt_qca_lock);
				return;
			}
			lck_mtx_unlock(&bt_qca_lock);
		} else if (late) {
			say("bt-qca6490: suspend: the UART state is busy; left as it is\n");
			return;
		}
		bt_sleep_ms(1);
	}
}

/*
 * After wakeup, in thread context before the other processors are brought back. Restores the RX pin, the clocks
 * and the RX command if the UART was gated, and answers a controller wake.
 */
void
hakios_bt_qca6490_soc_resume(void)
{
	if (!q.prepared || q.level <= 0) {
		return;
	}
	if (!lck_mtx_try_lock(&bt_qca_lock)) {
		/* (the UART was not gated, or a stopped processor holds its state; the next host send or wake restores it) */
		q.suspended = false;
		say("bt-qca6490: resume: the UART state is busy; restored on the next use\n");
		board_bt_quiet(false);
		return;
	}
	{
		bool woke = q.wake_rang;

		q.wake_rang = false;
		q.suspended = false;
		if (q.powered && q.clocks_gated) {
			bool was_boot = q.boot_mode;

			q.boot_mode = true;
			exit_gate_locked(woke);
			q.boot_mode = was_boot;
			say("bt-qca6490: resume: UART restored%s\n", woke ? ", WAKE_ACK sent to the controller" : "");
		}
	}
	lck_mtx_unlock(&bt_qca_lock);
	board_bt_quiet(false);
}

/*
 * Loader / panic handoff (loader_return.c), with interrupts off and the other processors stopped: no locks, no
 * sleeping. The UART is stopped, the pins and clocks are put back, and the shared radio's terminal quiesce lowers
 * BT_EN (it never touches WLAN/PERST from here).
 */
void
hakios_bt_qca6490_quiesce(void)
{
	if (!q.prepared || q.level <= 0) {
		return;
	}
	leaving = true;
	if (q.uart_irq_attached) {
		gic_v3_spi_mask(q.uart_intid);
	}
	if (q.wake_irq_attached) {
		gic_v3_spi_mask(q.wake_intid);
	}
	if (q.clocks_up && !q.clocks_gated && q.uart_active) {
		wr(QSE(SE_GENI_M_CMD_CTRL), CMD_CTRL_ABORT);
		wr(QSE(SE_GENI_S_CMD_CTRL), CMD_CTRL_ABORT);
		wr(QSE(SE_GENI_M_IRQ_EN), 0);
		wr(QSE(SE_GENI_S_IRQ_EN), 0);
		wr(QSE(SE_IRQ_EN), 0);
		wr(QSE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
		wr(QSE(SE_GENI_S_IRQ_CLEAR), 0xffffffff);
	}
	if (pdc != 0 && q.pdc_saved) {
		pdc_wr(PDC_CFG(q.wake_pdc), q.saved_pdc_cfg);
		if (q.pdc_version < PDC_V3_2) {
			uint32_t bank = pdc_rd(PDC_BANK(q.wake_pdc));
			uint32_t bit = PDC_BIT(q.wake_pdc);

			if (q.saved_pdc_bank & bit) {
				bank |= bit;
			} else {
				bank &= ~bit;
			}
			pdc_wr(PDC_BANK(q.wake_pdc), bank);
		}
	}
	if (q.wake_intr_saved) {
		wr(Q_INTR_CFG(q.wake_pin), q.saved_wake_intr);
		wr(Q_INTR_STATUS(q.wake_pin), 0);
	}
	if (q.clocks_up && !q.clocks_gated) {
		if (q.clk_sel_saved) {
			wr(QSE(SE_GENI_CLK_SEL), q.saved_clk_sel);
		}
		if (q.rcg_active && q.rcg_saved && q.clock_source != 0) {
			for (unsigned i = 1; i < 5; i++) {
				gcc_qup_wr(q.clock_source + 4u * i, q.saved_rcg[i]);
			}
			gcc_qup_wr(q.clock_source, q.saved_rcg[0] | RCG_CMD_UPDATE);
		}
	} else if (q.clocks_up && q.rcg_active && q.rcg_saved && q.clock_source != 0) {
		/* (the RCG's register is reached with the branch clocks on; votes are cleared again below) */
		if (q.votes_computed && q.votes_added != 0) {
			gcc_vote_wr(q.vote_register, gcc_vote_rd(q.vote_register) | q.votes_added);
		}
		if (q.clk_sel_saved) {
			wr(QSE(SE_GENI_CLK_SEL), q.saved_clk_sel);
		}
		for (unsigned i = 1; i < 5; i++) {
			gcc_qup_wr(q.clock_source + 4u * i, q.saved_rcg[i]);
		}
		gcc_qup_wr(q.clock_source, q.saved_rcg[0] | RCG_CMD_UPDATE);
	}
	pins_restore_baseline();
	if (q.votes_computed && q.votes_added != 0) {
		gcc_vote_wr(q.vote_register, gcc_vote_rd(q.vote_register) & ~q.votes_added);
	}
	q.powered = false;
	q.clocks_gated = false;
	q.uart_active = false;
	q.rx_partial = false;
	q.tx_active = false;
	q.ibs_enabled = false;
	if (q.radio_owned || q.radio_attempted) {
		hakios_radio_panic_quiesce();
	}
	q.radio_owned = false;
	q.radio_attempted = false;
}
