/*
 * Bluetooth: a controller's driver (board/bt_uart.c, board/bt_wcn6750.c: a controller on a UART of the SoC) hands it to the
 * side Darwin talks to (bsd/dev/board/bt_host.c), which makes what bluetoothd opens -- the IORegistry service
 * "bluetooth" (iokit/Kernel/BoardBluetooth.cpp), /dev/btwake and its fellows, a Skywalk pipe and the kernel control
 * com.apple.uart.sk.bluetooth -- and carries H4 packets between the two.
 */
#ifndef _SYS_BOARD_BT_H
#define _SYS_BOARD_BT_H

#include <stdbool.h>
#include <stdint.h>

struct board_bt_controller {
	const char *name;
	/* one whole H4 packet to the controller: 0, or an errno */
	int (*send)(const uint8_t *h4, unsigned length);
	/*
	 * one whole H4 packet from it, waiting WAIT_MS at most for its first byte: its length; 0 when none came (or the
	 * wait was cut short by kick); < 0 when what came was not one, and was thrown away (or when it failed)
	 */
	int (*receive)(uint8_t *h4, unsigned room, unsigned wait_ms);
	/* a receive that waits is to come back at once: bluetoothd has written something (NULL: receive is a poll) */
	void (*kick)(void);
	/*
	 * Optional runtime power and session controls. bt_host.c calls these from its power worker thread, never from an
	 * interrupt and never while holding its queue lock; it serializes them with send/receive through a separate I/O
	 * lock. A driver that has no runtime control (board/bt_uart.c, board/bt_wcn6750.c) leaves them NULL: the /dev
	 * power nodes then do nothing and crash recovery marks the controller dead instead of calling a callback.
	 *
	 * power_off: stop the controller, drive BT_EN low through the shared radio (Wi-Fi is not touched); the controller
	 *            is off when this returns. 0, or an errno for the log.
	 * power_on:  bring it fully back up, including loading firmware; 0, or an errno.
	 * reset:     power-cycle and reload firmware with the same identity; 0, or an errno. On failure bt_host.c
	 *            answers host commands locally with Hardware Failure until a later client connect retries power_on.
	 * wake:      optional, wake the controller from in-band sleep (IBS). The host itself never sends IBS bytes.
	 * asleep:    optional, true while the controller is in IBS sleep; consulted only on /dev/btwake while powered.
	 */
	int (*power_off)(void);
	int (*power_on)(void);
	int (*reset)(void);
	void (*wake)(void);
	bool (*asleep)(void);
};

/*
 * kern.hakios.bt_state, shared with the controller drivers: 0 none, 1 coming up, 2 ready for Darwin, 3 identified
 * only, -1 failed. bt_host.c owns the definition and its sysctl; the controller drivers update it (including from
 * their power callbacks during runtime power cycles).
 */
extern int hakios_bt_state;

/* The Darwin side made, and a thread carrying packets for good: 0, or an errno (nothing is made then) */
int board_bt_start(const struct board_bt_controller *controller);

/*
 * The system goes to sleep (true; waits for it, 60 ms at most), or is back (false): the controller keeps advertising reports to itself
 * meanwhile. Only bt_host.c's thread talks to the controller for it, so the caller holds nothing of the driver's.
 */
void board_bt_quiet(bool quiet);

/* The service bluetoothd finds the controller by (iokit/Kernel/BoardBluetooth.cpp): 0, or an errno; and taken away */
int board_bt_publish(void);
void board_bt_unpublish(void);

/* boot-arg bt=N: a WCN6750 wired as the board's feature "bluetooth-wcn6750" says (board/bt_wcn6750.c); and at the run's
 * end, the controller powered down */
void hakios_bt_wcn6750_init(void);
void hakios_bt_wcn6750_quiesce(void);

/* boot-arg bt=N: a QCA6490 wired as the board's feature "bluetooth-qca6490" says (board/bt_qca6490.c); and at the
 * run's end, the controller powered down */
void hakios_bt_qca6490_init(void);
void hakios_bt_qca6490_quiesce(void);

#endif /* _SYS_BOARD_BT_H */
