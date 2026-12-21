/* Mu's ArmPsciResetSystemLib discards EfiResetPlatformSpecific's data.
 * Set the same reboot reason as drivers/board/reboot.c before ResetCold.
 * The loader has the firmware's identity mappings and the ARM counter. */
#include "../../../../drivers/board/board.h"
#include "board_table.h"

const struct hakios_board *
hakios_board(void)
{
	for (unsigned i = 0; PLAT && i < hakios_board_count; i++) {
		if (str_eq(PLAT->name, hakios_boards[i].name)) {
			return &hakios_boards[i];
		}
	}
	return NULL;
}

typedef uintptr_t vm_offset_t;
static inline uint32_t
rd(uintptr_t addr)
{
	uint32_t value = *(volatile uint32_t *)addr;
	__asm__ volatile ("dsb sy" ::: "memory");
	return value;
}

static inline void
wr(uintptr_t addr, uint32_t value)
{
	*(volatile uint32_t *)addr = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

#define ml_io_map(addr, size) ((uintptr_t)(addr))
#define mach_absolute_time() READ_SYSREG(CNTVCT_EL0)
#define NSEC_PER_USEC 1000
#define nanoseconds_to_absolutetime(ns, out) (*(out) = (ns) * READ_SYSREG(CNTFRQ_EL0) / 1000000000ULL)
#include "../../../../drivers/board/spmi.h"
#undef nanoseconds_to_absolutetime
#undef NSEC_PER_USEC
#undef mach_absolute_time
#undef ml_io_map

static const char *
prepare_fastboot_reset(const struct hakios_board *board)
{
	struct hakios_spmi arb;
	bool ours;
	if (!hakios_spmi_map(&arb)) {
		return "no PMIC arbiter";
	}
	int channel = hakios_spmi_find(&arb, board->reboot.sdam, &ours);
	if (channel < 0 || !ours) {
		return "no writable reboot SDAM";
	}
	uintptr_t observer = hakios_spmi_observer(&arb, channel);
	uintptr_t writer = hakios_spmi_map_write(&arb, channel);
	if (!writer) {
		return "no SDAM write channel";
	}
	uint8_t reg = board->reboot.offset;
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		uint8_t before, after;
		const char *error = hakios_spmi_read(observer, reg, &before, 1);
		if (!error) {
			uint8_t reason = (before & 1) | (board->reboot.bootloader << 1);
			error = hakios_spmi_write(writer, reg, reason);
			if (!error) {
				error = hakios_spmi_read(observer, reg, &after, 1);
			}
			if (!error && after != reason) {
				return "SDAM reboot reason mismatch";
			}
		}
		if (!error) {
			if (board->reboot.imem) {
				wr(board->reboot.imem, board->reboot.imem_bootloader);
			}
			return NULL;
		}
		if (!str_eq(error, SPMI_SAYS_DROPPED)) {
			return error;
		}
	}
	return SPMI_SAYS_DROPPED;
}
